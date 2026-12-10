/* RDRAM write ordering against RDP work in flight; see rdram_guard.h. */
#include "rdram_guard.h"

#include <string.h>

#ifdef MSB_FIRST
#define GUARD_S8 0
#define GUARD_S16 0
#else
#define GUARD_S8 3
#define GUARD_S16 2
#endif

/* Any value other than RDRAM_GUARD_IDLE_TAG; the masked address always has
 * its low 23 bits clear, so it never equals 1. */
#define PENDING_TAG 1u

#define DOUBLEWORDS     (RDRAM_GUARD_SIZE >> 3)
#define BITMAP_WORDS    (DOUBLEWORDS / 64)
#define WORDS_PER_PAGE  ((1u << RDRAM_GUARD_PAGE_SHIFT) / 8 / 64)
#define PAGES_PER_BANK  (RDRAM_GUARD_PAGES / RDRAM_GUARD_BANKS)

uint32_t rdram_guard_fast_tag = RDRAM_GUARD_IDLE_TAG;
uint8_t rdram_guard_page[RDRAM_GUARD_PAGES];

/* One bit per RDRAM doubleword that accepted RDP work may access. Only the
 * words of pages listed in marked_pages can be nonzero. */
static uint64_t marked[BITMAP_WORDS];
static uint16_t marked_pages[RDRAM_GUARD_PAGES];
static unsigned marked_page_count;
static uint8_t bank_pages[RDRAM_GUARD_BANKS];

int rdram_guard_on;
static uint32_t generation;
static void (*drain_callback)(void);
static rdram_guard_bank_router bank_router;
static const uint32_t *rdram_words;
static struct rdram_guard_stats stats;

void rdram_guard_set_bank_router(rdram_guard_bank_router router)
{
   bank_router = router;
}

void rdram_guard_set_drain(void (*drain)(void))
{
   drain_callback = drain;
}

void rdram_guard_set_memory(const uint32_t *dram)
{
   rdram_words = dram;
}

void rdram_guard_set_enabled(int on)
{
   if (!on)
      rdram_guard_drain();
   else if (!rdram_guard_on)
      memset(&stats, 0, sizeof(stats)); /* a new session */
   rdram_guard_on = on != 0;
}

uint32_t rdram_guard_generation(void)
{
   return generation;
}

void rdram_guard_get_stats(struct rdram_guard_stats *out)
{
   *out = stats;
}

/* Kind of the span being marked (RDRAM_GUARD_PAGE_*). */
static uint8_t marking;

static void mark_page(unsigned page)
{
   unsigned bank;
   if (rdram_guard_page[page])
   {
      rdram_guard_page[page] |= marking;
      return;
   }
   rdram_guard_page[page] = marking;
   marked_pages[marked_page_count++] = (uint16_t)page;
   bank = page / PAGES_PER_BANK;
   if (bank_pages[bank]++ == 0 && bank_router)
      bank_router(bank, 1);
}

/* [start, end) in doublewords, within one 8 MiB period, end > start. */
static void mark_doublewords(uint32_t start, uint32_t end)
{
   uint32_t page, last_page = (end - 1) >> (RDRAM_GUARD_PAGE_SHIFT - 3);
   uint32_t first = start >> 6, last = (end - 1) >> 6;
   uint64_t head = ~UINT64_C(0) << (start & 63);
   uint64_t tail = ~UINT64_C(0) >> (63 - ((end - 1) & 63));

   if (first == last)
      marked[first] |= head & tail;
   else
   {
      uint32_t i;
      marked[first] |= head;
      for (i = first + 1; i < last; ++i)
         marked[i] = ~UINT64_C(0);
      marked[last] |= tail;
   }

   for (page = start >> (RDRAM_GUARD_PAGE_SHIFT - 3); page <= last_page; ++page)
      mark_page(page);
}

/* Calls fn for the doubleword runs covering [address, address + length)
 * modulo 8 MiB; returns the first nonzero result. */
static int for_each_run(uint32_t address, uint32_t length,
      int (*fn)(uint32_t start, uint32_t end))
{
   uint64_t first = (address & (RDRAM_GUARD_SIZE - 1)) >> 3;
   uint64_t end = ((uint64_t)(address & (RDRAM_GUARD_SIZE - 1)) + length + 7) >> 3;

   if (!length)
      return 0;
   if (end - first >= DOUBLEWORDS)
      return fn(0, DOUBLEWORDS);
   if (end <= DOUBLEWORDS)
      return fn((uint32_t)first, (uint32_t)end);
   {
      int result = fn((uint32_t)first, DOUBLEWORDS);
      return result ? result : fn(0, (uint32_t)(end - DOUBLEWORDS));
   }
}

static int mark_run(uint32_t start, uint32_t end)
{
   mark_doublewords(start, end);
   return 0;
}

static void mark_span(uint32_t address, uint32_t length, uint8_t kind)
{
   if (!rdram_guard_on || !length)
      return;
   ++stats.marks;
   marking = kind;
   for_each_run(address, length, mark_run);
   rdram_guard_fast_tag = PENDING_TAG;
}

void rdram_guard_mark(uint32_t address, uint32_t length)
{
   mark_span(address, length, RDRAM_GUARD_PAGE_INPUT);
}

void rdram_guard_mark_output(uint32_t address, uint32_t length)
{
   mark_span(address, length, RDRAM_GUARD_PAGE_INPUT | RDRAM_GUARD_PAGE_OUTPUT);
}

static int run_is_marked(uint32_t start, uint32_t end)
{
   const uint32_t per_page = 1u << (RDRAM_GUARD_PAGE_SHIFT - 3);
   uint32_t page;
   for (page = start / per_page; page <= (end - 1) / per_page; ++page)
   {
      uint32_t lo, hi, word;
      if (!rdram_guard_page[page])
         continue;
      lo = page * per_page > start ? page * per_page : start;
      hi = (page + 1) * per_page < end ? (page + 1) * per_page : end;
      for (word = lo >> 6; word <= (hi - 1) >> 6; ++word)
      {
         uint64_t bits = marked[word];
         if (word == lo >> 6)
            bits &= ~UINT64_C(0) << (lo & 63);
         if (word == (hi - 1) >> 6)
            bits &= ~UINT64_C(0) >> (63 - ((hi - 1) & 63));
         if (bits)
            return 1;
      }
   }
   return 0;
}

int rdram_guard_overlaps(uint32_t address, uint32_t length)
{
   if (!rdram_guard_pending())
      return 0;
   return for_each_run(address, length, run_is_marked);
}

void rdram_guard_retire(void)
{
   unsigned i;
   for (i = 0; i < marked_page_count; ++i)
   {
      unsigned page = marked_pages[i];
      memset(&marked[page * WORDS_PER_PAGE], 0, WORDS_PER_PAGE * sizeof(marked[0]));
      rdram_guard_page[page] = 0;
   }
   marked_page_count = 0;
   for (i = 0; i < RDRAM_GUARD_BANKS; ++i)
   {
      if (!bank_pages[i])
         continue;
      bank_pages[i] = 0;
      if (bank_router)
         bank_router(i, 0);
   }
   if (rdram_guard_pending())
      ++stats.retires;
   rdram_guard_fast_tag = RDRAM_GUARD_IDLE_TAG;
   ++generation;
}

void rdram_guard_drain(void)
{
   if (!rdram_guard_pending())
      return;
   ++stats.drains;
   if (drain_callback)
      drain_callback();
   rdram_guard_retire();
}

void rdram_guard_before_dma(uint32_t address, uint32_t length)
{
   if (!rdram_guard_pending())
      return;
   ++stats.dma_checks;
   if (rdram_guard_overlaps(address, length))
      rdram_guard_drain();
}

static int store_changes_memory(uint32_t address, unsigned size, uint64_t value)
{
   const uint8_t *bytes = (const uint8_t *)rdram_words;
   if (!rdram_words)
      return 1;
   switch (size)
   {
   case 1:
      return bytes[address ^ GUARD_S8] != (uint8_t)value;
   case 2:
      return *(const uint16_t *)(bytes + (address ^ GUARD_S16)) != (uint16_t)value;
   case 4:
      return rdram_words[address >> 2] != (uint32_t)value;
   default:
      return rdram_words[address >> 2] != (uint32_t)(value >> 32)
         || rdram_words[(address >> 2) + 1] != (uint32_t)value;
   }
}

void rdram_guard_before_cpu_store(uint32_t address, unsigned size, uint64_t value)
{
   uint32_t doubleword;
   address &= RDRAM_GUARD_SIZE - 1;
   if (size == 8)
      address &= ~7u;
   else if (size == 4)
      address &= ~3u;
   else if (size == 2)
      address &= ~1u;
   /* An aligned store stays inside one doubleword. */
   doubleword = address >> 3;
   ++stats.cpu_checks;
   if (!(marked[doubleword >> 6] & (UINT64_C(1) << (doubleword & 63))))
      return;
   /* Output pages may be changing under the comparison. */
   if ((rdram_guard_page[address >> RDRAM_GUARD_PAGE_SHIFT] & RDRAM_GUARD_PAGE_OUTPUT)
         || store_changes_memory(address, size, value))
      rdram_guard_drain();
}

#ifdef NEW_DYNAREC
extern int r4300emu;
#endif

void rdram_guard_end_ingest(void)
{
#ifdef NEW_DYNAREC
   /* The ARM recompilers store to RDRAM inline without consulting the bank
    * handlers, so complete the accepted work before the CPU resumes. */
   if (r4300emu == 2 /* CORE_DYNAREC */)
      rdram_guard_drain();
#endif
}

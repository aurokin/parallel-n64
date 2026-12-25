/* RDRAM ordering against RDP work in flight; see rdram_guard.h. */
#include "rdram_guard.h"

#include <string.h>

#ifdef RDRAM_GUARD_TRAP
#include "rdram_guard_trap.h"
#endif

#ifdef MSB_FIRST
#define GUARD_S8 0
#define GUARD_S16 0
#else
#define GUARD_S8 3
#define GUARD_S16 2
#endif

#define DOUBLEWORDS     (RDRAM_GUARD_SIZE >> 3)
#define BITMAP_WORDS    (DOUBLEWORDS / 64)
#define DW_PER_PAGE     (1u << (RDRAM_GUARD_PAGE_SHIFT - 3))
#define WORDS_PER_PAGE  (DW_PER_PAGE / 64)
#define PAGES_PER_BANK  (RDRAM_GUARD_PAGES / RDRAM_GUARD_BANKS)

int rdram_guard_marked;
uint8_t rdram_guard_page[RDRAM_GUARD_PAGES];
int rdram_guard_on;

/* One set of marks: a bit per doubleword the RDP may access (`any`) and may
 * write (`out`), with the pages it touches. Only the words of listed pages
 * can be nonzero. */
struct mark_set
{
   uint64_t any[BITMAP_WORDS];
   uint64_t out[BITMAP_WORDS];
   uint8_t page[RDRAM_GUARD_PAGES];
   uint16_t list[RDRAM_GUARD_PAGES];
   unsigned count;
   uint64_t timeline;  /* for the closed set: complete once reached */
};

static struct mark_set sets[2];
static unsigned open_set;
#define OPEN (&sets[open_set])
#define CLOSED (&sets[open_set ^ 1])

/* Union bookkeeping over both sets, for routing. */
static uint8_t bank_any[RDRAM_GUARD_BANKS], bank_out[RDRAM_GUARD_BANKS];
static unsigned output_pages;

static int inside_tasks, epoch_closed;
static uint32_t generation;
static const struct rdram_guard_renderer *renderer;
static rdram_guard_bank_router bank_router;
static rdram_guard_output_hook output_hook;
static const uint32_t *rdram_words;
static struct rdram_guard_stats stats;

void rdram_guard_set_bank_router(rdram_guard_bank_router router)
{
   bank_router = router;
}

void rdram_guard_set_output_hook(rdram_guard_output_hook hook)
{
   output_hook = hook;
}

void rdram_guard_set_renderer(const struct rdram_guard_renderer *r)
{
   renderer = r;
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

void rdram_guard_set_inside_tasks(int inside)
{
   inside_tasks = inside != 0;
}

uint32_t rdram_guard_generation(void)
{
   return generation;
}

void rdram_guard_get_stats(struct rdram_guard_stats *out)
{
   *out = stats;
}

static void route(unsigned bank, int loads, int guarded)
{
   if (bank_router)
      bank_router(bank, loads, guarded);
}

/* Brings the union page flags, bank routing and output count in line with
 * both sets for one page. */
static void update_union(unsigned page)
{
   const uint8_t old = rdram_guard_page[page];
   const uint8_t now = sets[0].page[page] | sets[1].page[page];
   const unsigned bank = page / PAGES_PER_BANK;
   if (old == now)
      return;
   rdram_guard_page[page] = now;
#ifdef RDRAM_GUARD_TRAP
   rdram_guard_trap_page(page);
#endif
   if (!old && now)
   {
      if (bank_any[bank]++ == 0)
         route(bank, 0, 1);
   }
   else if (old && !now)
   {
      if (--bank_any[bank] == 0)
         route(bank, 0, 0);
   }
   if (!(old & RDRAM_GUARD_PAGE_OUTPUT) && (now & RDRAM_GUARD_PAGE_OUTPUT))
   {
      ++output_pages;
      if (bank_out[bank]++ == 0)
         route(bank, 1, 1);
   }
   else if ((old & RDRAM_GUARD_PAGE_OUTPUT) && !(now & RDRAM_GUARD_PAGE_OUTPUT))
   {
      --output_pages;
      if (--bank_out[bank] == 0)
         route(bank, 1, 0);
   }
}

static void update_marked(void)
{
   rdram_guard_marked = sets[0].count || sets[1].count;
}

static void retire_set(struct mark_set *s)
{
   unsigned i;
   if (!s->count)
      return;
   ++stats.retires;
   for (i = 0; i < s->count; ++i)
   {
      const unsigned page = s->list[i];
      memset(&s->any[page * WORDS_PER_PAGE], 0, WORDS_PER_PAGE * sizeof(uint64_t));
      memset(&s->out[page * WORDS_PER_PAGE], 0, WORDS_PER_PAGE * sizeof(uint64_t));
      s->page[page] = 0;
      update_union(page);
   }
   s->count = 0;
   update_marked();
   if (renderer && renderer->released)
      renderer->released();
}

static int reached(uint64_t timeline)
{
   return !renderer || renderer->reached(timeline);
}

/* Waits for the closed set's work unless it has already completed, then
 * forgets it. Whether the wait happens depends on the host; what is read or
 * written afterwards does not. */
static void complete_closed(enum rdram_guard_cause cause)
{
   struct mark_set *closed = CLOSED;
   if (!closed->count)
      return;
   if (!reached(closed->timeline))
   {
      ++stats.epoch_waits;
      ++stats.waits[cause];
      renderer->wait(closed->timeline);
   }
   retire_set(closed);
}

void rdram_guard_retire(void)
{
   retire_set(&sets[0]);
   retire_set(&sets[1]);
   ++generation;
}

void rdram_guard_drain(void)
{
   rdram_guard_drain_for(RDRAM_GUARD_CAUSE_OTHER);
}

void rdram_guard_drain_for(enum rdram_guard_cause cause)
{
   if (!rdram_guard_pending())
      return;
   ++stats.drains;
   ++stats.waits[cause];
   if (renderer)
      renderer->drain();
   rdram_guard_retire();
}

void rdram_guard_before_frontend(void)
{
   if (!rdram_guard_pending())
      return;
   if (!renderer || !renderer->finish_commands)
   {
      rdram_guard_drain_for(RDRAM_GUARD_CAUSE_FRONTEND);
      return;
   }
   ++stats.waits[RDRAM_GUARD_CAUSE_FRONTEND];
   renderer->finish_commands();
   /* The frontend's writes do not ask: nothing may count on the marks. */
   if (renderer->released)
      renderer->released();
}

void rdram_guard_close_epoch(uint64_t timeline)
{
   complete_closed(RDRAM_GUARD_CAUSE_EPOCH_LIMIT);
   if (OPEN->count)
   {
      OPEN->timeline = timeline;
      open_set ^= 1;
   }
   ++generation;
   epoch_closed = 1;
}

void rdram_guard_route_all(int on)
{
   unsigned bank;
   for (bank = 0; bank < RDRAM_GUARD_BANKS; ++bank)
   {
      route(bank, 0, on);
      route(bank, 1, on);
   }
   memset(rdram_guard_page, on ? RDRAM_GUARD_PAGE_INPUT | RDRAM_GUARD_PAGE_OUTPUT : 0,
         sizeof(rdram_guard_page));
   rdram_guard_marked = on != 0;
}

/* ---- marking ---- */

static struct mark_set *marking_set;
static uint8_t marking_kind;

static void mark_page(unsigned page)
{
   struct mark_set *s = marking_set;
   if (!s->page[page])
      s->list[s->count++] = (uint16_t)page;
   s->page[page] |= marking_kind;
   update_union(page);
}

static void set_bits(uint64_t *bits, uint32_t start, uint32_t end)
{
   uint32_t first = start >> 6, last = (end - 1) >> 6;
   uint64_t head = ~UINT64_C(0) << (start & 63);
   uint64_t tail = ~UINT64_C(0) >> (63 - ((end - 1) & 63));
   if (first == last)
      bits[first] |= head & tail;
   else
   {
      uint32_t i;
      bits[first] |= head;
      for (i = first + 1; i < last; ++i)
         bits[i] = ~UINT64_C(0);
      bits[last] |= tail;
   }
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
   uint32_t page;
   set_bits(marking_set->any, start, end);
   if (marking_kind & RDRAM_GUARD_PAGE_OUTPUT)
   {
      set_bits(marking_set->out, start, end);
      if (output_hook)
         output_hook(start << 3, (end - start) << 3);
   }
   for (page = start / DW_PER_PAGE; page <= (end - 1) / DW_PER_PAGE; ++page)
      mark_page(page);
   return 0;
}

static void mark_span(uint32_t address, uint32_t length, uint8_t kind)
{
   if (!rdram_guard_on || !length)
      return;
   ++stats.marks;
   marking_set = OPEN;
   marking_kind = kind;
   for_each_run(address, length, mark_run);
   update_marked();
}

void rdram_guard_mark(uint32_t address, uint32_t length)
{
   mark_span(address, length, RDRAM_GUARD_PAGE_INPUT);
}

void rdram_guard_mark_output(uint32_t address, uint32_t length)
{
   mark_span(address, length, RDRAM_GUARD_PAGE_INPUT | RDRAM_GUARD_PAGE_OUTPUT);
}

/* ---- queries ---- */

static const struct mark_set *query_set;
static int query_output;

static int run_is_marked(uint32_t start, uint32_t end)
{
   const struct mark_set *s = query_set;
   const uint64_t *bits = query_output ? s->out : s->any;
   uint32_t page;
   for (page = start / DW_PER_PAGE; page <= (end - 1) / DW_PER_PAGE; ++page)
   {
      uint32_t lo, hi, word;
      if (!s->page[page])
         continue;
      lo = page * DW_PER_PAGE > start ? page * DW_PER_PAGE : start;
      hi = (page + 1) * DW_PER_PAGE < end ? (page + 1) * DW_PER_PAGE : end;
      for (word = lo >> 6; word <= (hi - 1) >> 6; ++word)
      {
         uint64_t w = bits[word];
         if (word == lo >> 6)
            w &= ~UINT64_C(0) << (lo & 63);
         if (word == (hi - 1) >> 6)
            w &= ~UINT64_C(0) >> (63 - ((hi - 1) & 63));
         if (w)
            return 1;
      }
   }
   return 0;
}

static int set_overlaps(const struct mark_set *s, int output, uint32_t address, uint32_t length)
{
   if (!s->count)
      return 0;
   query_set = s;
   query_output = output;
   return for_each_run(address, length, run_is_marked);
}

int rdram_guard_overlaps(uint32_t address, uint32_t length)
{
   return set_overlaps(&sets[0], 0, address, length) || set_overlaps(&sets[1], 0, address, length);
}

int rdram_guard_overlaps_output(uint32_t address, uint32_t length)
{
   return set_overlaps(&sets[0], 1, address, length) || set_overlaps(&sets[1], 1, address, length);
}

/* An access conflicts with marks in the open set and/or the closed set: wait
 * for as little as covers them. */
static void resolve(int in_open, int in_closed, enum rdram_guard_cause cause)
{
   if (in_open)
      rdram_guard_drain_for(cause);
   else if (in_closed)
      complete_closed(cause);
}

/* A write conflicts with a mark: was it RDP output? Only asked on a
 * conflict, for the statistics. */
static enum rdram_guard_cause write_cause(uint32_t address, uint32_t length)
{
   return rdram_guard_overlaps_output(address, length) ?
      RDRAM_GUARD_CAUSE_OUTPUT_WRITE : RDRAM_GUARD_CAUSE_INPUT_WRITE;
}

#ifdef RDRAM_GUARD_TRAP
int rdram_guard_trap_conflict(uint32_t address, int store)
{
   const uint32_t dw = address >> 3;
   const uint64_t bit = UINT64_C(1) << (dw & 63);
   return ((store ? OPEN->any[dw >> 6] | CLOSED->any[dw >> 6] : OPEN->out[dw >> 6] | CLOSED->out[dw >> 6]) & bit) != 0;
}
#endif

/* ---- DMA and other direct accesses ---- */

void rdram_guard_before_dma(uint32_t address, uint32_t length)
{
   if (!rdram_guard_pending())
      return;
#ifdef RDRAM_GUARD_TRAP
   if (rdram_guard_trap_broken())
      return;
#endif
   ++stats.dma_checks;
   {
      const int in_open = set_overlaps(OPEN, 0, address, length);
      const int in_closed = set_overlaps(CLOSED, 0, address, length);
      if (in_open || in_closed)
         resolve(in_open, in_closed, write_cause(address, length));
   }
}

void rdram_guard_before_dma_read(uint32_t address, uint32_t length)
{
   if (!output_pages)
      return;
   ++stats.dma_checks;
   resolve(set_overlaps(OPEN, 1, address, length), set_overlaps(CLOSED, 1, address, length),
         RDRAM_GUARD_CAUSE_OUTPUT_READ);
}

void rdram_guard_before_renderer_read(uint32_t address, uint32_t length)
{
   if (!output_pages)
      return;
   ++stats.dma_checks;
   if (set_overlaps(CLOSED, 1, address, length))
      complete_closed(RDRAM_GUARD_CAUSE_OUTPUT_READ);
}

/* ---- CPU accesses (from the guarded bank handlers) ---- */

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

/* An aligned access of 1, 2, 4 or 8 bytes stays inside one doubleword. */
static uint32_t aligned_address(uint32_t address, unsigned size)
{
   return (address & (RDRAM_GUARD_SIZE - 1)) & ~(uint32_t)(size - 1);
}

void rdram_guard_before_cpu_store(uint32_t address, unsigned size, uint64_t value)
{
   uint32_t dw, word;
   uint64_t bit;
   address = aligned_address(address, size);
   dw = address >> 3;
   word = dw >> 6;
   bit = UINT64_C(1) << (dw & 63);
#ifdef RDRAM_GUARD_TRAP
   if (rdram_guard_trap_broken())
      return;
#endif
   ++stats.cpu_checks;
   if (!((OPEN->any[word] | CLOSED->any[word]) & bit))
      return;
   /* Output pages may be changing under the comparison. */
   if (!(rdram_guard_page[address >> RDRAM_GUARD_PAGE_SHIFT] & RDRAM_GUARD_PAGE_OUTPUT)
         && !store_changes_memory(address, size, value))
   {
#ifdef RDRAM_GUARD_TRAP
      rdram_guard_trap_allow_store(address);
#endif
      return;
   }
   resolve((OPEN->any[word] & bit) != 0, (CLOSED->any[word] & bit) != 0,
         ((OPEN->out[word] | CLOSED->out[word]) & bit) ?
         RDRAM_GUARD_CAUSE_OUTPUT_WRITE : RDRAM_GUARD_CAUSE_INPUT_WRITE);
}

void rdram_guard_before_cpu_load(uint32_t address, unsigned size)
{
   uint32_t dw, word;
   uint64_t bit;
   address = aligned_address(address, size);
   dw = address >> 3;
   word = dw >> 6;
   bit = UINT64_C(1) << (dw & 63);
   ++stats.cpu_checks;
   if (!((OPEN->out[word] | CLOSED->out[word]) & bit))
      return;
   resolve((OPEN->out[word] & bit) != 0, (CLOSED->out[word] & bit) != 0,
         RDRAM_GUARD_CAUSE_OUTPUT_READ);
}

#ifdef NEW_DYNAREC
extern int r4300emu;
#endif

int rdram_guard_holds_cpu_writes(void)
{
#ifdef NEW_DYNAREC
   if (r4300emu == 2 /* CORE_DYNAREC */)
      return 0;
#endif
   return rdram_guard_on;
}

void rdram_guard_end_ingest(void)
{
#ifdef NEW_DYNAREC
   /* The ARM recompilers access RDRAM inline without consulting the bank
    * handlers, so complete the accepted work before the CPU resumes: at every
    * range while the CPU runs inside an RSP task, else at each SyncFull. */
   if (r4300emu == 2 /* CORE_DYNAREC */ && (inside_tasks || epoch_closed))
      rdram_guard_drain();
#endif
   epoch_closed = 0;
}

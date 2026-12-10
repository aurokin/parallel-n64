/* The RDRAM guard (ri/rdram_guard.h) on its own: marking, the exact
 * doubleword overlap test, the no-pending fast path, wrap at 8 MiB, bank
 * routing, retire, and the CPU and DMA checks that drain only for a write
 * that overlaps a mark (and, for the CPU, changes the bytes). */
#include <stdio.h>
#include <string.h>

#include "ri/rdram_guard.h"

static int failures;
static uint32_t ram[RDRAM_GUARD_SIZE / 4];
static unsigned drains;
static unsigned routed[RDRAM_GUARD_BANKS];
static unsigned route_calls;

#define CHECK(cond) do { if (!(cond)) { printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #cond); ++failures; } } while (0)

static void drain(void)
{
   ++drains;
}

static void router(unsigned bank, int guarded)
{
   ++route_calls;
   routed[bank] = guarded != 0;
}

static void reset(void)
{
   rdram_guard_set_enabled(0);
   rdram_guard_retire();
   rdram_guard_set_enabled(1);
   drains = 0;
   route_calls = 0;
   memset(routed, 0, sizeof(routed));
}

static unsigned routed_banks(void)
{
   unsigned i, n = 0;
   for (i = 0; i < RDRAM_GUARD_BANKS; ++i)
      n += routed[i];
   return n;
}

static void test_idle(void)
{
   reset();
   CHECK(!rdram_guard_pending());
   CHECK(rdram_guard_fast_tag == RDRAM_GUARD_IDLE_TAG);
   CHECK(!rdram_guard_overlaps(0, RDRAM_GUARD_SIZE));
   rdram_guard_before_dma(0, RDRAM_GUARD_SIZE);
   rdram_guard_before_cpu_store(0x1000, 4, 0xdeadbeef);
   rdram_guard_drain();
   CHECK(drains == 0);
   CHECK(route_calls == 0);

   /* Disabled: marks are ignored. */
   rdram_guard_set_enabled(0);
   rdram_guard_mark(0x1000, 0x100);
   CHECK(!rdram_guard_pending());
   CHECK(route_calls == 0);
   rdram_guard_set_enabled(1);
}

static void test_exact_overlap(void)
{
   reset();
   rdram_guard_mark(0x12345, 0x20); /* doublewords 0x12340 .. 0x12367 */
   CHECK(rdram_guard_pending());
   CHECK(rdram_guard_fast_tag != RDRAM_GUARD_IDLE_TAG);
   CHECK(rdram_guard_page[0x12] && !rdram_guard_page[0x11] && !rdram_guard_page[0x13]);
   CHECK(routed[1] && routed_banks() == 1 && route_calls == 1);
   CHECK(!rdram_guard_overlaps(0x12338, 8));
   CHECK(rdram_guard_overlaps(0x12338, 9));
   CHECK(rdram_guard_overlaps(0x12340, 1));
   CHECK(rdram_guard_overlaps(0x12367, 1));
   CHECK(!rdram_guard_overlaps(0x12368, 0x100));
   CHECK(!rdram_guard_overlaps(0x12340, 0));

   /* A second mark in the same bank routes nothing new. */
   rdram_guard_mark(0x1f000, 8);
   CHECK(route_calls == 1);
   CHECK(rdram_guard_overlaps(0x1f004, 4));
   /* Another bank is routed separately. */
   rdram_guard_mark(0x7fff00, 8);
   CHECK(routed[0x7f] && routed_banks() == 2);
}

static void test_wrap_and_all(void)
{
   reset();
   rdram_guard_mark(0x7ffff8, 16);
   CHECK(rdram_guard_overlaps(0x7ffffc, 4));
   CHECK(rdram_guard_overlaps(0, 8));
   CHECK(!rdram_guard_overlaps(8, 8));
   /* Addresses are taken modulo 8 MiB, as the renderer's are. */
   CHECK(rdram_guard_overlaps(0x1000004, 1));
   /* A query that wraps finds the low half. */
   CHECK(rdram_guard_overlaps(0x7fff00, 0x108));

   reset();
   rdram_guard_mark(0x400000, RDRAM_GUARD_SIZE);
   CHECK(routed_banks() == RDRAM_GUARD_BANKS);
   CHECK(rdram_guard_overlaps(0, 1) && rdram_guard_overlaps(0x7ffff8, 8));
}

static void test_retire(void)
{
   uint32_t generation;
   struct rdram_guard_stats stats;
   reset();
   rdram_guard_mark(0x20000, 0x3000);
   generation = rdram_guard_generation();
   rdram_guard_retire();
   CHECK(rdram_guard_generation() == generation + 1);
   CHECK(!rdram_guard_pending());
   CHECK(!rdram_guard_overlaps(0, RDRAM_GUARD_SIZE));
   CHECK(routed_banks() == 0);
   CHECK(!rdram_guard_page[0x20] && !rdram_guard_page[0x22]);
   /* The bitmap was cleared: a later mark elsewhere does not resurrect it. */
   rdram_guard_mark(0x30000, 8);
   CHECK(!rdram_guard_overlaps(0x20000, 0x3000));
   CHECK(rdram_guard_overlaps(0x30000, 8));
   rdram_guard_get_stats(&stats);
   CHECK(stats.marks >= 2 && stats.retires >= 1);
}

static void test_dma(void)
{
   reset();
   rdram_guard_mark(0x100000, 0x800);
   rdram_guard_before_dma(0x100800, 0x800); /* adjacent */
   rdram_guard_before_dma(0x0ff000, 0x1000);
   CHECK(drains == 0 && rdram_guard_pending());
   rdram_guard_before_dma(0x0ffff8, 9); /* one byte into the mark */
   CHECK(drains == 1);
   CHECK(!rdram_guard_pending() && routed_banks() == 0);
   /* Retired: the same write no longer waits. */
   rdram_guard_before_dma(0x100000, 0x800);
   CHECK(drains == 1);
}

static void test_cpu_store(void)
{
   uint8_t *bytes = (uint8_t *)ram;
   reset();
   memset(ram, 0, sizeof(ram));
   ram[0x200000 >> 2] = 0x11223344;
   ram[0x200004 >> 2] = 0x55667788;
   rdram_guard_mark(0x200000, 8);

   /* Same bytes: no wait, whatever the width. */
   rdram_guard_before_cpu_store(0x200000, 4, 0x11223344);
   rdram_guard_before_cpu_store(0x200000, 8, 0x1122334455667788ull);
   rdram_guard_before_cpu_store(0x200001, 1, 0x22);
   rdram_guard_before_cpu_store(0x200006, 2, 0x7788);
   /* Outside the mark. */
   rdram_guard_before_cpu_store(0x200008, 4, 0xffffffff);
   rdram_guard_before_cpu_store(0x1ffffc, 4, 0xffffffff);
   CHECK(drains == 0);

   rdram_guard_before_cpu_store(0x200003, 1, 0x45); /* byte 3 holds 0x44 */
   CHECK(drains == 1 && !rdram_guard_pending());

   rdram_guard_mark(0x200000, 8);
   rdram_guard_before_cpu_store(0x200004, 2, 0x5567);
   CHECK(drains == 2);

   rdram_guard_mark(0x200000, 8);
   rdram_guard_before_cpu_store(0x200000, 8, 0x1122334455667789ull);
   CHECK(drains == 3);

   /* The physical address is taken from a kseg0 or kseg1 alias. */
   rdram_guard_mark(0x200000, 8);
   rdram_guard_before_cpu_store(0xa0200000u, 4, 0);
   CHECK(drains == 4);

   /* In a page holding RDP output the bytes may change under the comparison
    * (the GPU may not have written them yet), so even a store of the current
    * value waits, while one in an input-only page beside it does not. */
   rdram_guard_mark_output(0x300000, 8);
   rdram_guard_mark(0x301000, 8);
   CHECK(rdram_guard_page[0x300] == (RDRAM_GUARD_PAGE_INPUT | RDRAM_GUARD_PAGE_OUTPUT));
   CHECK(rdram_guard_page[0x301] == RDRAM_GUARD_PAGE_INPUT);
   rdram_guard_before_cpu_store(0x301000, 4, 0);
   CHECK(drains == 4);
   rdram_guard_before_cpu_store(0x300000, 4, 0);
   CHECK(drains == 5 && !rdram_guard_pending());
   (void)bytes;
}

int main(void)
{
   rdram_guard_set_bank_router(router);
   rdram_guard_set_drain(drain);
   rdram_guard_set_memory(ram);

   test_idle();
   test_exact_overlap();
   test_wrap_and_all();
   test_retire();
   test_dma();
   test_cpu_store();

   printf("%s\n", failures ? "FAILED" : "ok");
   return failures ? 1 : 0;
}

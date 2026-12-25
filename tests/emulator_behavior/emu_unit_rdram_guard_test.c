/* The RDRAM guard (ri/rdram_guard.h) on its own: marking, the exact
 * doubleword overlap test, the no-pending fast path, wrap at 8 MiB, store and
 * load bank routing, retire, the CPU and DMA checks that wait only for a write
 * that overlaps a mark (and, for the CPU, changes the bytes or lies in an
 * output page) or a read that overlaps an output mark, and the two epoch sets
 * SyncFull closes without waiting. */
#include <stdio.h>
#include <string.h>

#include "ri/rdram_guard.h"

static int failures;
static uint32_t ram[RDRAM_GUARD_SIZE / 4];
static unsigned drains, waits;
static uint64_t waited_for, completed;
static unsigned routed[2][RDRAM_GUARD_BANKS];
static unsigned route_calls;

#define CHECK(cond) do { if (!(cond)) { printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #cond); ++failures; } } while (0)

/* A scripted renderer: work up to `completed` has finished. */
static void drain(void)
{
   ++drains;
}

static int reached(uint64_t timeline)
{
   return completed >= timeline;
}

static void wait_for(uint64_t timeline)
{
   ++waits;
   waited_for = timeline;
   completed = timeline;
}

/* Marks were dropped: what had completed by then, and whether [0x200000, +8)
 * was still marked. */
static unsigned releases;
static uint64_t completed_at_release;
static int marked_at_release;

static void released(void)
{
   ++releases;
   completed_at_release = completed;
   marked_at_release = rdram_guard_overlaps(0x200000, 8);
}

static unsigned finishes;

static void finish_commands(void)
{
   ++finishes;
}

static const struct rdram_guard_renderer renderer = { drain, reached, wait_for, released, finish_commands };

static void router(unsigned bank, int loads, int guarded)
{
   ++route_calls;
   routed[loads != 0][bank] = guarded != 0;
}

static void reset(void)
{
   rdram_guard_set_enabled(0);
   rdram_guard_retire();
   rdram_guard_set_enabled(1);
   drains = waits = 0;
   waited_for = completed = 0;
   route_calls = 0;
   memset(routed, 0, sizeof(routed));
}

static unsigned routed_for(int loads)
{
   unsigned i, n = 0;
   for (i = 0; i < RDRAM_GUARD_BANKS; ++i)
      n += routed[loads][i];
   return n;
}

static unsigned routed_banks(void)
{
   return routed_for(0);
}

static void test_idle(void)
{
   reset();
   CHECK(!rdram_guard_pending());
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
   CHECK(rdram_guard_page[0x12] && !rdram_guard_page[0x11] && !rdram_guard_page[0x13]);
   CHECK(routed[0][1] && routed_banks() == 1 && route_calls == 1 && !routed_for(1));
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
   CHECK(routed[0][0x7f] && routed_banks() == 2);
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

static void test_reads(void)
{
   reset();
   /* Input marks do not hold up readers and route no loads. */
   rdram_guard_mark(0x100000, 0x100);
   CHECK(!routed_for(1));
   rdram_guard_before_cpu_load(0x100000, 4);
   rdram_guard_before_dma_read(0x100000, 0x100);
   CHECK(drains == 0);

   /* An output mark routes loads for its bank only. */
   rdram_guard_mark_output(0x210000, 0x1000);
   CHECK(routed[1][0x21] && routed_for(1) == 1);
   CHECK((rdram_guard_page[0x210] & RDRAM_GUARD_PAGE_OUTPUT) && !(rdram_guard_page[0x100] & RDRAM_GUARD_PAGE_OUTPUT));
   rdram_guard_before_cpu_load(0x211000, 8);   /* just past it */
   rdram_guard_before_dma_read(0x20f000, 0x1000);
   CHECK(drains == 0);
   rdram_guard_before_cpu_load(0x210ffe, 2);
   CHECK(drains == 1 && !rdram_guard_pending());
   CHECK(!routed_for(1) && !routed_for(0));

   rdram_guard_mark_output(0x210000, 8);
   rdram_guard_before_dma_read(0x20fff8, 9);
   CHECK(drains == 2);
}

/* SyncFull closes the open set without waiting; a later conflict with it
 * waits only for its timeline value, or not at all once that is reached. */
static void test_epochs(void)
{
   uint32_t generation;
   reset();
   rdram_guard_mark_output(0x200000, 0x1000);    /* frame 1 framebuffer */
   generation = rdram_guard_generation();
   rdram_guard_close_epoch(10);
   CHECK(drains == 0 && waits == 0 && rdram_guard_pending());
   CHECK(rdram_guard_generation() != generation);
   rdram_guard_mark(0x300000, 8);                /* frame 2 texture */

   /* A read of frame 1 output waits for frame 1 only. */
   rdram_guard_before_cpu_load(0x200000, 4);
   CHECK(drains == 0 && waits == 1 && waited_for == 10);
   CHECK(!rdram_guard_overlaps(0x200000, 0x1000) && rdram_guard_overlaps(0x300000, 8));

   /* Frame 2 closes; a third close while frame 2 is outstanding waits for it. */
   rdram_guard_close_epoch(20);
   rdram_guard_mark(0x400000, 8);
   rdram_guard_close_epoch(30);
   CHECK(waits == 2 && waited_for == 20 && !rdram_guard_overlaps(0x300000, 8));

   /* Nothing polls: a completed closed set stays until an access conflicts
    * with it, which then retires it without waiting. */
   completed = 30;
   rdram_guard_mark(0x500000, 8);
   CHECK(rdram_guard_overlaps(0x400000, 8));
   rdram_guard_before_cpu_store(0x400000, 4, 1);
   CHECK(!rdram_guard_overlaps(0x400000, 8) && waits == 2 && drains == 0);

   /* A write into the open set waits for everything. */
   rdram_guard_before_dma(0x500000, 8);
   CHECK(drains == 1 && !rdram_guard_pending());

   /* With nothing open, closing just moves the generation on. */
   generation = rdram_guard_generation();
   rdram_guard_close_epoch(40);
   CHECK(rdram_guard_generation() != generation && !rdram_guard_pending() && waits == 2);
}

/* The renderer hears that marks were dropped once their work has completed
 * and before the access that conflicted with them goes ahead (the check has
 * not returned). */
static void test_released(void)
{
   reset();
   releases = 0;
   rdram_guard_drain();
   rdram_guard_retire();
   rdram_guard_close_epoch(5);
   CHECK(releases == 0); /* nothing was marked */

   rdram_guard_mark(0x200000, 8);
   rdram_guard_close_epoch(10);
   rdram_guard_mark(0x300000, 8);
   rdram_guard_before_dma(0x400000, 8);
   CHECK(releases == 0);
   rdram_guard_before_dma(0x200000, 8);
   CHECK(releases == 1 && completed_at_release == 10 && !marked_at_release);

   /* The next SyncFull drops an older closed set. */
   rdram_guard_close_epoch(20);
   rdram_guard_mark(0x200000, 8);
   rdram_guard_close_epoch(30);
   CHECK(releases == 2 && completed_at_release == 20);

   /* So do a conflict with the open set and turning the guard off. */
   rdram_guard_mark(0x500000, 8);
   rdram_guard_before_dma(0x500000, 8);
   CHECK(releases > 2 && !rdram_guard_pending());
   releases = 0;
   rdram_guard_mark(0x500000, 8);
   rdram_guard_set_enabled(0);
   CHECK(releases == 1);
   rdram_guard_set_enabled(1);
}

/* A frontend with the RDRAM pointer waits for the commands, not for a drain.
 * The marks stay, and nothing may count on them any more. */
static void test_frontend(void)
{
   reset();
   finishes = releases = 0;
   rdram_guard_before_frontend();
   CHECK(finishes == 0 && releases == 0); /* nothing was marked */
   rdram_guard_mark(0x200000, 8);
   rdram_guard_before_frontend();
   CHECK(finishes == 1 && releases == 1 && drains == 0);
   CHECK(rdram_guard_overlaps(0x200000, 8));
   rdram_guard_before_dma(0x200000, 8);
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

/* Every wait that blocks is counted under the access that caused it. */
static void test_wait_causes(void)
{
   struct rdram_guard_stats before, after;
   uint64_t d[RDRAM_GUARD_CAUSES];
   unsigned i;
   reset();
   memset(ram, 0, sizeof(ram));
   rdram_guard_get_stats(&before);

   rdram_guard_mark(0x100000, 8);
   rdram_guard_before_cpu_store(0x100000, 4, 1);          /* input write, CPU */
   rdram_guard_mark(0x100000, 8);
   rdram_guard_before_dma(0x100000, 8);                    /* input write, DMA */
   rdram_guard_mark_output(0x200000, 8);
   rdram_guard_before_cpu_store(0x200000, 4, 0);          /* output write */
   rdram_guard_mark_output(0x200000, 8);
   rdram_guard_before_cpu_load(0x200000, 4);              /* output read, CPU */
   rdram_guard_mark_output(0x200000, 8);
   rdram_guard_before_dma_read(0x200000, 8);              /* output read, DMA */
   rdram_guard_mark(0x300000, 8);
   rdram_guard_close_epoch(50);                           /* closes, no wait */
   rdram_guard_mark(0x300008, 8);
   rdram_guard_close_epoch(60);                           /* epoch limit: waits for 50 */
   rdram_guard_drain_for(RDRAM_GUARD_CAUSE_FRONTEND);     /* frontend */
   rdram_guard_drain();                                    /* nothing pending: no wait */

   rdram_guard_get_stats(&after);
   for (i = 0; i < RDRAM_GUARD_CAUSES; ++i)
      d[i] = after.waits[i] - before.waits[i];
   CHECK(d[RDRAM_GUARD_CAUSE_INPUT_WRITE] == 2);
   CHECK(d[RDRAM_GUARD_CAUSE_OUTPUT_WRITE] == 1);
   CHECK(d[RDRAM_GUARD_CAUSE_OUTPUT_READ] == 2);
   CHECK(d[RDRAM_GUARD_CAUSE_EPOCH_LIMIT] == 1);
   CHECK(d[RDRAM_GUARD_CAUSE_FRONTEND] == 1);
   CHECK(d[RDRAM_GUARD_CAUSE_OTHER] == 0);
}

/* Full speed runs without the guard unless a developer asks for it. */
static void test_session_default(void)
{
   CHECK(!rdram_guard_for_session(0, NULL));
   CHECK(!rdram_guard_for_session(0, ""));
   CHECK(!rdram_guard_for_session(0, "0"));
   CHECK(rdram_guard_for_session(0, "1"));
   CHECK(rdram_guard_for_session(1, NULL));
   CHECK(rdram_guard_for_session(1, "0"));
}

int main(void)
{
   rdram_guard_set_bank_router(router);
   rdram_guard_set_renderer(&renderer);
   rdram_guard_set_memory(ram);

   test_idle();
   test_exact_overlap();
   test_wrap_and_all();
   test_retire();
   test_dma();
   test_cpu_store();
   test_reads();
   test_epochs();
   test_released();
   test_frontend();
   test_wait_causes();
   test_session_default();

   printf("%s\n", failures ? "FAILED" : "ok");
   return failures ? 1 : 0;
}

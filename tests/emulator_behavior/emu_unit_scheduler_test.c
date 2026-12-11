/* The master clock's arithmetic and the event queue on their own, with no
 * CPU or device behind them (main/master_clock.h, main/scheduler.c).
 *
 * The clock: the three hardware clocks are whole numbers of its unit; Count
 * is read off it and a Count write moves only Count's base; the engines'
 * 32-bit Count word is folded in across its wrap; a clock that is not a whole
 * number of units converts without drift.
 *
 * The queue: master order (time, then priority, then insertion), placement
 * by position, its fixed capacity, and the saved form, which must be the
 * same bytes for the same state on every host and refuse what no writer
 * produces. */
#include "main/master_clock.h"
#include "main/scheduler.h"

#undef NDEBUG
#include <assert.h>
#include <string.h>

static void test_units(void)
{
   /* 93.75, 62.5 and 46.875 MHz. */
   assert(MCLOCK_HZ / MCLOCK_PER_PCLOCK == 93750000 && MCLOCK_HZ % MCLOCK_PER_PCLOCK == 0);
   assert(MCLOCK_HZ / MCLOCK_PER_RCP == 62500000 && MCLOCK_HZ % MCLOCK_PER_RCP == 0);
   assert(MCLOCK_HZ / MCLOCK_PER_COUNT == 46875000 && MCLOCK_HZ % MCLOCK_PER_COUNT == 0);
   assert(mclock_from_pclock(7) == 14 && mclock_from_rcp(7) == 21 && mclock_from_count(7) == 28);
   /* A full Count range does not overflow the conversion. */
   assert(mclock_from_count(UINT32_MAX) == INT64_C(4) * UINT32_MAX);
}

static void test_count_derivation(void)
{
   struct master_clock clock;
   mclock_t before;

   /* Power-on: Count already holds a value, and time zero is where it would
    * have read zero. */
   mclock_poweron(&clock, 0x5000);
   assert(clock.now == 4 * 0x5000 && clock.count_base == 0 && clock.window == 0x5000);
   assert(mclock_count_at(&clock, clock.now) == 0x5000);

   /* Count is the time in whole ticks: it holds for four units. */
   assert(mclock_count_at(&clock, clock.now + 3) == 0x5000);
   assert(mclock_count_at(&clock, clock.now + 4) == 0x5001);
   /* An event is taken at the first tick at or after its time. */
   assert(mclock_count_due(&clock, clock.now) == 0x5000);
   assert(mclock_count_due(&clock, clock.now + 1) == 0x5001);
   assert(mclock_count_due(&clock, clock.now + 4) == 0x5001);
   assert(mclock_count_due(&clock, clock.now + 5) == 0x5002);
   /* Before Count's base (an event that was due before power-on). */
   assert(mclock_count_at(&clock, -1) == UINT32_MAX && mclock_count_at(&clock, -4) == UINT32_MAX);
   assert(mclock_count_at(&clock, -5) == UINT32_MAX - 1);
   assert(mclock_count_due(&clock, -1) == 0 && mclock_count_due(&clock, -4) == UINT32_MAX);

   /* The engine ran 0x100 ticks. */
   assert(mclock_now(&clock, 0x5100) == 4 * 0x5100);
   assert(clock.now == 4 * 0x5000);      /* reading does not fold */
   mclock_fold(&clock, 0x5100);
   assert(clock.now == 4 * 0x5100 && clock.window == 0x5100);

   /* A write to Count moves its base and nothing else. */
   before = clock.now;
   mclock_set_count(&clock, 0xFFFFFFF0u);
   assert(clock.now == before && clock.window == 0xFFFFFFF0u);
   assert(clock.count_base == before - INT64_C(4) * 0xFFFFFFF0u);
   assert(mclock_count_at(&clock, clock.now) == 0xFFFFFFF0u);
   /* A time that was 40 ticks ahead still is: its Count moved with the write. */
   assert(mclock_count_due(&clock, before + 160) == 0x18);

   /* The word wraps; time does not. */
   mclock_fold(&clock, 0x10);
   assert(clock.now == before + 4 * 0x20 && mclock_count_at(&clock, clock.now) == 0x10);
   assert(clock.now - clock.count_base == INT64_C(4) * (INT64_C(0x100000000) + 0x10));

   /* The clock follows a word that was set back rather than reading it as
    * almost a whole turn of Count ahead. */
   mclock_fold(&clock, 0x0C);
   assert(clock.now == before + 4 * 0x1C && mclock_count_at(&clock, clock.now) == 0x0C);

   /* An engine may run more than half the Count range between folds (it
    * stops for an event up to half the range ahead, and overshoots). */
   before = clock.now;
   mclock_fold(&clock, 0x0C + 0x80000040u);
   assert(clock.now == before + INT64_C(4) * 0x80000040);
   before = clock.now;
   mclock_fold(&clock, clock.window + 0xEFFFFFFFu);
   assert(clock.now == before + INT64_C(4) * 0xEFFFFFFF);
   before = clock.now;
   mclock_fold(&clock, clock.window - MCLOCK_WORD_SETBACK);
   assert(clock.now == before - INT64_C(4) * MCLOCK_WORD_SETBACK);
}

static void test_count_to_time(void)
{
   struct master_clock clock;
   mclock_t now;

   mclock_poweron(&clock, 0);
   mclock_fold(&clock, 0x90000000u);
   mclock_set_count(&clock, 0x1000);
   now = clock.now;

   /* The nearest time with that Count: ahead, now, behind, and across the
    * wrap in both directions. */
   assert(mclock_time_of_count(&clock, 0x1000) == now);
   assert(mclock_time_of_count(&clock, 0x1400) == now + 4 * 0x400);
   assert(mclock_time_of_count(&clock, 0x0C00) == now - 4 * 0x400);
   assert(mclock_time_of_count(&clock, 0xFFFFFF00u) == now - 4 * 0x1100);
   assert(mclock_time_of_count(&clock, 0x80000FFFu) == now + INT64_C(4) * 0x7FFFFFFF);
   assert(mclock_time_of_count(&clock, 0x80001000u) == now - INT64_C(4) * 0x80000000);
   /* Whichever it is, it reads back as that Count. */
   assert(mclock_count_due(&clock, mclock_time_of_count(&clock, 0xFFFFFF00u)) == 0xFFFFFF00u);
   assert(mclock_count_due(&clock, mclock_time_of_count(&clock, 0x80001000u)) == 0x80001000u);

   /* The next wrap is strictly ahead, also when Count is zero now. */
   assert(mclock_next_count_wrap(&clock) == now + INT64_C(4) * (INT64_C(0x100000000) - 0x1000));
   assert(mclock_count_due(&clock, mclock_next_count_wrap(&clock)) == 0);
   mclock_set_count(&clock, 0);
   assert(mclock_next_count_wrap(&clock) == now + INT64_C(4) * INT64_C(0x100000000));
   mclock_set_count(&clock, UINT32_MAX);
   assert(mclock_next_count_wrap(&clock) == now + 4);
}

/* A clock that does not divide the master clock: the NTSC video clock. */
static void test_fractional_clock(void)
{
   const uint32_t hz = 48681812;
   const uint64_t line = 3094;          /* video clock cycles in a line */
   uint64_t remainder = 0, total = 0, cycles = 0;
   unsigned int i;

   for (i = 1; i <= 100000; i++)
   {
      const mclock_t units = mclock_from_clock(line, hz, &remainder);
      /* 11916.9 units: every line is one of the two whole numbers around it. */
      assert(units == 11916 || units == 11917);
      assert(remainder < hz);
      total += (uint64_t)units;
      cycles += line;
      /* No drift: the lines so far add up to their exact length, rounded down. */
      assert(total == cycles * (uint64_t)MCLOCK_HZ / hz);
      assert(remainder == cycles * (uint64_t)MCLOCK_HZ % hz);
   }

   /* The inverse counts the whole cycles that fit, from any carried fraction. */
   for (i = 0; i < 2000; i++)
   {
      const uint64_t carried = ((uint64_t)i * 7919 * 104729) % hz;
      const mclock_t elapsed = (mclock_t)i * 977;
      const uint64_t fit = mclock_to_clock(elapsed, hz, carried);
      uint64_t r = carried;
      assert(mclock_from_clock(fit, hz, &r) <= elapsed);
      r = carried;
      assert(mclock_from_clock(fit + 1, hz, &r) > elapsed);
   }

   /* A clock that does divide it loses nothing: the RCP's. */
   remainder = 0;
   assert(mclock_from_clock(1000, 62500000, &remainder) == mclock_from_rcp(1000) && remainder == 0);
}

static void expect_order(const struct scheduler *queue, const int *types, unsigned int count)
{
   unsigned int i;
   assert(queue->count == count);
   for (i = 0; i < count; i++)
      assert(queue->events[i].type == types[i]);
}

static void test_master_order(void)
{
   struct scheduler queue;

   scheduler_clear(&queue);
   assert(queue.count == 0 && scheduler_find(&queue, 1) == -1);

   /* By time, whatever the order of insertion; a negative time is earlier. */
   assert(scheduler_insert(&queue, 1, 300, 5));
   assert(scheduler_insert(&queue, 2, 100, 5));
   assert(scheduler_insert(&queue, 3, 200, 5));
   assert(scheduler_insert(&queue, 4, -50, 5));
   { const int order[] = { 4, 2, 3, 1 }; expect_order(&queue, order, 4); }

   /* At one time: by priority, lower first; then in order of insertion. */
   assert(scheduler_insert(&queue, 5, 200, 9));
   assert(scheduler_insert(&queue, 6, 200, 1));
   assert(scheduler_insert(&queue, 7, 200, 5));
   assert(scheduler_insert(&queue, 8, 200, 1));
   { const int order[] = { 4, 2, 6, 8, 3, 7, 5, 1 }; expect_order(&queue, order, 8); }
   assert(queue.events[2].time == 200 && queue.events[2].priority == 1);

   assert(scheduler_find(&queue, 3) == 4 && scheduler_find(&queue, 99) == -1);

   /* Removal closes the gap; a position past the end removes nothing. */
   scheduler_remove_at(&queue, 0);
   scheduler_remove_at(&queue, 3);
   scheduler_remove_at(&queue, 99);
   { const int order[] = { 2, 6, 8, 7, 5, 1 }; expect_order(&queue, order, 6); }

   /* The first of two events of one type is the one found. */
   assert(scheduler_insert(&queue, 7, 50, 0));
   assert(scheduler_find(&queue, 7) == 0);
}

static void test_positions_and_capacity(void)
{
   struct scheduler queue, before;
   unsigned int i;

   scheduler_clear(&queue);
   /* A caller's own order is kept as given, against time. */
   assert(scheduler_insert_at(&queue, 0, 1, 500, 0));
   assert(scheduler_insert_at(&queue, 1, 2, 100, 0));
   assert(scheduler_insert_at(&queue, 0, 3, 900, 0));
   assert(scheduler_insert_at(&queue, 2, 4, 700, 0));
   { const int order[] = { 3, 1, 4, 2 }; expect_order(&queue, order, 4); }
   assert(!scheduler_insert_at(&queue, 6, 5, 0, 0));   /* no gaps */
   assert(queue.count == 4);

   for (i = 4; i < SCHEDULER_CAPACITY; i++)
      assert(scheduler_insert(&queue, 100 + (int)i, 1000 + i, 0));
   assert(queue.count == SCHEDULER_CAPACITY);

   /* Full: both refuse and leave the queue as it was. */
   before = queue;
   assert(!scheduler_insert(&queue, 50, 0, 0));
   assert(!scheduler_insert_at(&queue, 0, 50, 0, 0));
   assert(queue.count == before.count);
   for (i = 0; i < SCHEDULER_CAPACITY; i++)
      assert(queue.events[i].type == before.events[i].type && queue.events[i].time == before.events[i].time);
}

static void test_saved_form(void)
{
   /* now 0x0102030405060708, base -2, two events. */
   static const unsigned char expected_head[20 + 2 * 12] = {
      0x08, 0x07, 0x06, 0x05, 0x04, 0x03, 0x02, 0x01,
      0xFE, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF,
      0x02, 0x00, 0x00, 0x00,
      0x20, 0x00, 0x00, 0x00,  0xF0, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF,
      0x01, 0x00, 0x00, 0x00,  0x88, 0x77, 0x66, 0x55, 0x44, 0x33, 0x22, 0x11
   };
   unsigned char saved[SCHEDULER_SAVE_SIZE], again[SCHEDULER_SAVE_SIZE], bad[SCHEDULER_SAVE_SIZE];
   struct master_clock clock = { INT64_C(0x0102030405060708), -2, 77 };
   struct master_clock loaded = { 1, 2, 3 }, untouched;
   struct scheduler queue, back, kept;
   unsigned int i;

   assert(SCHEDULER_SAVE_SIZE == 212);
   scheduler_clear(&queue);
   /* Saved in dispatch order, which here is not time order. */
   assert(scheduler_insert_at(&queue, 0, 0x20, -16, 3));
   assert(scheduler_insert_at(&queue, 1, 0x01, INT64_C(0x1122334455667788), 4));

   memset(saved, 0xAB, sizeof(saved));
   scheduler_save(&clock, &queue, saved);
   assert(memcmp(saved, expected_head, sizeof(expected_head)) == 0);
   for (i = sizeof(expected_head); i < SCHEDULER_SAVE_SIZE; i++)
      assert(saved[i] == 0);
   /* The same state gives the same bytes over any buffer. */
   memset(again, 0x5A, sizeof(again));
   scheduler_save(&clock, &queue, again);
   assert(memcmp(saved, again, sizeof(saved)) == 0);

   /* It reads back: the clock (the window is the caller's) and the events in
    * their saved order. */
   scheduler_clear(&back);
   assert(scheduler_load(&loaded, &back, saved));
   assert(loaded.now == clock.now && loaded.count_base == clock.count_base && loaded.window == 3);
   assert(back.count == 2);
   assert(back.events[0].type == 0x20 && back.events[0].time == -16);
   assert(back.events[1].type == 0x01 && back.events[1].time == INT64_C(0x1122334455667788));
   scheduler_save(&loaded, &back, again);
   assert(memcmp(saved, again, sizeof(saved)) == 0);

   /* A full queue fits, with no terminator needed. */
   scheduler_clear(&queue);
   for (i = 0; i < SCHEDULER_CAPACITY; i++)
      assert(scheduler_insert(&queue, 1 << (i % 12), 1000 - (mclock_t)i, 0));
   scheduler_save(&clock, &queue, saved);
   assert(scheduler_load(&loaded, &back, saved) && back.count == SCHEDULER_CAPACITY);
   for (i = 0; i < SCHEDULER_CAPACITY; i++)
      assert(back.events[i].type == queue.events[i].type && back.events[i].time == queue.events[i].time);

   /* What no writer produces is refused, and nothing is changed. */
   scheduler_clear(&queue);
   assert(scheduler_insert(&queue, 0x08, 40, 0));
   scheduler_save(&clock, &queue, saved);
   untouched = loaded;
   kept = back;

   memcpy(bad, saved, sizeof(bad));
   bad[16] = SCHEDULER_CAPACITY + 1;                  /* more events than fit */
   assert(!scheduler_load(&loaded, &back, bad));
   memcpy(bad, saved, sizeof(bad));
   bad[20 + 12] = 1;                                  /* an unused entry in use */
   assert(!scheduler_load(&loaded, &back, bad));
   memcpy(bad, saved, sizeof(bad));
   bad[SCHEDULER_SAVE_SIZE - 1] = 1;
   assert(!scheduler_load(&loaded, &back, bad));
   memcpy(bad, saved, sizeof(bad));
   bad[8] = 0x09; bad[9] = 0x07; bad[10] = 0x06; bad[11] = 0x05;   /* base after now */
   bad[12] = 0x04; bad[13] = 0x03; bad[14] = 0x02; bad[15] = 0x01;
   assert(!scheduler_load(&loaded, &back, bad));

   assert(loaded.now == untouched.now && loaded.count_base == untouched.count_base
         && loaded.window == untouched.window);
   assert(back.count == kept.count && back.events[0].time == kept.events[0].time);

   assert(scheduler_load(&loaded, &back, saved) && back.count == 1 && back.events[0].type == 0x08);
}

int main(void)
{
   test_units();
   test_count_derivation();
   test_count_to_time();
   test_fractional_clock();
   test_master_order();
   test_positions_and_capacity();
   test_saved_form();
   return 0;
}

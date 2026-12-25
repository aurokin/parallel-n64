/* The CPU's waits for the RDRAM bus (ri/rdram_bus.h), held to console figures
 * from Accu64 (revision 213c6c3b). Each case is the loop that was timed there:
 * a chain of uncached loads, each asked for as soon as the one before is back. */
#undef NDEBUG
#include <assert.h>
#include <stdio.h>
#include "ri/rdram_bus.h"

#define LINE mclock_from_rcp(3972)

struct loop
{
   uint32_t load, step, dma; /* addresses: the first load, from load to load, the RSP's */
   uint32_t period;          /* PClock from load to load on a free bus */
   uint32_t rdp;
   int refresh;
};

static uint32_t loads, sp_bytes;

/* Runs the loop for `pclocks` PClock with the RSP reading 4 KiB rows all along. */
static void run(const struct loop *l, uint32_t pclocks)
{
   struct rdram_bus bus;
   const mclock_t end = mclock_from_pclock(pclocks);
   mclock_t at = 0, cpu_had = 0;

   rdram_bus_reset(&bus);
   for (loads = 0; at < end; ++loads)
   {
      struct rdram_bus_load load = { 0, l->rdp };
      const uint32_t address = l->load + l->step * loads % 0x10000;

      while (l->dma && bus.sp_until < at + LINE)
         rdram_bus_sp_row(&bus, at, l->dma, 4096);
      if (l->refresh && at % LINE < mclock_from_rcp(RDRAM_BUS_REFRESH))
         load.refresh_until = at - at % LINE + mclock_from_rcp(RDRAM_BUS_REFRESH);
      cpu_had += mclock_from_rcp(RDRAM_BUS_CPU_WORD) + (l->dma >> 20 == address >> 20 ? mclock_from_rcp(2 * RDRAM_BUS_PAGE) : 0);
      at += mclock_from_pclock(l->period + rdram_bus_cpu_access(&bus, at, address, 4, 1, &load));
   }
   /* The RSP has the rest, less the refreshes and a row to open every 2 KiB. */
   cpu_had += at / LINE * mclock_from_rcp(RDRAM_BUS_REFRESH);
   sp_bytes = l->dma ? (uint32_t)((at - cpu_had) * 2048 / mclock_from_rcp(16 * RDRAM_BUS_PACKET + RDRAM_BUS_PAGE)) : 0;
}

static void expect(const char *what, double value, double low, double high)
{
   printf("%-58s %9.2f  (%.2f to %.2f)\n", what, value, low, high);
   fflush(stdout);
   assert(value >= low && value <= high);
}

int main(void)
{
   /* Test 2840: loads in 12,000 Count beside a DMA that never ends, in its bank,
    * in the other bank of its chip and on another chip, with the loop as it is
    * and with one clock more. The loop takes 43.5 and 45 PClock on a free bus,
    * which are both whole RCP cycles; 44 stands for the first here. */
   static const struct { uint32_t address, low[2], high[2], bytes_low[2], bytes_high[2]; } places[] = {
      { 0x626e40, { 387, 263 }, { 394, 269 }, { 48608, 65792 }, { 50144, 67456 } },
      { 0x726e40, { 319, 312 }, { 326, 319 }, { 77592, 78104 }, { 79640, 80152 } },
      { 0x426e40, { 319, 313 }, { 325, 319 }, { 77592, 78104 }, { 79384, 80152 } },
   };
   struct loop l;
   unsigned i, extra;

   for (i = 0; i < 3; ++i)
      for (extra = 0; extra < 2; ++extra)
      {
         char what[80];
         const struct loop beside = { places[i].address, 0, 0x64f000, 43 + 2 * extra, 0, 1 };
         run(&beside, 24000);
         sprintf(what, "2840, DMA at 64F000, loads at %X, %u clocks more", places[i].address, extra);
         expect(what, loads, places[i].low[extra] * 0.99, places[i].high[extra] * 1.01);
         expect("  bytes the RSP moves meanwhile", sp_bytes, places[i].bytes_low[extra] * 0.99, places[i].bytes_high[extra] * 1.01);
      }
   l = (struct loop){ 0x626e40, 0, 0, 45, 0, 1 };
   run(&l, 24000);
   expect("2840, no DMA, one clock more", loads, 524, 532);

   /* Tests 948 to 980: 64 loads, longer by this much each, in PClock. */
   l = (struct loop){ 0x200000, 16, 0x210000, 33, 0, 0 };
   run(&l, 64 * 61);
   expect("948 to 959, RSP DMA, per load", 64.0 * 61 / loads - 33, 27, 32);
   l = (struct loop){ 0x200000, 16, 0, 33, 256, 0 };
   run(&l, 64 * 52);
   expect("975 to 980, RDP fill, per load", 64.0 * 52 / loads - 33, 16.4, 23);
   /* Tests 942 to 947: every load in another row of one bank. */
   l = (struct loop){ 0x200000, 2048, 0, 33, 0, 0 };
   run(&l, 64 * 40);
   expect("942 to 947, another row each, per load", 64.0 * 40 / loads - 33, 7, 10.3);

   /* A bank keeps its row while others are used, and a line written back
    * brings its own page time but leaves its row open (test 2512). */
   {
      const struct rdram_bus_load idle = { 0, 0 };
      struct rdram_bus bus;
      rdram_bus_reset(&bus);
      assert(rdram_bus_cpu_access(&bus, 1000, 0x100000, 4, 1, &idle) == 7);
      assert(rdram_bus_cpu_access(&bus, 2000, 0x200000, 4, 1, &idle) == 8);
      assert(rdram_bus_cpu_access(&bus, 3000, 0x1007fc, 4, 1, &idle) == 0);
      assert(rdram_bus_cpu_access(&bus, 4000, 0x100800, 16, 0, &idle) == 0);
      assert(rdram_bus_cpu_access(&bus, 5000, 0x100810, 16, 1, &idle) == 0);
      assert(rdram_bus_cpu_access(&bus, 6000, 0x100000, 16, 1, &idle) == 7);
      /* A DMA that has ended costs nothing. */
      rdram_bus_sp_row(&bus, 7000, 0x300000, 128);
      assert(rdram_bus_cpu_access(&bus, 7000 + mclock_from_rcp(19), 0x100000, 4, 1, &idle) == 0);
   }

   /* An RSP DMA closes the CPU's row in its own bank, and closes it again after
    * every access of the CPU beside it, but leaves other banks alone. */
   {
      const struct rdram_bus_load idle = { 0, 0 };
      const mclock_t ended = 1000 + mclock_from_rcp(8 * 19 + 200);
      struct rdram_bus bus;
      rdram_bus_reset(&bus);
      rdram_bus_cpu_access(&bus, 100, 0x100000, 4, 1, &idle);
      rdram_bus_cpu_access(&bus, 200, 0x200000, 4, 1, &idle);
      assert(rdram_bus_row_open(&bus, 0x100000) && rdram_bus_row_open(&bus, 0x200000));
      rdram_bus_sp_row(&bus, 1000, 0x180000, 1024);
      assert(!rdram_bus_row_open(&bus, 0x100000) && rdram_bus_row_open(&bus, 0x200000));
      for (i = 0; i < 2; ++i)
      {
         rdram_bus_cpu_access(&bus, 1010 + 100 * i, 0x100000, 4, 1, &idle);
         rdram_bus_cpu_access(&bus, 1050 + 100 * i, 0x200000, 4, 1, &idle);
         assert(!rdram_bus_row_open(&bus, 0x100000) && rdram_bus_row_open(&bus, 0x200000));
      }
      /* Once it has ended, the CPU opens its row again and keeps it. */
      assert(bus.sp_until < ended);
      assert(rdram_bus_cpu_access(&bus, ended, 0x100000, 16, 0, &idle) == 0);
      assert(rdram_bus_row_open(&bus, 0x100000));
      rdram_bus_sp_row(&bus, 2 * ended, 0x180000, 1024);
      assert(rdram_bus_cpu_access(&bus, 3 * ended, 0x100000, 4, 1, &idle) >= 7);
      assert(rdram_bus_row_open(&bus, 0x100000));
      /* So does an access that gets the bus only when the DMA ends. */
      rdram_bus_sp_row(&bus, 4 * ended, 0x180000, 8);
      rdram_bus_cpu_access(&bus, 4 * ended, 0x100000, 4, 1, &idle);
      assert(rdram_bus_row_open(&bus, 0x100000));
   }

   /* DMA_BUSY and DMA_FULL: 12 clocks of setup, then the packets. One behind
    * another waits for it and needs no setup of its own. */
   {
      struct rdram_bus bus, loaded;
      unsigned char state[RDRAM_BUS_SAVE_SIZE];
      const mclock_t at = 7000, first = at + mclock_from_rcp(12 + 19), second = first + mclock_from_rcp(8 + 3);
      rdram_bus_reset(&bus);
      assert(!rdram_bus_sp_busy(&bus, 0) && !rdram_bus_sp_full(&bus, 0));
      rdram_bus_sp_dma(&bus, at);
      rdram_bus_sp_row(&bus, at, 0x300000, 128);
      assert(rdram_bus_sp_busy(&bus, first - 1) && !rdram_bus_sp_busy(&bus, first));
      assert(!rdram_bus_sp_full(&bus, at));
      rdram_bus_sp_dma(&bus, at + 9);
      rdram_bus_sp_row(&bus, at + 9, 0x300080, 64);
      assert(rdram_bus_sp_full(&bus, first - 1) && !rdram_bus_sp_full(&bus, first));
      assert(rdram_bus_sp_busy(&bus, second - 1) && !rdram_bus_sp_busy(&bus, second));
      rdram_bus_save(&bus, at + 20, state);
      rdram_bus_load(&loaded, at + 1020, state);
      assert(rdram_bus_sp_full(&loaded, first + 999) && !rdram_bus_sp_full(&loaded, first + 1000));
      assert(rdram_bus_sp_busy(&loaded, second + 999) && !rdram_bus_sp_busy(&loaded, second + 1000));
      rdram_bus_save(&bus, second, state);
      rdram_bus_load(&loaded, 50, state);
      assert(!rdram_bus_sp_busy(&loaded, 50) && !rdram_bus_sp_full(&loaded, 50));
   }

   /* A packet of a damaged state that starts in a minute keeps the CPU no longer
    * than one that is due. */
   {
      static const unsigned char state[RDRAM_BUS_SAVE_SIZE] = { 0, 0, 0, 0xff, 0, 0, 0, 0, 0, 0, 0, 0, 4 };
      const struct rdram_bus_load idle = { 0, 0 };
      struct rdram_bus bus;
      rdram_bus_load(&bus, 1000, state);
      assert(rdram_bus_cpu_access(&bus, 1000, 0x400000, 4, 1, &idle) < 100000);
   }

   /* A saved bus goes on as the first one does, at another machine time. */
   {
      const struct rdram_bus_load idle = { 0, 0 };
      struct rdram_bus bus, loaded;
      unsigned char state[RDRAM_BUS_SAVE_SIZE];
      rdram_bus_reset(&bus);
      rdram_bus_sp_row(&bus, 0, 0x64f000, 4096);
      rdram_bus_cpu_access(&bus, 100, 0x626e40, 4, 1, &idle);
      rdram_bus_cpu_access(&bus, 200, 0x726e40, 4, 1, &idle);
      rdram_bus_save(&bus, 300, state);
      rdram_bus_load(&loaded, 9300, state);
      for (i = 0; i < 20; ++i)
         assert(rdram_bus_cpu_access(&bus, 400 + 150 * i, 0x626e40 + 4096 * i, 16, 1, &idle) ==
               rdram_bus_cpu_access(&loaded, 9400 + 150 * i, 0x626e40 + 4096 * i, 16, 1, &idle));
   }
   return 0;
}

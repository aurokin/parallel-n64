/* What a program meets behind a CPU write to the cartridge, on the real CPU
 * engines and at both speeds. The write keeps the PI busy for 134 RCP cycles
 * (pi_controller.h): a DMA asked for in that time is dropped with the error
 * bit, a read returns the written value, a second write is dropped. After it
 * the DMA runs and the read sees the ROM. LATE lies past those cycles but
 * inside the 0x1000 Count that a write once took at full speed. */
#include <stdio.h>

#include "support/cpu_harness.h"
#include "main/device.h"
#include "main/main.h"

#define NOW 0u
#define LATE 500u        /* Count, 10.7 microseconds */
#define SETTLED 12000u   /* Count, longer than any transfer here at full speed */
#define RESULTS 0x3000u
#define DEST 0x4000u
#define SOURCE 0x1000u   /* in the ROM */
#define WRITTEN 0x12340001u
#define ROM_WORD 0x5A5A0001u

enum { DMA_NOW_STATUS, DMA_NOW_DATA, DMA_LATE_STATUS, DMA_LATE_DATA, READ_NOW, READ_LATE,
       TWICE_STATUS, TWICE_READ, RESULT_COUNT };

static const struct { const char *what; uint32_t want; } expected[RESULT_COUNT] = {
   { "PI error bit after a DMA behind the write", PI_STATUS_ERROR },
   { "RDRAM after that DMA", 0 },
   { "PI error bit after a DMA 500 Count later", 0 },
   { "RDRAM after that DMA", ROM_WORD },
   { "read behind the write", WRITTEN },
   { "read 500 Count later", ROM_WORD },
   { "PI error bit after a second write", PI_STATUS_ERROR },
   { "read behind the second write", WRITTEN },
};

static unsigned device_time;
static void prepare(void) { g_dev.pi.device_time = device_time; }

/* Waits until `count` Count have passed since the wait began. */
static void wait_count(struct mips_program *p, uint32_t count)
{
   if (!count)
      return;
   emit_li(p, T6, count);
   emit(p, mips_mfc0(T4, 9));
   emit(p, mips_mfc0(T5, 9));
   emit(p, mips_r(T5, T4, T5, 0, 0x23));    /* SUBU */
   emit(p, mips_r(T5, T6, T5, 0, 0x2B));    /* SLTU */
   emit(p, mips_bne(T5, R0, -4));
   emit(p, mips_nop());
}

/* Until the PI is idle; then its error bit and interrupt are cleared. */
static void settle(struct mips_program *p)
{
   wait_count(p, SETTLED);
   emit(p, mips_lw(T5, PI_STATUS_REG * 4, S1));
   emit(p, mips_i(0x0C, T5, T5, PI_STATUS_DMA_BUSY | PI_STATUS_IO_BUSY));
   emit(p, mips_bne(T5, R0, -3));
   emit(p, mips_nop());
   emit(p, mips_addiu(T5, R0, PI_STATUS_RESET | PI_STATUS_CLR_INTR));
   emit(p, mips_sw(T5, PI_STATUS_REG * 4, S1));
}

static void keep(struct mips_program *p, unsigned result) { emit(p, mips_sw(T0, (int16_t)(4 * result), S2)); }

static void keep_error(struct mips_program *p, unsigned result)
{
   emit(p, mips_lw(T0, PI_STATUS_REG * 4, S1));
   emit(p, mips_i(0x0C, T0, T0, PI_STATUS_ERROR));
   keep(p, result);
}

static void dma_after(struct mips_program *p, uint32_t delay, unsigned result)
{
   emit(p, mips_sw(R0, 0, S3));
   emit_li(p, T0, DEST);
   emit(p, mips_sw(T0, PI_DRAM_ADDR_REG * 4, S1));
   emit_li(p, T0, 0x10000000 + SOURCE);
   emit(p, mips_sw(T0, PI_CART_ADDR_REG * 4, S1));
   emit(p, mips_addiu(T1, R0, 0xff));
   emit(p, mips_sw(S4, 0, S0));
   wait_count(p, delay);
   emit(p, mips_sw(T1, PI_WR_LEN_REG * 4, S1));
   keep_error(p, result);
   settle(p);
   emit(p, mips_lw(T0, 0, S3));
   keep(p, result + 1);
}

static void read_after(struct mips_program *p, uint32_t delay, unsigned result)
{
   emit(p, mips_sw(S4, 0, S0));
   wait_count(p, delay);
   emit(p, mips_lw(T0, 0, S0));
   keep(p, result);
   settle(p);
}

static void build(struct mips_program *p)
{
   p->count = 0;
   emit_li(p, S0, 0xB0000000 + SOURCE);
   emit_li(p, S1, 0xA4600000);
   emit_li(p, S2, 0xA0000000 + RESULTS);
   emit_li(p, S3, 0xA0000000 + DEST);
   emit_li(p, S4, WRITTEN);
   settle(p);
   dma_after(p, NOW, DMA_NOW_STATUS);
   dma_after(p, LATE, DMA_LATE_STATUS);
   read_after(p, NOW, READ_NOW);
   read_after(p, LATE, READ_LATE);
   emit(p, mips_sw(S4, 0, S0));
   emit(p, mips_sw(S3, 0, S0));
   keep_error(p, TWICE_STATUS);
   emit(p, mips_lw(T0, 0, S0));
   keep(p, TWICE_READ);
   emit_stop(p);
}

int main(void)
{
   static struct mips_program p;
   const uint32_t rom[] = { ROM_WORD, ROM_WORD };
   enum cpu_engine engine;
   int failures = 0;
   unsigned i;

   build(&p);
   cpu_harness_set_prepare_hook(prepare);
   for (engine = ENGINE_PURE; engine <= ENGINE_CACHED; ++engine)
      for (device_time = 0; device_time < 2; ++device_time)
      {
         const char *speed = device_time ? "N64 speed" : "full speed";
         cpu_harness_load_rom(SOURCE, rom, 2);
         if (cpu_harness_run(engine, p.words, p.count, 0x1000) != 1)
         {
            printf("FAIL %s, %s: the program did not end\n", cpu_engine_names[engine], speed);
            ++failures;
            continue;
         }
         for (i = 0; i < RESULT_COUNT; ++i)
         {
            const uint32_t got = cpu_harness_read_word(RESULTS + 4 * i);
            if (got == expected[i].want)
               continue;
            printf("FAIL %s, %s, %s: %08x, want %08x\n", cpu_engine_names[engine], speed, expected[i].what,
                   (unsigned)got, (unsigned)expected[i].want);
            ++failures;
         }
      }
   if (!failures)
      printf("ok CPU writes to the cartridge, DMAs and reads behind them\n");
   return failures != 0;
}

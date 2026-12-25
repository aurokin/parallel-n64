/* Rocket: Robot on Wheels: a cartridge load into the buffer of the last one
 * leaves alone what the CPU has stored there since, until a CACHE instruction
 * drops data cache lines (pi_controller.c, cpu_has_buffer_cached). For any
 * other title every load writes its buffer.
 *
 * Every case loads the buffer, stores a word into it, may run a CACHE
 * instruction or another load, loads the buffer again and reads the word. At
 * N64 speed a load's bytes arrive after its request; a load that writes nothing
 * must not start that either. */
#include <stdio.h>

#include "support/cpu_harness.h"
#include "main/device.h"
#include "main/main.h"
#include "main/rom.h"

#define CODE   0x1000u
#define BUFFER 0x00004000u
#define OTHER  0x00005000u
#define ROM    0x1000u
#define LOADED 0x11223344u
#define STORED 0x80005678u

static int failures;

static void emit_load(struct mips_program *p, uint32_t dram, uint32_t rom, uint32_t length)
{
   emit_li(p, T0, 0xA4600000u);
   emit_li(p, T1, dram);
   emit(p, mips_sw(T1, 0x0, T0));
   emit_li(p, T1, 0x10000000u + rom);
   emit(p, mips_sw(T1, 0x4, T0));
   emit_li(p, T1, length - 1);
   emit(p, mips_sw(T1, 0xC, T0));
   emit(p, mips_lw(T2, 0x10, T0));                 /* until neither busy bit is set */
   emit(p, mips_i(0x0C, T2, T2, 3));               /* andi */
   emit(p, mips_i(0x05, T2, R0, (uint16_t)-3));    /* bne */
   emit(p, mips_nop());
}

struct variant {
   const char *name;
   int cache_op;            /* -1: none */
   uint32_t other_dram;     /* 0: no load between */
   uint32_t want;           /* for the title; LOADED for any other */
};

static uint32_t title;
static unsigned n64_speed;
static void set_title(void)
{
   g_dev.r4300.special_rom = title;
   g_dev.pi.device_time = n64_speed;
}

static void run(enum cpu_engine engine, const struct variant *v)
{
   const uint32_t words[4] = { LOADED, 0x55667788, 0x99aabbcc, 0xddeeff00 };
   struct mips_program p = {0};
   const uint32_t want = title == ROCKET_ROBOT ? v->want : LOADED;
   uint32_t got;
   int stopped;

   cpu_harness_load_rom(ROM, words, 4);
   emit_load(&p, BUFFER, ROM, 0x40);
   emit_li(&p, S0, 0x80000000u + BUFFER);
   emit_li(&p, T3, STORED);
   emit(&p, mips_sw(T3, 0, S0));
   if (v->cache_op >= 0)
      emit(&p, mips_cache((unsigned)v->cache_op, 0, S0));
   if (v->other_dram)
      emit_load(&p, v->other_dram, ROM, 0x40);
   emit_load(&p, BUFFER, ROM, 0x40);
   emit(&p, mips_lw(S1, 0, S0));
   emit(&p, mips_lw(S2, 4, S0));
   emit_stop(&p);

   stopped = cpu_harness_run(engine, p.words, p.count, CODE);
   got = (uint32_t)cpu_harness_gpr(S1);
   if (!stopped || got != want || (uint32_t)cpu_harness_gpr(S2) != words[1]) {
      printf("FAIL %s, %s speed, title %u, %s: stopped %d, %08x (want %08x), %08x\n", cpu_engine_names[engine],
             n64_speed ? "N64" : "full", (unsigned)title, v->name, stopped, got, want, (uint32_t)cpu_harness_gpr(S2));
      failures++;
   }
}

int main(void)
{
   static const struct variant variants[] = {
      { "nothing between",                    -1,   0,     STORED },
      { "after Hit_Writeback_D",              0x19, 0,     STORED },
      { "after an instruction cache op",      0x10, 0,     STORED },
      { "after Index_Writeback_Invalidate_D", 0x01, 0,     LOADED },
      { "after Hit_Invalidate_D",             0x11, 0,     LOADED },
      { "after Hit_Writeback_Invalidate_D",   0x15, 0,     LOADED },
      { "after a load elsewhere",             -1,   OTHER, LOADED },
   };
   static const uint32_t titles[] = { NORMAL_ROM, ROCKET_ROBOT };
   static const enum cpu_engine engines[] = { ENGINE_PURE, ENGINE_CACHED, ENGINE_BLOCK_JIT };
   size_t t, e, i;

   cpu_harness_set_prepare_hook(set_title);
   for (t = 0; t < 4; ++t) {
      title = titles[t & 1];
      n64_speed = (unsigned)t >> 1;
      for (e = 0; e < sizeof(engines) / sizeof(engines[0]); ++e)
         for (i = 0; i < sizeof(variants) / sizeof(variants[0]); ++i)
            run(engines[e], &variants[i]);
   }
   if (!failures)
      printf("ok repeated cartridge loads on every engine\n");
   return failures != 0;
}

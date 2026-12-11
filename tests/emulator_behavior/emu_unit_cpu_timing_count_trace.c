/* Prints a trace of emulated Count and machine state for one workload on
 * each engine. The same source is built twice, without and with
 * CPU_TIMING_INSTRUMENT, and emu.unit.cpu_timing_count_parity requires the
 * two traces to be identical: the instrument watches the pure interpreter
 * without changing what it emulates.
 *
 * The workload runs about two million instructions through everything the
 * instrument hooks or models: conflicting cache lines, uncached accesses,
 * multiply and divide, floating point, CACHE, likely branches, SYSCALL and
 * its ERET, Compare interrupts, an idle loop the interpreter skips, and
 * several VI periods.
 *
 * The instrumented build takes an output path as its only argument, writes
 * the instrument's records there and fails if the instrument saw nothing. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "support/cpu_harness.h"

#ifdef CPU_TIMING_INSTRUMENT
#include "r4300/cpu_timing_instrument.h"
#endif

#define CODE 0x00001000u
#define DATA 0x80100000u
#define UNCACHED 0xA0180000u
#define RESULTS 0x00200000u
#define OUTER_ITERATIONS 3200
#define TIMER_PERIOD 20000

static uint32_t mips_fpu(unsigned fmt, unsigned ft, unsigned fs, unsigned fd, unsigned fn)
{ return (0x11u << 26) | (fmt << 21) | (ft << 16) | (fs << 11) | (fd << 6) | fn; }
static uint32_t mips_special(unsigned rs, unsigned rt, unsigned rd, unsigned fn) { return mips_r(rs, rt, rd, 0, fn); }
static int16_t back_to(const struct mips_program *p, size_t target) { return (int16_t)((int)target - (int)p->count - 1); }

static unsigned frames;

static void frame_end(void)
{
   printf("  frame %u count %08x\n", frames++, cpu_harness_cp0(9));
}

/* General exception vector: SYSCALL returns to the next instruction and
 * counts in s6; the Compare interrupt moves Compare on and counts in s7. */
static void load_handler(void)
{
   struct mips_program h;
   size_t branch;

   h.count = 0;
   emit(&h, mips_mfc0(K0, 13));
   emit(&h, mips_i(0x0C, K0, K0, 0x7C));               /* andi k0, k0, ExcCode */
   branch = emit(&h, mips_bne(K0, R0, 0));
   emit(&h, mips_nop());
   emit(&h, mips_mfc0(K0, 9));
   emit(&h, mips_addiu(K0, K0, TIMER_PERIOD));
   emit(&h, mips_mtc0(K0, 11));
   emit(&h, mips_addiu(S7, S7, 1));
   emit(&h, mips_eret());
   h.words[branch] = mips_bne(K0, R0, (int16_t)(h.count - branch - 1));
   emit(&h, mips_mfc0(K0, 14));
   emit(&h, mips_addiu(K0, K0, 4));
   emit(&h, mips_mtc0(K0, 14));
   emit(&h, mips_addiu(S6, S6, 1));
   emit(&h, mips_eret());
   cpu_harness_load(0x180, h.words, h.count);
}

static void build_workload(struct mips_program *p)
{
   size_t outer, inner, idle;

   p->count = 0;
   emit_li(p, V1, DATA);
   emit_li(p, S0, UNCACHED);
   emit_li(p, S1, 0x80000000u | RESULTS);
   emit(p, mips_mfc0(T0, 9));
   emit(p, mips_addiu(T0, T0, TIMER_PERIOD));
   emit(p, mips_mtc0(T0, 11));
   emit_li(p, T0, 0x34008001u);                        /* CU1, FR, IM7, IE */
   emit(p, mips_mtc0(T0, 12));
   emit_li(p, S2, OUTER_ITERATIONS);

   outer = p->count;
   emit(p, mips_or(T1, V1, R0));
   emit(p, mips_ori(T0, R0, 96));
   inner = p->count;
   emit(p, mips_lw(T2, 0, T1));
   emit(p, mips_special(T3, T2, T3, 0x21));            /* addu t3, t3, t2 */
   emit(p, mips_sw(T3, 0x2000, T1));                   /* same index, other page */
   emit(p, mips_addiu(T0, T0, -1));
   emit(p, mips_bne(T0, R0, back_to(p, inner)));
   emit(p, mips_addiu(T1, T1, 16));

   emit(p, mips_mult(T3, S2));
   emit(p, mips_mflo(T4));
   emit(p, mips_special(T4, S2, 0, 0x1A));             /* div t4, s2 */
   emit(p, mips_mfhi(T5));
   emit(p, (0x11u << 26) | (4u << 21) | (T4 << 16) | (2u << 11));   /* mtc1 t4, f2 */
   emit(p, mips_fpu(20, 0, 2, 2, 32));                 /* cvt.s.w f2, f2 */
   emit(p, mips_fpu(16, 2, 2, 4, 2));                  /* mul.s f4, f2, f2 */
   emit(p, mips_fpu(16, 2, 4, 6, 0));                  /* add.s f6, f4, f2 */
   emit(p, mips_i(0x39, V1, 6, 8));                    /* swc1 f6, 8(v1) */
   emit(p, mips_sw(T5, 0, S0));
   emit(p, mips_lw(T6, 0, S0));
   emit(p, mips_cache(0x19, 0, V1));                   /* Hit_Write_Back (D) */
   emit(p, mips_cache(0x00, 0x40, V1));                /* Index_Invalidate (I) */
   emit(p, mips_i(0x14, R0, S2, 1));                   /* beql zero, s2: not taken */
   emit(p, mips_addiu(T7, T7, 1));
   emit(p, mips_i(0x15, S2, R0, 1));                   /* bnel s2, zero: taken */
   emit(p, mips_addiu(T7, T7, 2));
   emit(p, mips_nop());
   emit(p, 0x0000000Cu);                               /* syscall */
   emit(p, mips_mfc0(T8, 9));
   emit(p, mips_r(0, S3, T9, 5, 0));                   /* sll t9, s3, 5 */
   emit(p, mips_special(T9, S3, S3, 0x23));            /* subu s3, t9, s3 */
   emit(p, mips_special(S3, T8, S3, 0x21));            /* addu s3, s3, t8 */
   emit(p, mips_addiu(S2, S2, -1));
   emit(p, mips_bne(S2, R0, back_to(p, outer)));
   emit(p, mips_nop());

   /* Idle until two more Compare interrupts have been taken. */
   emit(p, mips_addiu(S5, S7, 2));
   idle = p->count;
   emit(p, mips_bne(S7, S5, back_to(p, idle)));
   emit(p, mips_nop());

   emit(p, mips_sw(S3, 0, S1));
   emit(p, mips_sw(S6, 4, S1));
   emit(p, mips_sw(S7, 8, S1));
   emit(p, mips_sw(T7, 12, S1));
   emit(p, mips_mfc0(S4, 9));
   emit_stop(p);
}

static uint64_t rdram_digest(void)
{
   uint64_t h = UINT64_C(0xcbf29ce484222325);
   uint32_t address;

   for (address = 0; address < CPU_HARNESS_RDRAM_SIZE; address += 4)
      h = (h ^ cpu_harness_read_word(address)) * UINT64_C(0x100000001b3);
   return h;
}

int main(int argc, char **argv)
{
   struct mips_program p;
   enum cpu_engine e;
   int failures = 0;

#ifdef CPU_TIMING_INSTRUMENT
   if (argc != 2)
   {
      fprintf(stderr, "usage: %s <instrument-output.jsonl>\n", argv[0]);
      return 2;
   }
   setenv("PARALLEISH_CPU_TIMING_OUT", argv[1], 1);
   setenv("PARALLEISH_CPU_TIMING_WINDOW_VIS", "1", 1);
#else
   (void)argc;
   (void)argv;
#endif

   setvbuf(stdout, NULL, _IONBF, 0);
   build_workload(&p);
   cpu_harness_set_frame_hook(frame_end);
   for (e = ENGINE_PURE; e <= ENGINE_DYNAREC; ++e)
   {
      int i;

      frames = 0;
      printf("engine %s\n", cpu_engine_names[e]);
      load_handler();
      if (!cpu_harness_run(e, p.words, p.count, CODE))
      {
         printf("  did not stop\n");
         ++failures;
         continue;
      }
      printf("  final count %08x compare %08x status %08x cause %08x epc %08x\n",
             cpu_harness_cp0(9), cpu_harness_cp0(11), cpu_harness_cp0(12),
             cpu_harness_cp0(13), cpu_harness_cp0(14));
      for (i = 0; i < 32; ++i)
         printf("  r%d %016llx\n", i, (unsigned long long)cpu_harness_gpr((unsigned)i));
      printf("  results %08x syscalls %u interrupts %u likely %u\n",
             cpu_harness_read_word(RESULTS), cpu_harness_read_word(RESULTS + 4),
             cpu_harness_read_word(RESULTS + 8), cpu_harness_read_word(RESULTS + 12));
      printf("  rdram %016llx frames %u\n", (unsigned long long)rdram_digest(), frames);
      if (cpu_harness_read_word(RESULTS + 4) != OUTER_ITERATIONS
          || cpu_harness_read_word(RESULTS + 8) < 10 || frames < 4)
      {
         printf("  workload did not cover syscalls, interrupts and frames\n");
         ++failures;
      }
#ifdef CPU_TIMING_INSTRUMENT
      if (e == ENGINE_PURE)
      {
         /* Goes to stderr: the instrumented trace must stay byte-identical. */
         struct cpu_timing_window w;
         cpu_timing_snapshot(&w);
         fprintf(stderr, "instrument: window %llu, %llu instructions and %llu PClock in the open window, "
                 "%llu idle skips\n", (unsigned long long)w.index,
                 (unsigned long long)w.instructions,
                 (unsigned long long)cpu_timing_window_pclock(&w),
                 (unsigned long long)w.event[CT_E_IDLE_SKIP]);
         if (w.index < 4 || !w.instructions)
         {
            fprintf(stderr, "instrument recorded nothing\n");
            ++failures;
         }
      }
#endif
   }
   return failures ? 1 : 0;
}

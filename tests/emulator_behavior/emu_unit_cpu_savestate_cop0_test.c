/* A savestate carries the COP0 state the M64+SAVE body has no room for (the
 * "PRCP" chunk, docs/SAVESTATE_FORMAT.md): a run that saves and continues and
 * a run that loads that state and continues read back the same values, and
 * the same as a run without either (ADR-0019).
 *
 * Before the save point the program leaves non-trivial values where only
 * PRCP holds them: bits 63:32 of EPC, ErrorEPC, Context, XContext and EntryHi
 * (none a sign extension of bits 31:0), the 64-bit CP0 latch, and TLB entry 1
 * for 0x00000000_80002000 (VPN2 bit 18 set, bits 39:32 and the region 0: what
 * a state without PRCP would take for 0xFFFFFFFF_80002000). After it the
 * program reads them back with DMFC0 and TLBR. BadVAddr's upper half is
 * stored too, but a 32-bit program cannot leave anything there that is not
 * the sign extension of the low half, so it is not checked here.
 *
 * "load" saves, puts the state PRCP holds back to what a fresh process has
 * (upper halves 0, latch 0), drops decoded code and loads what it saved, as
 * emu.unit.cpu_savestate_resume does. It first loads the state with the chunk
 * hidden, which must not keep the latch the process has. */
#include <stdio.h>
#include <string.h>

#include "support/cpu_harness.h"
#include "main/savestates.h"
#include "r4300/cached_interp.h"
#include "r4300/cp0_private.h"
#include "r4300/r4300_core.h"

#define CODE 0x00001000u

enum resume { NONE, SAVE, LOAD };
static const char *const resume_names[] = { "no save", "save", "fresh load" };
static enum resume mode;

static unsigned char state[24u << 20];
static int hook_failures;

static uint32_t mips_dmtc0(unsigned rt, unsigned rd) { return (0x10u << 26) | (5u << 21) | (rt << 16) | (rd << 11); }
static uint32_t mips_dmfc0(unsigned rt, unsigned rd) { return (0x10u << 26) | (1u << 21) | (rt << 16) | (rd << 11); }
static uint32_t mips_dsll32(unsigned rd, unsigned rt) { return mips_r(0, rt, rd, 0, 0x3C); }
static uint32_t mips_dsrl32(unsigned rd, unsigned rt) { return mips_r(0, rt, rd, 0, 0x3E); }
static uint32_t mips_tlbr(void) { return 0x42000001u; }

/* rt = value, through T9. */
static void emit_li64(struct mips_program *p, unsigned rt, uint64_t value)
{
   emit_li(p, rt, (uint32_t)(value >> 32));
   emit(p, mips_dsll32(rt, rt));
   emit_li(p, T9, (uint32_t)value);
   emit(p, mips_dsll32(T9, T9));
   emit(p, mips_dsrl32(T9, T9));
   emit(p, mips_or(rt, rt, T9));
}

static const struct { unsigned reg; uint64_t written, read; const char *name; } regs[] = {
   { 14, UINT64_C(0x0123456789ABCDEF), UINT64_C(0x0123456789ABCDEF), "EPC" },
   { 30, UINT64_C(0x7654321089ABCDEF), UINT64_C(0x7654321089ABCDEF), "ErrorEPC" },
   /* Context: BadVPN2 keeps its power-on 0x7FFFF, and PTEBase 63:23 is what
    * XContext, which shares it, writes next. */
   { 4, UINT64_C(0x55555555AA812340), UINT64_C(0xAAAAAAAA127FFFF0), "Context" },
   /* XContext: PTEBase 63:33 is written, BadVPN2 and the region stay 0. */
   { 20, UINT64_C(0xAAAAAAAA12345670), UINT64_C(0xAAAAAAAA00000000), "XContext" },
   { 10, UINT64_C(0x400000123456A0FF), UINT64_C(0x400000123456A0FF), "EntryHi" },     /* region 1, VPN2 39:32 0x12 */
};
#define REGS (sizeof(regs) / sizeof(regs[0]))
#define LATCH UINT64_C(0x1122334455667788)
#define TLB_ENTRYHI UINT64_C(0x0000000080002000)
static const unsigned out_regs[REGS + 2] = { S0, S1, S2, S3, S4, S5, S6 };

static void resume_hook(void)
{
   size_t size;
   if (mode == NONE)
      return;
   size = savestates_get_m64p_size();
   if (size > sizeof(state) || !savestates_save_m64p(state, sizeof(state))) {
      hook_failures++;
      return;
   }
   if (mode == LOAD) {
      /* Without PRCP the latch is a fresh process's, not the running one. */
      size_t at = size - 4;
      while (at > 0 && memcmp(state + at, "PRCP", 4) != 0)
         at--;
      state[at] = 'X';
      cp0_latch = 5;
      if (at == 0 || !savestates_load_m64p(state, size) || cp0_latch != 0)
         hook_failures++;
      state[at] = 'P';

      memset(g_cp0_regs_hi, 0, sizeof(g_cp0_regs_hi));
      cp0_latch = 0;
      if (get_r4300_emumode() != 0) {
         free_blocks();
         init_blocks();
         savestates_load_set_pc(UINT32_C(0xa4000040));
      }
      if (!savestates_load_m64p(state, size))
         hook_failures++;
   }
}

static void build(struct mips_program *p)
{
   size_t i;
   p->count = 0;
   emit_li(p, T0, 0x34000000u);
   emit(p, mips_mtc0(T0, 12));
   emit_li64(p, T0, TLB_ENTRYHI);               /* TLB entry 1, invalid pages */
   emit(p, mips_dmtc0(T0, 10));
   emit(p, mips_mtc0(R0, 2));
   emit(p, mips_mtc0(R0, 3));
   emit(p, mips_mtc0(R0, 5));
   emit_li(p, T0, 1);
   emit(p, mips_mtc0(T0, 0));
   emit(p, mips_tlbwi());
   for (i = 0; i < REGS; i++) {
      emit_li64(p, T0, regs[i].written);
      emit(p, mips_dmtc0(T0, regs[i].reg));
   }
   emit_li64(p, T0, LATCH);
   emit(p, mips_dmtc0(T0, 7));                  /* the latch, last MTC0 before the save */
   emit_li(p, K0, CPU_HARNESS_HOOK);
   emit(p, mips_sw(R0, 0, K0));                 /* save or load point */
   for (i = 0; i < REGS; i++)
      emit(p, mips_dmfc0(out_regs[i], regs[i].reg));
   emit(p, mips_dmfc0(out_regs[REGS], 7));      /* before any MTC0 changes it */
   emit_li(p, T0, 1);
   emit(p, mips_mtc0(T0, 0));
   emit(p, mips_tlbr());
   emit(p, mips_dmfc0(out_regs[REGS + 1], 10));
   emit_stop(p);
}

int main(void)
{
   struct mips_program p;
   enum cpu_engine e;
   int failures = 0;
   size_t i;

   setvbuf(stdout, NULL, _IONBF, 0);
   build(&p);
   cpu_harness_set_hook(resume_hook);
   for (e = ENGINE_PURE; e <= ENGINE_CACHED; ++e)
      for (mode = NONE; mode <= LOAD; ++mode) {
         const int stopped = cpu_harness_run(e, p.words, p.count, CODE);
         int ok = stopped;
         uint64_t got[REGS + 2], want[REGS + 2];
         for (i = 0; i < REGS; i++)
            want[i] = regs[i].read;
         want[REGS] = LATCH;
         want[REGS + 1] = TLB_ENTRYHI;         /* ASID 0, as EntryHi had at TLBWI */
         for (i = 0; i < REGS + 2; i++) {
            got[i] = stopped ? cpu_harness_gpr(out_regs[i]) : 0;
            if (got[i] != want[i]) {
               printf("FAIL %-18s %-10s %s: 0x%016llx, want 0x%016llx\n", cpu_engine_names[e],
                      resume_names[mode], i < REGS ? regs[i].name : i == REGS ? "latch" : "TLBR EntryHi",
                      (unsigned long long)got[i], (unsigned long long)want[i]);
               failures++;
               ok = 0;
            }
         }
         if (ok)
            printf("ok   %-18s %-10s\n", cpu_engine_names[e], resume_names[mode]);
      }
   cpu_harness_set_hook(NULL);
   if (hook_failures)
      printf("FAIL %d savestate calls failed\n", hook_failures);
   return failures || hook_failures ? 1 : 0;
}

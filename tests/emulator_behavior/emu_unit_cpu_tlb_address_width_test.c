/* Only the address-width bit for the current mode controls the extended
 * mapping. Exception entry switches to KX and ERET restores the prior mode.
 * The odd page of the extended mapping has no 32-bit alias. Its even page
 * shares low address bits with a conventional entry, so switching width must
 * revalidate instruction bytes and a load must reconstruct the same LUTs. */
#include <stdio.h>
#include <string.h>

#include "support/cpu_harness.h"

#include "main/savestates.h"
#include "r4300/cached_interp.h"
#include "r4300/tlb.h"

#define VA UINT32_C(0xc0ea0000)
#define ORDINARY_VA UINT32_C(0xc0ec0000)
#define STATUS UINT32_C(0x34000000)
#define CODE UINT32_C(0x1000)

static unsigned char state[24u << 20];
static uint32_t saved_read[0x100000], saved_write[0x100000];
static unsigned stage;
static enum cpu_engine engine;
static int failures;

/* Off, KX, off with SX/UX set, SX, UX, EXL selecting KX=0, ERET selecting UX,
 * then kernel mode with KX=0 again. */
static const int visible[] = { 0, 1, 0, 1, 1, 0, 1, 0 };

static void check(const char *what, uint32_t got, uint32_t want)
{
   if (got != want) {
      printf("FAIL %s stage %u %s: %08x, want %08x\n",
             cpu_engine_names[engine], stage, what, got, want);
      failures++;
   }
}

static void examine_mappings(void)
{
   uint32_t even, odd;
   size_t size;

   if (stage >= sizeof(visible) / sizeof(visible[0])) {
      check("unexpected hook", stage, 0);
      return;
   }

   even = visible[stage] ? 0x80006fff : 0x80005fff;
   odd = visible[stage] ? 0x80007fff : 0;
   check("even read LUT", tlb_LUT_r[VA >> 12], even);
   check("even write LUT", tlb_LUT_w[VA >> 12], even);
   check("odd read LUT", tlb_LUT_r[(VA >> 12) + 1], odd);
   check("odd write LUT", tlb_LUT_w[(VA >> 12) + 1], odd);
   check("ordinary read LUT", tlb_LUT_r[ORDINARY_VA >> 12], 0x80008fff);
   check("ordinary write LUT", tlb_LUT_w[ORDINARY_VA >> 12], 0x80008fff);
   check("extended entry visibility", tlb_entry_visible(&tlb_e[2], 0), visible[stage]);

   if (stage == 1 || stage == 2) {
      memcpy(saved_read, tlb_LUT_r, sizeof(saved_read));
      memcpy(saved_write, tlb_LUT_w, sizeof(saved_write));
      size = savestates_get_m64p_size();
      if (size > sizeof(state) || !savestates_save_m64p(state, sizeof(state))) {
         check("save", 0, 1);
      } else {
         poweron_tlb();
         g_cp0_regs[CP0_STATUS_REG] ^= CP0_STATUS_KX;
         if (!savestates_load_m64p(state, size)) {
            check("load", 0, 1);
         } else {
            check("read LUT round trip", memcmp(saved_read, tlb_LUT_r, sizeof(saved_read)) == 0, 1);
            check("write LUT round trip", memcmp(saved_write, tlb_LUT_w, sizeof(saved_write)) == 0, 1);
         }
      }
   }
   stage++;
}

static void write_entry(struct mips_program *p, unsigned index, unsigned hi_reg, unsigned even, unsigned odd)
{
   emit_li(p, T0, (even << 6) | 7);
   emit(p, mips_mtc0(T0, CP0_ENTRYLO0_REG));
   emit_li(p, T0, odd ? (odd << 6) | 7 : 1);
   emit(p, mips_mtc0(T0, CP0_ENTRYLO1_REG));
   emit_li(p, T0, index);
   emit(p, mips_mtc0(T0, CP0_INDEX_REG));
   emit(p, mips_mtc0(hi_reg, CP0_ENTRYHI_REG));
   emit(p, mips_tlbwi());
}

static void set_status(struct mips_program *p, uint32_t status)
{
   emit_li(p, T0, STATUS | status);
   emit(p, mips_mtc0(T0, CP0_STATUS_REG));
}

static void call_alias(struct mips_program *p, unsigned base, unsigned result)
{
   emit(p, mips_jalr(RA, base));
   emit(p, mips_nop());
   emit(p, mips_or(result, V0, R0));
}

static void run(void)
{
   struct mips_program p = {0}, handler = {0};
   const uint32_t code32[] = { mips_jr(RA), mips_ori(V0, R0, 0x32) };
   const uint32_t code64[] = { mips_jr(RA), mips_ori(V0, R0, 0x64) };
   const uint32_t data = 0xaabb;
   const uint32_t ordinary = 0xccdd;

   stage = 0;
   cpu_harness_load(0x5000, code32, 2);
   cpu_harness_load(0x6000, code64, 2);
   cpu_harness_load(0x7000, &data, 1);
   cpu_harness_load(0x8000, &ordinary, 1);

   emit(&handler, mips_sw(R0, 0, S7));
   emit(&handler, mips_mfc0(K0, CP0_EPC_REG));
   emit(&handler, mips_addiu(K0, K0, 4));
   emit(&handler, mips_mtc0(K0, CP0_EPC_REG));
   emit(&handler, mips_eret());
   cpu_harness_load(0x180, handler.words, handler.count);

   cpu_harness_set_gpr(T4, UINT64_C(0xffffffffc0ea0000));
   cpu_harness_set_gpr(T5, UINT64_C(0xc00000abc0ea0000));
   cpu_harness_set_gpr(T6, UINT64_C(0xffffffffc0ec0000));
   emit_li(&p, S7, CPU_HARNESS_HOOK);
   write_entry(&p, 1, T4, 5, 0);
   write_entry(&p, 2, T5, 6, 7);
   write_entry(&p, 3, T6, 8, 0);
   emit(&p, mips_sw(R0, 0, S7));
   call_alias(&p, T4, S0);
   emit(&p, mips_lw(S1, 0, T6));

   set_status(&p, CP0_STATUS_KX);
   emit(&p, mips_sw(R0, 0, S7));
   call_alias(&p, T5, S2);
   emit(&p, mips_lw(S3, 0x1000, T5));
   emit(&p, mips_lw(S4, 0, T6));

   set_status(&p, CP0_STATUS_SX | CP0_STATUS_UX);
   emit(&p, mips_sw(R0, 0, S7));
   call_alias(&p, T4, S5);

   set_status(&p, CP0_STATUS_MODE_S | CP0_STATUS_SX);
   emit(&p, mips_sw(R0, 0, S7));
   set_status(&p, CP0_STATUS_MODE_U | CP0_STATUS_UX);
   emit(&p, mips_sw(R0, 0, S7));
   emit(&p, 0x0000000c); /* syscall */
   emit(&p, mips_sw(R0, 0, S7));

   set_status(&p, 0);
   emit(&p, mips_sw(R0, 0, S7));
   emit_stop(&p);
   check("program stopped", cpu_harness_run(engine, p.words, p.count, CODE), 1);
   check("all hooks reached", stage, sizeof(visible) / sizeof(visible[0]));
   check("32-bit alias before switch", cpu_harness_gpr(S0), 0x32);
   check("ordinary load with KX clear", cpu_harness_gpr(S1), ordinary);
   check("64-bit alias after setting KX", cpu_harness_gpr(S2), 0x64);
   check("extended odd page accessed", cpu_harness_gpr(S3), data);
   check("ordinary load with KX set", cpu_harness_gpr(S4), ordinary);
   check("32-bit alias after clearing KX", cpu_harness_gpr(S5), 0x32);
}

int main(void)
{
   cpu_harness_set_hook(examine_mappings);
   for (engine = ENGINE_PURE; engine <= ENGINE_DYNAREC; ++engine)
      run();
   cpu_harness_set_hook(NULL);
   return failures != 0;
}

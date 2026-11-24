/* RDRAM written by a CPU-started SP DMA (DMEM to RDRAM) or an SI DMA (PIF RAM
 * to RDRAM) drops the code decoded from it, as PI DMA does: a routine that ran
 * once, is overwritten by the DMA and is called again runs the new words.
 * SP: DMEM holds ori t1, 0x2222; jr ra; the routine held ori t1, 0x1111.
 * SI: PIF RAM is all zero (64 bytes of NOPs reach RDRAM; zero bytes are
 * skipped channels for the PIF), so the second call leaves t1 alone. */
#include <stdio.h>

#include "support/cpu_harness.h"
#include "main/device.h"
#include "main/main.h"
#include "plugin/plugin.h"

#define CODE 0x00001000u
#define ROUTINE 0x00004000u
#define NEW_INSN 0x34092222u
#define OLD_INSN 0x34091111u

static int failures;

static void load_routine(void)
{
   static uint32_t words[20];
   size_t i;
   words[0] = OLD_INSN;
   words[1] = mips_jr(RA);
   words[2] = mips_nop();
   for (i = 3; i < 16; ++i)
      words[i] = mips_nop();
   words[16] = mips_jr(RA);        /* reached after 64 bytes of NOPs */
   words[17] = mips_nop();
   cpu_harness_load(ROUTINE, words, 18);
}

static void check(enum cpu_engine e, const char *name, const struct mips_program *p, uint64_t want)
{
   int ok;
   load_routine();
   ok = cpu_harness_run(e, p->words, p->count, CODE) && cpu_harness_gpr(T1) == want;
   printf("%s %-18s %s: t1=0x%llx want 0x%llx\n", ok ? "ok  " : "FAIL", cpu_engine_names[e], name,
          (unsigned long long)cpu_harness_gpr(T1), (unsigned long long)want);
   failures += !ok;
}

static void check_sp_bank(enum cpu_engine engine)
{
   struct mips_program p = {0};
   uint32_t replacement[] = {mips_jr(RA), NEW_INSN};
   cpu_harness_load(ROUTINE, replacement, 2);
   emit_li(&p, S0, 0xa4000300);
   emit_li(&p, T0, mips_jr(RA));
   emit(&p, mips_sw(T0, 0, S0));
   emit_li(&p, T0, OLD_INSN);
   emit(&p, mips_sw(T0, 4, S0));
   emit(&p, mips_jalr(RA, S0));
   emit(&p, mips_nop());
   emit_li(&p, T0, 0xa4040000);
   emit_li(&p, T2, 0x300);
   emit(&p, mips_sw(T2, 0, T0));
   emit_li(&p, T2, ROUTINE);
   emit(&p, mips_sw(T2, 4, T0));
   emit(&p, mips_addiu(T2, R0, 7));
   emit(&p, mips_sw(T2, 8, T0)); /* SP_RD_LEN: replace JR and its slot */
   emit(&p, mips_jalr(RA, S0));
   emit(&p, mips_nop());
   emit_stop(&p);
   int ok = cpu_harness_run(engine, p.words, p.count, CODE) && cpu_harness_gpr(T1) == 0x2222;
   printf("%s %s SP DMA into DMEM: t1=%llx\n", ok ? "ok  " : "FAIL",
         cpu_engine_names[engine], (unsigned long long)cpu_harness_gpr(T1));
   failures += !ok;
}

/* A plugin can write RDRAM through its pointer and return to the same
 * native trace. The changed word follows arithmetic with dirty GPRs. */
static unsigned int patch_address;

static void patch_fallthrough(void)
{
   cpu_harness_write_word(patch_address, mips_addiu(T1, T1, 7));
}

static void check_fallthrough(void)
{
   struct mips_program p = {0};
   emit_li(&p, T0, CPU_HARNESS_HOOK);
   emit(&p, mips_sw(R0, 0, T0));
   emit(&p, mips_addiu(T1, R0, -3));
   emit(&p, mips_addiu(T2, T1, -8));
   patch_address = CODE + 4 * p.count;
   emit(&p, mips_addiu(T1, T1, 1));
   emit_stop(&p);
   cpu_harness_set_hook(patch_fallthrough);
   int ok = cpu_harness_run(ENGINE_DYNAREC, p.words, p.count, CODE)
         && cpu_harness_gpr(T1) == 4 && cpu_harness_gpr(T2) == (uint64_t)-11;
   printf("%s callback patch on lexical fallthrough: t1=%lld t2=%lld\n",
          ok ? "ok  " : "FAIL", (long long)cpu_harness_gpr(T1), (long long)cpu_harness_gpr(T2));
   failures += !ok;
   cpu_harness_set_hook(NULL);
}

static void framebuffer_writeback(unsigned int address)
{
   cpu_harness_write_word(address, NEW_INSN);
}

static void read_dirty_fb(void)
{
   uint32_t value;
   struct fb *fb = &g_dev.dp.fb;
   fb->infos[0].addr = ROUTINE;
   fb->infos[0].width = fb->infos[0].height = 1;
   fb->infos[0].size = 4;
   fb->dirty_page[ROUTINE >> 12] = 1;
   gfx.fBRead = framebuffer_writeback;
   read_rdram_fb(&g_dev.dp, ROUTINE, &value);
   gfx.fBRead = NULL;
}

int main(void)
{
   struct mips_program fb = {0};
   emit_li(&fb,S0,0xa0000000 | ROUTINE);
   emit(&fb,mips_jalr(RA,S0)); emit(&fb,0);
   emit_li(&fb,T0,CPU_HARNESS_HOOK);
   emit(&fb,mips_sw(R0,0,T0));
   emit(&fb,mips_jalr(RA,S0)); emit(&fb,0);
   emit_stop(&fb);
   cpu_harness_set_hook(read_dirty_fb);
   check(ENGINE_CACHED,"framebuffer writeback",&fb,0x2222);
   cpu_harness_set_hook(NULL);
   struct mips_program sp, si;
   enum cpu_engine e;

   sp.count = 0;
   emit(&sp, mips_nop());
   emit_li(&sp, S0, 0x80000000u | ROUTINE);
   emit(&sp, mips_jalr(RA, S0));                  /* compile and run the old routine */
   emit(&sp, mips_nop());
   emit_li(&sp, T0, 0xA4000000u);                 /* SP DMEM */
   emit_li(&sp, T2, NEW_INSN);
   emit(&sp, mips_sw(T2, 0, T0));
   emit_li(&sp, T2, mips_jr(RA));
   emit(&sp, mips_sw(T2, 4, T0));
   emit_li(&sp, T0, 0xA4040000u);                 /* SP registers */
   emit(&sp, mips_sw(R0, 0, T0));                 /* SP_MEM_ADDR = 0 */
   emit_li(&sp, T2, ROUTINE);
   emit(&sp, mips_sw(T2, 4, T0));                 /* SP_DRAM_ADDR */
   emit_li(&sp, T2, 7);
   emit(&sp, mips_sw(T2, 0xC, T0));               /* SP_WR_LEN: 8 bytes DMEM -> RDRAM */
   emit(&sp, mips_jalr(RA, S0));
   emit(&sp, mips_nop());
   emit_stop(&sp);

   si.count = 0;
   emit(&si, mips_nop());
   emit_li(&si, S0, 0x80000000u | ROUTINE);
   emit(&si, mips_jalr(RA, S0));
   emit(&si, mips_nop());
   emit(&si, mips_ori(T1, R0, 0x5555));
   emit_li(&si, T0, 0xA4800000u);                 /* SI registers */
   emit_li(&si, T2, ROUTINE);
   emit(&si, mips_sw(T2, 0, T0));                 /* SI_DRAM_ADDR */
   emit_li(&si, T2, 0x1FC007C0u);
   emit(&si, mips_sw(T2, 4, T0));                 /* SI_PIF_ADDR_RD64B: PIF RAM -> RDRAM */
   emit(&si, mips_jalr(RA, S0));
   emit(&si, mips_nop());
   emit_stop(&si);

   setvbuf(stdout, NULL, _IONBF, 0);
   for (e = ENGINE_PURE; e <= ENGINE_DYNAREC; ++e) {
      check_sp_bank(e);
      check(e, "SP DMA over a routine that ran", &sp, 0x2222);
      check(e, "SI DMA over a routine that ran", &si, 0x5555);
   }
   check_fallthrough();
   return failures ? 1 : 0;
}

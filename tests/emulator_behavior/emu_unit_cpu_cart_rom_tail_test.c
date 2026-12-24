/* CPU reads of the cartridge ROM's last 64 KiB region when the ROM fills it
 * only partly. The CPU maps the whole PI bus range 0x0500_0000-0x1FBF_FFFF
 * (n64brew "Parallel Interface", Direct I/O), so every ROM word reads back,
 * whatever the ROM's size. libdragon appends its filesystem at the end of the
 * ROM and reads its unaligned edges and dfs_rom_addr words this way, through
 * io_read's 64-bit uncached (xkphys) address; the harness ROM is 8 KiB, all
 * of it in one partly filled region. Words past the end of the ROM read 0.
 *
 * The PI transfers the 32 bits from the address's halfword on, and the CPU
 * takes an LB's or LH's lane by the address's low two bits, so those in the
 * second halfword of a word get bytes of the halfword after it
 * (n64-systemtest "cart: Read8", "Read16"). */
#include <stdio.h>

#include "support/cpu_harness.h"

#include "r4300/cp0.h"

#define STATUS UINT32_C(0x34000000)

static int failures;

static void check(enum cpu_engine engine, const char *what, uint64_t got, uint64_t want)
{
   if (got != want) {
      printf("FAIL %s %s: %016llx, want %016llx\n", cpu_engine_names[engine], what,
             (unsigned long long)got, (unsigned long long)want);
      failures++;
   }
}

static void run(enum cpu_engine engine)
{
   struct mips_program p = {0};
   const uint32_t tail[] = { 0x00010203, 0x84858687 };

   cpu_harness_load_rom(0x1ff8, tail, 2);
   cpu_harness_set_gpr(T2, UINT64_C(0x9000000010001ff8));

   emit_li(&p, T0, 0xb0001ff8);
   emit(&p, mips_lw(S0, 4, T0));
   emit(&p, mips_ld(S1, 0, T0));
   emit(&p, mips_lw(S2, 8, T0));
   emit_li(&p, T1, 0x90001ff8);
   emit(&p, mips_lw(S3, 0, T1));
   emit_li(&p, T3, STATUS | CP0_STATUS_KX);
   emit(&p, mips_mtc0(T3, CP0_STATUS_REG));
   emit(&p, mips_nop());
   emit(&p, mips_lw(S4, 0, T2));
   emit(&p, mips_lw(S5, 4, T2));
   emit(&p, mips_i(0x25, T0, S6, 0));     /* lhu */
   emit(&p, mips_i(0x25, T0, S7, 2));
   emit(&p, mips_i(0x24, T0, V0, 1));     /* lbu */
   emit(&p, mips_i(0x24, T0, V1, 3));
   emit(&p, mips_i(0x25, T0, A0, 6));
   emit_stop(&p);

   check(engine, "program stopped", cpu_harness_run(engine, p.words, p.count, 0x1000), 1);
   check(engine, "kseg1 LW of the last ROM word", cpu_harness_gpr(S0), UINT64_C(0xffffffff84858687));
   check(engine, "kseg1 LD of the last ROM doubleword", cpu_harness_gpr(S1), UINT64_C(0x0001020384858687));
   check(engine, "kseg1 LW past the end of the ROM", cpu_harness_gpr(S2), 0);
   check(engine, "kseg0 LW", cpu_harness_gpr(S3), 0x00010203);
   check(engine, "xkphys uncached LW (libdragon io_read)", cpu_harness_gpr(S4), 0x00010203);
   check(engine, "xkphys uncached LW of the last word", cpu_harness_gpr(S5), UINT64_C(0xffffffff84858687));
   check(engine, "LHU of a first halfword", cpu_harness_gpr(S6), 0x0001);
   check(engine, "LHU of a second halfword", cpu_harness_gpr(S7), 0x8485);
   check(engine, "LBU in a first halfword", cpu_harness_gpr(V0), 0x01);
   check(engine, "LBU in a second halfword", cpu_harness_gpr(V1), 0x85);
   check(engine, "LHU of the ROM's last halfword", cpu_harness_gpr(A0), 0);
}

int main(void)
{
   enum cpu_engine engine;
   for (engine = ENGINE_PURE; engine <= ENGINE_CACHED; ++engine)
      run(engine);
   if (!failures)
      printf("ok cart ROM tail reads on all engines\n");
   return failures != 0;
}

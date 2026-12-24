/* FPU loads and stores outside RDRAM, on every engine. The block JIT
 * reaches these addresses (cartridge ROM, SP DMEM, TLB-mapped pages) only
 * through the interpreter's instruction, which calls the memory map's handlers. Each must
 * behave as the interpreters do:
 *  - LWC1 writes its 32-bit register and nothing else. In FR=0 the next
 *    single is the other half of the same 64-bit register; in FR=1 the upper
 *    half belongs to the double view of the same register.
 *  - LDC1 loads the same 64 bits LD does; SWC1 and SDC1 store what SW and SD
 *    of the same bits would.
 *  - An access that raises an exception changes no register. */
#include <stdio.h>

#include "support/cpu_harness.h"

#define CODE 0x00001000u
#define DATA 0x00110000u     /* results, in RDRAM */
#define ROM  0xB0000000u     /* cartridge header: nonzero */
#define DMEM 0xA4000100u
#define SENTINEL 0x3fe6db6du
#define HI 0x8badf00du
#define LO 0x12345678u

static int failures;

static uint32_t mips_lwc1(unsigned ft, int16_t off, unsigned base) { return mips_i(0x31, base, ft, (uint16_t)off); }
static uint32_t mips_ldc1(unsigned ft, int16_t off, unsigned base) { return mips_i(0x35, base, ft, (uint16_t)off); }
static uint32_t mips_swc1(unsigned ft, int16_t off, unsigned base) { return mips_i(0x39, base, ft, (uint16_t)off); }
static uint32_t mips_sdc1(unsigned ft, int16_t off, unsigned base) { return mips_i(0x3D, base, ft, (uint16_t)off); }
static uint32_t mips_mtc1(unsigned rt, unsigned fs) { return (0x11u << 26) | (4u << 21) | (rt << 16) | (fs << 11); }
static uint32_t mips_mfc1(unsigned rt, unsigned fs) { return (0x11u << 26) | (rt << 16) | (fs << 11); }
static uint32_t mips_dmtc1(unsigned rt, unsigned fs) { return (0x11u << 26) | (5u << 21) | (rt << 16) | (fs << 11); }
static uint32_t mips_dmfc1(unsigned rt, unsigned fs) { return (0x11u << 26) | (1u << 21) | (rt << 16) | (fs << 11); }
static uint32_t mips_dsll32(unsigned rd, unsigned rt, unsigned sa) { return mips_r(0, rt, rd, sa, 0x3C); }
static uint32_t mips_dsrl32(unsigned rd, unsigned rt, unsigned sa) { return mips_r(0, rt, rd, sa, 0x3E); }
static uint32_t mips_subu(unsigned rd, unsigned rs, unsigned rt) { return mips_r(rs, rt, rd, 0, 0x23); }
static uint32_t mips_dsubu(unsigned rd, unsigned rs, unsigned rt) { return mips_r(rs, rt, rd, 0, 0x2F); }
static uint32_t mips_sltiu(unsigned rt, unsigned rs, int16_t imm) { return mips_i(0x0B, rs, rt, (uint16_t)imm); }

/* Kernel mode, interrupts off, CU1 on, FR as given. */
static void emit_fpu_mode(struct mips_program *p, int fr)
{
   emit_li(p, T0, 0x30000000u | (fr ? 0x04000000u : 0));
   emit(p, mips_mtc0(T0, 12));
   emit(p, mips_nop());
   emit(p, mips_nop());
}

/* Runs `p` and compares `n` result words at DATA. */
static void check(enum cpu_engine e, const char *name, const struct mips_program *p,
      const uint32_t *want, unsigned n)
{
   unsigned i;
   int ok = cpu_harness_run(e, p->words, p->count, CODE);
   for (i = 0; i < n; ++i)
      ok = ok && cpu_harness_read_word(DATA + 4 * i) == want[i];
   printf("%s %-18s %s:", ok ? "ok  " : "FAIL", cpu_engine_names[e], name);
   for (i = 0; i < n; ++i)
      printf(" %08x", cpu_harness_read_word(DATA + 4 * i));
   printf("\n");
   failures += !ok;
}

int main(void)
{
   enum cpu_engine e;
   struct mips_program p;
   int fr;
   unsigned f;
   /* Returns past the faulting instruction and counts in T9. */
   static const uint32_t handler[] = {
      0x401a7000u, /* mfc0 k0, EPC */
      0x275a0004u, /* addiu k0, k0, 4 */
      0x409a7000u, /* mtc0 k0, EPC */
      0x27390001u, /* addiu t9, t9, 1 */
      0x00000000u,
      0x42000018u, /* eret */
   };

   setvbuf(stdout, NULL, _IONBF, 0);
   for (e = ENGINE_PURE; e <= ENGINE_CACHED; ++e)
   {
      for (fr = 0; fr < 2; ++fr)
      {
         /* LWC1 from ROM equals LW from ROM; the other half of the 64-bit
          * register keeps its value: f1 in FR=0, f0's upper word in FR=1
          * (read through DMFC1 in both modes). */
         const uint32_t want[3] = { 1, SENTINEL, SENTINEL };
         p.count = 0;
         emit(&p, mips_nop());
         emit_fpu_mode(&p, fr);
         emit_li(&p, S1, 0x80000000u | DATA);
         emit_li(&p, S2, ROM);
         emit_li(&p, T2, SENTINEL);
         emit(&p, mips_dsll32(T2, T2, 0));
         emit(&p, mips_dmtc1(T2, 0));             /* f0 = SENTINEL:0 */
         emit_li(&p, T2, SENTINEL);
         emit(&p, mips_mtc1(T2, 1));              /* FR=0: f0's upper half */
         emit(&p, mips_lw(T5, 0, S2));
         emit(&p, mips_lwc1(0, 0, S2));
         emit(&p, mips_mfc1(T4, 0));
         emit(&p, mips_subu(T4, T4, T5));
         emit(&p, mips_sltiu(T4, T4, 1));         /* 1 when LWC1 == LW */
         emit(&p, mips_sw(T4, 0, S1));
         emit(&p, mips_mfc1(T4, 1));
         emit(&p, mips_sw(T4, 4, S1));
         emit(&p, mips_dmfc1(T4, 0));
         emit(&p, mips_dsrl32(T4, T4, 0));
         emit(&p, mips_sw(T4, 8, S1));
         emit_stop(&p);
         check(e, fr ? "LWC1 from ROM, FR=1" : "LWC1 from ROM, FR=0", &p, want, 3);

         /* LDC1 from ROM equals LD from ROM, both halves. */
         {
            const uint32_t want2[2] = { 1, 1 };
            p.count = 0;
            emit(&p, mips_nop());
            emit_fpu_mode(&p, fr);
            emit_li(&p, S1, 0x80000000u | DATA);
            emit_li(&p, S2, ROM);
            emit(&p, mips_ld(T5, 0, S2));
            emit(&p, mips_ldc1(2, 0, S2));
            emit(&p, mips_dmfc1(T4, 2));
            emit(&p, mips_dsubu(T6, T4, T5));
            emit(&p, mips_sltiu(T7, T6, 1));       /* low word equal */
            emit(&p, mips_dsrl32(T6, T6, 0));
            emit(&p, mips_sltiu(T6, T6, 1));       /* whole difference zero */
            emit(&p, mips_sw(T6, 0, S1));
            emit(&p, mips_sw(T7, 4, S1));
            emit_stop(&p);
            check(e, fr ? "LDC1 from ROM, FR=1" : "LDC1 from ROM, FR=0", &p, want2, 2);
         }

         /* SWC1 of an odd single and SDC1 of a pair into DMEM, which takes
          * only the first word of a doubleword store. */
         {
            const uint32_t want3[3] = { SENTINEL, HI, 0 };
            p.count = 0;
            emit(&p, mips_nop());
            emit_fpu_mode(&p, fr);
            emit_li(&p, S1, 0x80000000u | DATA);
            emit_li(&p, S2, DMEM);
            emit_li(&p, T2, SENTINEL);
            emit(&p, mips_mtc1(T2, 1));
            emit_li(&p, T2, HI);
            emit(&p, mips_dsll32(T2, T2, 0));
            emit_li(&p, T3, LO);
            emit(&p, mips_dsll32(T3, T3, 0));
            emit(&p, mips_dsrl32(T3, T3, 0));
            emit(&p, mips_or(T2, T2, T3));
            emit(&p, mips_dmtc1(T2, 2));
            emit(&p, mips_swc1(1, 0, S2));
            emit(&p, mips_sdc1(2, 8, S2));
            emit(&p, mips_lw(T4, 0, S2));
            emit(&p, mips_sw(T4, 0, S1));
            emit(&p, mips_lw(T4, 8, S2));
            emit(&p, mips_sw(T4, 4, S1));
            emit(&p, mips_lw(T4, 12, S2));
            emit(&p, mips_sw(T4, 8, S1));
            emit_stop(&p);
            check(e, fr ? "SWC1 and SDC1 into DMEM, FR=1" : "SWC1 and SDC1 into DMEM, FR=0", &p, want3, 3);
         }
      }

      /* Each of the four on an unmapped kuseg page raises a TLB refill and
       * leaves f0-f3 as they were. */
      {
         const uint32_t want4[5] = { SENTINEL, SENTINEL + 1, SENTINEL + 2, SENTINEL + 3, 4 };
         p.count = 0;
         emit(&p, mips_nop());
         emit_fpu_mode(&p, 0);
         for (f = 0; f < 4; ++f)
         {
            emit_li(&p, T2, SENTINEL + f);
            emit(&p, mips_mtc1(T2, f));
         }
         emit(&p, mips_or(T9, R0, R0));
         emit_li(&p, S3, 0x00400000u);
         emit(&p, mips_lwc1(0, 0, S3));
         emit(&p, mips_ldc1(2, 0, S3));
         emit(&p, mips_swc1(0, 0, S3));
         emit(&p, mips_sdc1(2, 0, S3));
         emit_li(&p, S1, 0x80000000u | DATA);
         for (f = 0; f < 4; ++f)
         {
            emit(&p, mips_mfc1(T4, f));
            emit(&p, mips_sw(T4, (int16_t)(4 * f), S1));
         }
         emit(&p, mips_sw(T9, 16, S1));
         emit_stop(&p);
         cpu_harness_load(0, handler, sizeof(handler) / sizeof(handler[0]));
         cpu_harness_load(0x180, handler, sizeof(handler) / sizeof(handler[0]));
         check(e, "FPU accesses raising TLB refill", &p, want4, 5);
      }
   }
   return failures ? 1 : 0;
}

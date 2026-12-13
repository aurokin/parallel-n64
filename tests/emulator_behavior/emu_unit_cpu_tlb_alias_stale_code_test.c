/* Code decoded through one TLB mapping is decoded again after a store changes
 * it through another alias of the same frame, even when that frame's kseg0
 * page has been decoded again in between. The cached interpreter kept a
 * TLB-mapped page valid until a jump into it found the frame's kseg0 page
 * invalid (update_invalid_addr). Decoding the frame again through a second
 * mapping or through kseg0 made that page valid, and the first mapping then
 * ran the old instruction. Unmapping and mapping the first page again did not
 * help: the hash kept for revalidation (tlb_pages_unmapping) is of the
 * frame's bytes at the unmapping, not of the bytes it had decoded. (The
 * recompiler's mapped entries compare their decoded words with memory.)
 *
 * The frame holds "addiu v0, zero, 1; jr ra". V1 and V2 both map it. The
 * program calls V1 (v0 = 1), stores "addiu v0, zero, 2" through kseg0, calls
 * the frame through V2 or kseg0 (v0 = 2), then calls V1 again: v0 must be 2. A
 * third case also unmaps and maps V1 again before that last call. */
#include <stdio.h>

#include "support/cpu_harness.h"

#define CODE 0x00001000u
#define FRAME 0x00200000u
#define V1 0x10000000u
#define V2 0x20000000u
#define KSEG0_FRAME (0x80000000u | FRAME)
#define ENTRYLO_FRAME (((FRAME >> 12) << 6) | 0x1F)   /* G V D, cached */

static int failures;

static void emit_map(struct mips_program *p, unsigned index, uint32_t vaddr, uint32_t entrylo0)
{
   emit_li(p, T0, vaddr);
   emit(p, mips_mtc0(T0, 10));                 /* EntryHi */
   emit_li(p, T0, entrylo0);
   emit(p, mips_mtc0(T0, 2));                  /* EntryLo0 */
   emit_li(p, T0, 0x1);                        /* EntryLo1: G, invalid */
   emit(p, mips_mtc0(T0, 3));
   emit(p, mips_mtc0(R0, 5));                  /* PageMask 4 KiB */
   emit_li(p, T0, index);
   emit(p, mips_mtc0(T0, 0));
   emit(p, mips_nop());
   emit(p, mips_tlbwi());
}

static void emit_call(struct mips_program *p, uint32_t target, unsigned result)
{
   emit_li(p, T3, target);
   emit(p, mips_jalr(RA, T3));
   emit(p, mips_nop());
   emit(p, mips_or(result, V0, R0));
}

enum { THROUGH_V2, THROUGH_KSEG0, THROUGH_V2_REMAP };
static const char *const case_names[] = { "redecoded through V2", "redecoded through kseg0",
   "redecoded through V2, V1 remapped" };

int main(void)
{
   const uint32_t routine[] = { mips_addiu(V0, R0, 1), mips_jr(RA), mips_nop() };
   enum cpu_engine e;
   int c;
   setvbuf(stdout, NULL, _IONBF, 0);
   for (e = ENGINE_PURE; e <= ENGINE_DYNAREC; ++e)
      for (c = THROUGH_V2; c <= THROUGH_V2_REMAP; ++c) {
         struct mips_program p;
         p.count = 0;
         emit(&p, mips_nop());
         emit_map(&p, 0, V1, ENTRYLO_FRAME);
         emit_map(&p, 1, V2, ENTRYLO_FRAME);
         emit_call(&p, V1, S0);
         emit_li(&p, T4, mips_addiu(V0, R0, 2));
         emit_li(&p, T5, KSEG0_FRAME);
         emit(&p, mips_sw(T4, 0, T5));
         emit_call(&p, c == THROUGH_KSEG0 ? KSEG0_FRAME : V2, S1);
         if (c == THROUGH_V2_REMAP) {
            emit_map(&p, 0, V1, 0x1);                /* V1 invalid */
            emit_map(&p, 0, V1, ENTRYLO_FRAME);
         }
         emit_call(&p, V1, S2);
         emit_stop(&p);
         cpu_harness_load(FRAME, routine, 3);
         if (!cpu_harness_run(e, p.words, p.count, CODE)) {
            printf("FAIL %-18s %s: did not stop\n", cpu_engine_names[e], case_names[c]);
            failures++;
            continue;
         }
         if (cpu_harness_gpr(S0) != 1 || cpu_harness_gpr(S1) != 2 || cpu_harness_gpr(S2) != 2) {
            printf("FAIL %-18s %s: v0 = %llu, %llu, %llu; want 1, 2, 2\n", cpu_engine_names[e],
                   case_names[c], (unsigned long long)cpu_harness_gpr(S0),
                   (unsigned long long)cpu_harness_gpr(S1), (unsigned long long)cpu_harness_gpr(S2));
            failures++;
         } else
            printf("ok   %-18s %s\n", cpu_engine_names[e], case_names[c]);
      }
   return failures ? 1 : 0;
}

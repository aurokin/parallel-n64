/* Stores into code that a block engine has already decoded or compiled must
 * be seen by the next fetch of the stored word, as the pure interpreter (which
 * refetches every instruction) sees them. n64-systemtest's icache group
 * ("Self-modifying code within basic block", "Modify target of branch", the
 * CACHE fill tests) writes a new instruction a few words ahead of the running
 * one, or into a routine that already ran, through the uncached kseg1 alias
 * or the cached kseg0 one, and expects the new instruction whenever its I-cache
 * line was not loaded yet. The block JIT emits each store kind separately, so every kind is exercised; so are a store
 * in a delay slot (branch taken and not taken) and TLB-mapped code. SD and
 * SDC1 also patch a routine whose entry is the second word they write (the
 * first is not code, so only a check of both words sees it), and code running
 * across a kseg0 page end (falling through, or a branch in the last word
 * whose delay slot is in the next page) is patched in the next page from
 * another page between two calls. An MI repeat store and an SP DMA write more
 * than the stored word: they change the instructions ahead of them too. */
#include <stdio.h>
#include <stdlib.h>

#include "support/cpu_harness.h"

#define CODE 0x00001000u            /* physical load address of each program */
#define NEW_INSN 0x34092222u         /* ori t1, zero, 0x2222 */
#define OLD_INSN 0x34091111u         /* ori t1, zero, 0x1111 */

static int failures;

static void expect_t1(enum cpu_engine e, const char *name, const struct mips_program *p, uint32_t want)
{
   uint64_t got;
   if (!cpu_harness_run(e, p->words, p->count, CODE)) {
      printf("FAIL %-18s %s: did not stop\n", cpu_engine_names[e], name);
      failures++;
      return;
   }
   got = cpu_harness_gpr(T1);
   if (got != want) {
      printf("FAIL %-18s %s: t1=0x%llx want 0x%x\n", cpu_engine_names[e], name, (unsigned long long)got, want);
      failures++;
   } else
      printf("ok   %-18s %s\n", cpu_engine_names[e], name);
}

enum store_kind { ST_SW, ST_SD, ST_SB, ST_SH, ST_SWL, ST_SWC1, ST_SDC1, ST_SD_HI, ST_SDC1_HI };
static const char *const store_names[] = { "SW", "SD", "SB", "SH", "SWL", "SWC1", "SDC1",
   "SD (second word)", "SDC1 (second word)" };

/* Stores the new instruction with `kind` through base v1 into the word at v1.
 * SB/SH write the low byte/halfword (OLD_INSN and NEW_INSN differ there);
 * SD/SDC1 write NEW_INSN followed by a NOP. */
static void emit_store(struct mips_program *p, enum store_kind kind)
{
   switch (kind) {
   case ST_SB:
      emit_li(p, A1, 0x22);
      emit(p, mips_sb(A1, 3, V1));
      break;
   case ST_SH:
      emit_li(p, A1, 0x2222);
      emit(p, mips_sh(A1, 2, V1));
      break;
   case ST_SD:
   case ST_SDC1:
      emit_li(p, A1, NEW_INSN);
      emit(p, mips_r(0, A1, A1, 0, 0x3C));                        /* dsll32 a1, a1, 0 */
      if (kind == ST_SD)
         emit(p, mips_sd(A1, 0, V1));
      else {
         emit(p, (0x11u << 26) | (5u << 21) | (A1 << 16));         /* dmtc1 a1, f0 */
         emit(p, mips_i(0x3D, V1, 0, 0));                          /* sdc1 f0, 0(v1) */
      }
      break;
   case ST_SD_HI:
   case ST_SDC1_HI:
      /* doubleword at v1 - 4: a NOP then NEW_INSN, so the target is its
       * second word */
      emit_li(p, A1, NEW_INSN);
      if (kind == ST_SD_HI)
         emit(p, mips_sd(A1, -4, V1));
      else {
         emit(p, (0x11u << 26) | (5u << 21) | (A1 << 16));         /* dmtc1 a1, f0 */
         emit(p, mips_i(0x3D, V1, 0, (uint16_t)-4));               /* sdc1 f0, -4(v1) */
      }
      break;
   case ST_SWC1:
      emit_li(p, A1, NEW_INSN);
      emit(p, (0x11u << 26) | (4u << 21) | (A1 << 16));            /* mtc1 a1, f0 */
      emit(p, mips_i(0x39, V1, 0, 0));                             /* swc1 f0, 0(v1) */
      break;
   default:
      emit_li(p, A1, NEW_INSN);
      emit(p, kind == ST_SWL ? mips_swl(A1, 0, V1) : mips_sw(A1, 0, V1));
      break;
   }
}

/* A straight-line block patches the word `gap` instructions after the store
 * (rounded up to a doubleword boundary for SD/SDC1), through `segment`
 * (0x80000000 kseg0, 0xA0000000 kseg1). */
static void straight_line(struct mips_program *p, uint32_t segment, enum store_kind kind, unsigned gap)
{
   size_t li, target;
   uint32_t address;
   p->count = 0;
   emit(p, mips_nop());
   li = p->count;
   emit_li(p, V1, 0);                                       /* patched below */
   emit_store(p, kind);
   target = p->count + gap;
   if ((kind == ST_SD || kind == ST_SDC1) && (target & 1))
      target++;
   if ((kind == ST_SD_HI || kind == ST_SDC1_HI) && !(target & 1))
      target++;
   while (p->count < target)
      emit(p, mips_nop());
   emit(p, OLD_INSN);
   emit(p, mips_nop());
   emit_stop(p);
   address = segment | (CODE + 4 * (uint32_t)target);
   p->words[li] = mips_lui(V1, (uint16_t)(address >> 16));
   p->words[li + 1] = mips_ori(V1, V1, (uint16_t)address);
}

/* The word after the next ones is written by a store in the MI's repeat mode
 * that starts four words before it, or by an SP DMA. */
static void write_ahead(struct mips_program *p, int dma)
{
   const size_t target = 24;
   const uint32_t address = CODE + 4 * (uint32_t)target;
   p->count = 0;
   emit_li(p, A1, NEW_INSN);
   if (dma) {
      emit(p, mips_lui(V0, 0xA400));
      emit(p, mips_sw(A1, 0, V0));
      emit(p, mips_sw(A1, 4, V0));
      emit(p, mips_lui(V0, 0xA404));
      emit(p, mips_sw(R0, 0, V0));                          /* SP_MEM_ADDR */
      emit_li(p, V1, address);
      emit(p, mips_sw(V1, 4, V0));                          /* SP_DRAM_ADDR */
      emit(p, mips_addiu(V1, R0, 7));
      emit(p, mips_sw(V1, 12, V0));                         /* SP_WR_LEN */
   } else {
      emit_li(p, V1, 0xA0000000u | (address - 16));
      emit(p, mips_lui(V0, 0xA430));
      emit(p, mips_ori(A0, R0, 0x100 | 23));                /* MI_MODE: repeat 24 bytes */
      emit(p, mips_sw(A0, 0, V0));
      emit(p, mips_sw(A1, 0, V1));
   }
   while (p->count < target)
      emit(p, mips_nop());
   emit(p, OLD_INSN);
   emit(p, mips_nop());
   emit_stop(p);
}

/* The store sits in the delay slot of an in-page branch; taken, the branch
 * lands on the patched word; not taken, execution falls through to it. */
static void store_in_delay_slot(struct mips_program *p, uint32_t segment, int taken)
{
   const size_t target = 16;
   size_t branch;
   p->count = 0;
   emit(p, mips_nop());
   emit_li(p, V1, segment | (CODE + 4 * target));
   emit_li(p, A1, NEW_INSN);
   branch = emit(p, mips_nop());
   emit(p, mips_sw(A1, 0, V1));
   if (taken)
      p->words[branch] = mips_beq(R0, R0, (int16_t)(target - branch - 1));
   else
      p->words[branch] = mips_bne(R0, R0, 2);
   while (p->count < target)
      emit(p, mips_nop());
   emit(p, OLD_INSN);
   emit_stop(p);
}

/* A routine one page up runs once (old instruction), is patched through
 * `segment`, then runs again. With `cache_op` the patch is followed by a
 * CACHE instruction on the routine's kseg0 address, as osInvalICache does.
 * `kind` ST_SD_HI/ST_SDC1_HI patch with a doubleword store whose second word
 * is the routine's entry (the routine starts at an odd word; the word before
 * it is never decoded). */
static void patch_called_routine_with(struct mips_program *p, uint32_t segment, int cache_op,
                                      enum store_kind kind)
{
   const uint32_t routine = CODE + 0x1000 + 4;
   p->count = 0;
   emit(p, mips_nop());
   emit_li(p, S0, 0x80000000u | routine);
   emit(p, mips_jalr(RA, S0));
   emit(p, mips_nop());
   emit_li(p, V1, segment | routine);
   if (kind == ST_SW) {
      emit_li(p, A1, NEW_INSN);
      emit(p, mips_sw(A1, 0, V1));
   } else
      emit_store(p, kind);
   if (cache_op >= 0)
      emit(p, mips_cache((unsigned)cache_op, 0, S0));
   emit(p, mips_jalr(RA, S0));
   emit(p, mips_nop());
   emit_stop(p);
   while (p->count < 0x401)
      emit(p, mips_nop());
   emit(p, OLD_INSN);
   emit(p, mips_jr(RA));
   emit(p, mips_nop());
}

static void patch_called_routine(struct mips_program *p, uint32_t segment, int cache_op)
{
   patch_called_routine_with(p, segment, cache_op, ST_SW);
}

/* TLB entry 0 maps virtual 0x00400000 (even page) to the program's frame;
 * the program jumps there and patches the mapped code through kseg0. */
static void tlb_mapped_code(struct mips_program *p)
{
   const size_t target = 0x30;
   size_t i;
   p->count = 0;
   emit(p, mips_nop());
   emit_li(p, T0, 0x00400000u);
   emit(p, mips_mtc0(T0, 10));                              /* EntryHi */
   emit_li(p, T0, ((CODE >> 12) << 6) | 0x1E);              /* EntryLo0: D V, cached */
   emit(p, mips_mtc0(T0, 2));
   emit(p, mips_mtc0(R0, 3));                               /* EntryLo1 invalid */
   emit(p, mips_mtc0(R0, 5));                               /* PageMask 4 KiB */
   emit(p, mips_mtc0(R0, 0));                               /* Index 0 */
   emit(p, mips_tlbwi());
   emit_li(p, T0, 0x00400000u + 4 * 0x20);
   emit(p, mips_jr(T0));
   emit(p, mips_nop());
   while (p->count < 0x20)
      emit(p, mips_nop());
   /* runs mapped from here */
   emit_li(p, V1, 0x80000000u | (CODE + 4 * target));
   emit_store(p, ST_SW);
   for (i = p->count; i < target; ++i)
      emit(p, mips_nop());
   emit(p, OLD_INSN);
   emit_stop(p);
}

/* A routine at the last words of the page before ROUTINE_PAGE runs into that
 * page: falling through (branch_in_last_word = 0) or through a taken BGEZ in
 * the last word whose delay slot is ROUTINE_PAGE's first word. The driver
 * calls it, patches that first word through kseg0, and calls it again. */
#define ROUTINE_PAGE 0x00003000u
static void page_crossing(struct mips_program *p, int branch_in_last_word)
{
   const uint32_t routine = 0x80000000u | (ROUTINE_PAGE - 16);
   static uint32_t words[8];
   p->count = 0;
   emit(p, mips_nop());
   emit_li(p, S0, routine);
   emit(p, mips_jalr(RA, S0));
   emit(p, mips_nop());
   emit_li(p, A1, NEW_INSN);
   emit_li(p, V1, 0x80000000u | ROUTINE_PAGE);
   emit(p, mips_sw(A1, 0, V1));
   emit(p, mips_jalr(RA, S0));
   emit(p, mips_nop());
   emit_stop(p);
   words[0] = mips_nop(); words[1] = mips_nop(); words[2] = mips_nop();
   words[3] = branch_in_last_word ? mips_i(0x01, R0, 0x01, 2) : mips_nop(); /* bgez zero, +2 */
   words[4] = OLD_INSN;                                   /* first word of ROUTINE_PAGE */
   words[5] = branch_in_last_word ? mips_ori(T1, R0, 0x9999) : mips_jr(RA);
   words[6] = branch_in_last_word ? mips_jr(RA) : mips_nop();
   words[7] = mips_nop();
   cpu_harness_load(ROUTINE_PAGE - 16, words, 8);
}

int main(void)
{
   struct mips_program p;
   enum cpu_engine e;
   enum store_kind k;
   char name[96];

   setvbuf(stdout, NULL, _IONBF, 0);
   for (e = ENGINE_PURE; e <= ENGINE_CACHED; ++e) {
      for (k = ST_SW; k <= ST_SDC1; ++k) {
         snprintf(name, sizeof(name), "uncached %s 8 words ahead in the running block", store_names[k]);
         straight_line(&p, 0xA0000000u, k, 8);
         expect_t1(e, name, &p, k == ST_SB ? 0x1122 : 0x2222);
         snprintf(name, sizeof(name), "cached %s 8 words ahead in the running block", store_names[k]);
         straight_line(&p, 0x80000000u, k, 8);
         expect_t1(e, name, &p, k == ST_SB ? 0x1122 : 0x2222);
      }
      straight_line(&p, 0xA0000000u, ST_SW, 0);
      expect_t1(e, "uncached store to the next word", &p, 0x2222);
      write_ahead(&p, 0);
      expect_t1(e, "MI repeat store over the words ahead", &p, 0x2222);
      write_ahead(&p, 1);
      expect_t1(e, "SP DMA over the words ahead", &p, 0x2222);
      store_in_delay_slot(&p, 0xA0000000u, 1);
      expect_t1(e, "uncached store in a delay slot, branch taken to it", &p, 0x2222);
      store_in_delay_slot(&p, 0x80000000u, 1);
      expect_t1(e, "cached store in a delay slot, branch taken to it", &p, 0x2222);
      store_in_delay_slot(&p, 0xA0000000u, 0);
      expect_t1(e, "uncached store in a delay slot, branch not taken", &p, 0x2222);
      patch_called_routine(&p, 0x80000000u, -1);
      expect_t1(e, "cached patch of a routine that already ran", &p, 0x2222);
      patch_called_routine(&p, 0xA0000000u, -1);
      expect_t1(e, "uncached patch of a routine that already ran", &p, 0x2222);
      patch_called_routine(&p, 0xA0000000u, 0x10);
      expect_t1(e, "uncached patch + CACHE hit invalidate", &p, 0x2222);
      patch_called_routine(&p, 0xA0000000u, 0x14);
      expect_t1(e, "uncached patch + CACHE fill", &p, 0x2222);
      tlb_mapped_code(&p);
      expect_t1(e, "kseg0 store ahead in TLB-mapped code", &p, 0x2222);
      patch_called_routine_with(&p, 0x80000000u, -1, ST_SD_HI);
      expect_t1(e, "SD patch of a routine entry through its second word", &p, 0x2222);
      patch_called_routine_with(&p, 0xA0000000u, -1, ST_SDC1_HI);
      expect_t1(e, "uncached SDC1 patch of a routine entry through its second word", &p, 0x2222);
      page_crossing(&p, 0);
      expect_t1(e, "patch in the next page of code that falls through a page end", &p, 0x2222);
      page_crossing(&p, 1);
      expect_t1(e, "patch of the next-page delay slot of a last-word branch", &p, 0x2222);
   }
   return failures ? 1 : 0;
}

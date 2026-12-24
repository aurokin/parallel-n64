/* A branch in the last word of a page has its delay slot on the next one. It
 * has to run as the same branch does in the middle of a page: a fault in the
 * slot and an idle loop there take the same Count, and leave the same EPC and
 * Cause. The cached interpreter, which decodes page by page, resumed on the
 * next page after a fault in the slot (WWF No Mercy: a coprocessor 1 store as
 * the slot), and ran out the idle loop the other engines skip (Knockout Kings
 * 2000), which ends a few Count earlier. The loop is also run through the TLB. */
#include <stdio.h>

#include "support/cpu_harness.h"

#define CODE 0x00001000u
#define BASE (0x80000000u | CODE)
#define MAPPED 0x00401000u   /* a TLB view of the same page and the next */
#define MIDDLE 0x300u    /* where the branch is, in words from the start of the page */
#define PAGE_END 0x3FFu
#define COP0_COUNT 9
#define COP0_COMPARE 11
#define COP0_STATUS 12
#define COP0_CAUSE 13
#define COP0_EPC 14

struct outcome { int stopped; uint32_t count, epc, cause; };

static int failures;

/* Maps MAPPED - 0x1000 and the three pages after it to physical 0 and on. */
static void emit_map(struct mips_program *p)
{
   unsigned i;
   emit(p, mips_mtc0(R0, 5));                               /* PageMask */
   for (i = 0; i < 2; ++i)
   {
      emit_li(p, T0, MAPPED - 0x1000u + 0x2000u * i); emit(p, mips_mtc0(T0, 10));
      emit_li(p, T0, ((2 * i) << 6) | 7u);            emit(p, mips_mtc0(T0, 2));
      emit_li(p, T0, ((2 * i + 1) << 6) | 7u);        emit(p, mips_mtc0(T0, 3));
      emit(p, mips_addiu(T0, R0, (int16_t)i));        emit(p, mips_mtc0(T0, 0));
      emit(p, mips_tlbwi());
   }
}

/* `p` at the start of the page, then a jump to the branch at word `at`, through
 * the view at `base`. The handler reads Count, EPC and Cause. */
static struct outcome run(enum cpu_engine e, struct mips_program *p, uint32_t base, unsigned at,
                          uint32_t branch, uint32_t slot)
{
   struct mips_program h;
   struct outcome o;

   h.count = 0;
   emit(&h, mips_mfc0(S1, COP0_COUNT));
   emit(&h, mips_mfc0(S2, COP0_EPC));
   emit(&h, mips_mfc0(S3, COP0_CAUSE));
   emit_stop(&h);
   cpu_harness_load(0x000, h.words, h.count);
   cpu_harness_load(0x180, h.words, h.count);

   emit(p, mips_lui(T2, (uint16_t)(base >> 16)));
   emit(p, mips_ori(T2, T2, (uint16_t)(base + 4 * at)));
   emit(p, mips_jr(T2));
   emit(p, mips_nop());
   while (p->count < at)
      emit(p, mips_nop());
   emit(p, branch);
   emit(p, slot);
   emit_stop(p);
   o.stopped = cpu_harness_run(e, p->words, p->count, CODE);
   o.count = (uint32_t)(cpu_harness_gpr(S1) - cpu_harness_gpr(S0));
   o.epc = (uint32_t)cpu_harness_gpr(S2) - (base + 4 * at);
   o.cause = (uint32_t)cpu_harness_gpr(S3) & 0x800000FCu;
   return o;
}

static void compare(enum cpu_engine e, const char *name, struct outcome middle, struct outcome end, uint32_t cause)
{
   const int ok = middle.stopped && end.stopped && middle.cause == cause && end.cause == cause
      && !middle.epc && !end.epc && middle.count == end.count;
   printf("%s %-18s %s: Count %u and %u, EPC off by %d and %d, Cause %08x and %08x\n", ok ? "ok  " : "FAIL",
          cpu_engine_names[e], name, middle.count, end.count, (int)middle.epc, (int)end.epc, middle.cause, end.cause);
   failures += !ok;
}

static void test_fault_in_slot(enum cpu_engine e)
{
   static const struct { const char *name; uint32_t branch, slot, cause; } cases[] = {
      /* Not taken, as in the game: BNE zero, zero. SDC1 with CU1 clear. */
      { "SDC1 without coprocessor 1", 0x14000004u, 0xF7A00000u, 0x8000002Cu },
      { "SDC1 without coprocessor 1, taken", 0x10000004u, 0xF7A00000u, 0x8000002Cu },
      { "SDC1 without coprocessor 1, taken likely", 0x50000004u, 0xF7A00000u, 0x8000002Cu },
      { "overflow", 0x14000004u, 0x01284820u, 0x80000030u },               /* add t1, t1, t0 */
      { "misaligned load", 0x14000004u, 0x8D0A0000u, 0x80000010u },        /* lw t2, 0(t0) */
      { "syscall", 0x10000004u, 0x0000000Cu, 0x80000020u },
   };
   size_t c;
   unsigned i;

   for (c = 0; c < sizeof(cases) / sizeof(cases[0]); ++c)
   {
      struct outcome o[2];
      for (i = 0; i < 2; ++i)
      {
         struct mips_program p;
         p.count = 0;
         emit_li(&p, T0, 0x7FFFFFFFu);
         emit(&p, mips_or(T1, T0, R0));
         emit(&p, mips_mtc0(R0, COP0_STATUS));
         emit(&p, mips_nop());
         emit(&p, mips_mfc0(S0, COP0_COUNT));
         o[i] = run(e, &p, BASE, i ? PAGE_END : MIDDLE, cases[c].branch, cases[c].slot);
      }
      compare(e, cases[c].name, o[0], o[1], cases[c].cause);
   }
}

static void test_idle_loop(enum cpu_engine e, uint32_t base)
{
   unsigned form, wait, i;

   for (form = 0; form < 2; ++form)
      for (wait = 1000; wait < 1006; ++wait)
      {
         struct outcome o[2];
         char name[64];
         for (i = 0; i < 2; ++i)
         {
            const unsigned at = i ? PAGE_END : MIDDLE;
            struct mips_program p;
            p.count = 0;
            emit_map(&p);
            emit(&p, mips_mfc0(S0, COP0_COUNT));
            emit(&p, mips_addiu(T0, S0, (int16_t)wait));
            emit(&p, mips_mtc0(T0, COP0_COMPARE));
            emit_li(&p, T1, 0x00008001u);          /* the timer's interrupt */
            emit(&p, mips_mtc0(T1, COP0_STATUS));
            o[i] = run(e, &p, base, at, form ? mips_beq(R0, R0, -1) : mips_j(base + 4 * at), mips_nop());
         }
         snprintf(name, sizeof(name), "%s to itself%s for %u Count", form ? "BEQ" : "J", base == BASE ? "" : ", mapped,", wait);
         compare(e, name, o[0], o[1], 0);
      }
}

int main(void)
{
   enum cpu_engine e;

   setvbuf(stdout, NULL, _IONBF, 0);
   for (e = ENGINE_PURE; e <= ENGINE_CACHED; ++e)
   {
      test_fault_in_slot(e);
      test_idle_loop(e, BASE);
      test_idle_loop(e, MAPPED);
   }
   return failures ? 1 : 0;
}

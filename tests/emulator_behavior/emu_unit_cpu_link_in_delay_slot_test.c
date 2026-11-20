/* A linking jump writes its return address before its delay slot runs, so
 * the delay slot reads the new RA (n64-systemtest jumps/j_and_jal.rs "JAL:
 * Read RA within delay slot", jr_and_jalr.rs "JALR: Read RA within delay
 * slot"; ares writes the link when it decodes the jump). Covers in-page and
 * out-of-page targets, which the recompiler compiles differently, and JALR
 * with rd = rs, whose target is the old register value. Each program starts
 * with a NOP because the block engines interpret the first instruction after
 * compiling a block. */
#include <stdio.h>

#include "support/cpu_harness.h"

#define CODE 0x00001000u
#define BASE (0x80000000u | CODE)

static int failures;

static void check(enum cpu_engine e, const char *name, const struct mips_program *p,
                  unsigned reg, uint64_t want)
{
   uint64_t got;
   if (!cpu_harness_run(e, p->words, p->count, CODE)) {
      printf("FAIL %-18s %s: did not stop\n", cpu_engine_names[e], name);
      failures++;
      return;
   }
   got = cpu_harness_gpr(reg);
   if (got != want) {
      printf("FAIL %-18s %s: got 0x%llx want 0x%llx\n", cpu_engine_names[e], name,
             (unsigned long long)got, (unsigned long long)want);
      failures++;
   } else
      printf("ok   %-18s %s\n", cpu_engine_names[e], name);
}

static uint64_t se32(uint32_t v) { return (uint64_t)(int64_t)(int32_t)v; }

int main(void)
{
   struct mips_program p;
   enum cpu_engine e;
   size_t jal, target;

   setvbuf(stdout, NULL, _IONBF, 0);
   for (e = ENGINE_PURE; e <= ENGINE_DYNAREC; ++e) {
      /* JAL to the next-but-one word: the delay slot copies RA into v0. */
      p.count = 0;
      emit(&p, mips_nop());
      jal = emit(&p, mips_nop());
      emit(&p, mips_or(V0, RA, R0));
      target = emit(&p, mips_nop());
      emit_stop(&p);
      p.words[jal] = mips_jal(BASE + 4 * target);
      check(e, "JAL in page: delay slot sees new RA", &p, V0, se32(BASE + 4 * jal + 8));

      /* JAL into the next page. */
      p.count = 0;
      emit(&p, mips_nop());
      jal = emit(&p, mips_jal(BASE + 0x1000));
      emit(&p, mips_or(V0, RA, R0));
      while (p.count < 0x400)
         emit(&p, mips_nop());
      emit_stop(&p);
      check(e, "JAL out of page: delay slot sees new RA", &p, V0, se32(BASE + 4 * jal + 8));

      /* JALR ra, t0 in page. */
      p.count = 0;
      emit(&p, mips_nop());
      emit_li(&p, T0, BASE + 0x20);
      jal = emit(&p, mips_jalr(RA, T0));
      emit(&p, mips_or(V0, RA, R0));
      while (p.count < 9)
         emit(&p, mips_nop());
      emit_stop(&p);
      check(e, "JALR ra in page: delay slot sees new RA", &p, V0, se32(BASE + 4 * jal + 8));

      /* JALR t1, t0 out of page: any rd. */
      p.count = 0;
      emit(&p, mips_nop());
      emit_li(&p, T0, BASE + 0x1000);
      jal = emit(&p, mips_jalr(T1, T0));
      emit(&p, mips_or(V0, T1, R0));
      while (p.count < 0x400)
         emit(&p, mips_nop());
      emit_stop(&p);
      check(e, "JALR t1 out of page: delay slot sees new rd", &p, V0, se32(BASE + 4 * jal + 8));

      /* JALR ra, ra: the jump uses the old RA, the delay slot sees the new. */
      p.count = 0;
      emit(&p, mips_nop());
      emit_li(&p, RA, BASE + 0x20);
      jal = emit(&p, mips_jalr(RA, RA));
      emit(&p, mips_or(V0, RA, R0));
      while (p.count < 9)
         emit(&p, mips_nop());
      emit_stop(&p);
      check(e, "JALR ra, ra: delay slot sees new RA", &p, V0, se32(BASE + 4 * jal + 8));

      /* BGEZAL (control: already links before its delay slot). */
      p.count = 0;
      emit(&p, mips_nop());
      jal = emit(&p, mips_bgezal(R0, 2));
      emit(&p, mips_or(V0, RA, R0));
      emit(&p, mips_nop());
      emit_stop(&p);
      check(e, "BGEZAL: delay slot sees new RA", &p, V0, se32(BASE + 4 * jal + 8));
   }
   return failures ? 1 : 0;
}

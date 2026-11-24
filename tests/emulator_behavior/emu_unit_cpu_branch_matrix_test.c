/* Compare the retired path, slot side effect and link value across engines.
 * A Compare exception terminates taken self branches without modifying code. */
#include <stdio.h>
#include <string.h>
#include "support/cpu_harness.h"

static const struct form { unsigned op, sub; } forms[] = {
   {2,0},{3,0},{4,0},{5,0},{6,0},{7,0},{20,0},{21,0},{22,0},{23,0},
   {1,0},{1,1},{1,2},{1,3},{1,16},{1,17},{1,18},{1,19},
   {17,0},{17,1},{17,2},{17,3},{0,8},{0,9}
};

static int run(enum cpu_engine engine, struct form f, unsigned pc, unsigned target,
               int input, int nop, uint64_t result[4])
{
   struct mips_program p = {0}, body = {0}, hit = {0}, irq = {0};
   unsigned displacement = (target - pc - 4) >> 2;
   unsigned word;
   if (f.op == 0) word = mips_r(S5, 0, f.sub == 9 ? RA : 0, 0, f.sub);
   else if (f.op == 2 || f.op == 3) word = (f.op << 26) | (target >> 2 & 0x3ffffff);
   else if (f.op == 17) word = mips_i(17, 8, f.sub, displacement);
   else if (f.op == 4 && input == 0) word = mips_beq(R0, R0, displacement);
   else word = mips_i(f.op, T0, f.sub, displacement);
   emit(&body, word);
   emit(&body, nop ? 0 : mips_ori(S1, R0, 1));
   emit(&body, mips_ori(S2, R0, 2));
   emit_stop(&body);
   emit(&hit, mips_ori(S2, R0, 3));
   emit_stop(&hit);
   emit(&irq, mips_mfc0(S3,9));
   emit(&irq, mips_ori(S2, R0, 4));
   emit_stop(&irq);
   cpu_harness_load(0x180, irq.words, irq.count);
   cpu_harness_load(pc & 0x7fffff, body.words, body.count);
   if (pc != target) cpu_harness_load(target & 0x7fffff, hit.words, hit.count);
   emit_li(&p, T0, input);
   emit_li(&p, S5, target);
   emit_li(&p, T2, 0x34008001);
   emit(&p, mips_mtc0(T2,12));
   if (f.op == 17) {
      emit_li(&p,T2,input > 0 ? 1u << 23 : 0);
      emit(&p,mips_i(17,6,T2,31u << 11)); /* CTC1 T2,FCSR */
   }
   emit(&p, mips_mtc0(R0,9));
   emit(&p, mips_addiu(T2,R0,400));
   emit(&p, mips_mtc0(T2,11));
   emit(&p, mips_j(pc));
   emit(&p, mips_nop());
   if (!cpu_harness_run(engine,p.words,p.count,0x1000)) return 0;
   result[0]=cpu_harness_gpr(S1);
   result[1]=cpu_harness_gpr(S2);
   result[2]=cpu_harness_gpr(RA);
   result[3]=cpu_harness_gpr(S3);
   return result[1]>=2 && result[1]<=4;
}

int main(void)
{
   static const unsigned positions[] = {0x80003000, 0x80003200, 0x80003ff8, 0x80003ffc};
   for (unsigned f = 0; f < sizeof(forms)/sizeof(forms[0]); ++f)
      for (unsigned k = 0; k < sizeof(positions)/sizeof(positions[0]); ++k) {
         unsigned pc = positions[k];
         unsigned targets[] = {pc, 0x80003400, 0x80002400, 0x80005000};
         for (unsigned t = 0; t < sizeof(targets)/sizeof(targets[0]); ++t)
            for (int input = -1; input <= 1; ++input)
               for (int nop = 0; nop <= 1; ++nop) {
                  uint64_t expected[4] = {0}, got[4] = {0};
                  if (!run(ENGINE_PURE, forms[f], pc, targets[t], input, nop, expected))
                     return 1;
                  for (int e = ENGINE_CACHED; e <= ENGINE_DYNAREC; ++e)
                     if (!run(e, forms[f], pc, targets[t], input, nop, got) ||
                         memcmp(expected, got, sizeof(expected))) {
                        fprintf(stderr, "op %u/%u pc %x target %x input %d nop %d engine %d\n",
                                forms[f].op, forms[f].sub, pc, targets[t], input, nop, e);
                        for (unsigned i = 0; i < 4; ++i)
                           fprintf(stderr, "field %u expected %llx got %llx\n", i,
                                   (unsigned long long)expected[i], (unsigned long long)got[i]);
                        return 1;
                     }
               }
      }
   return 0;
}

/* Enter the middle of a previously compiled routine with a register value
 * its lexical predecessor could never produce. Each child starts with an
 * empty cache. Compare each observation to an uninterrupted run and to a
 * fresh loader. */
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

#include "support/cpu_harness.h"
#include "main/savestates.h"
#include "r4300/cached_interp.h"
#include "r4300/r4300.h"

enum { CHECKPOINTS = 4, CAPACITY = 24 << 20 };
#define VIRTUAL 0x00400000u
#define FRAME_A 0x10000u
#define FRAME_B 0x12000u
#define BASE 0x80004000u

struct snapshot {
   size_t size;
   uint32_t handler_count;
   unsigned char data[CAPACITY];
};
static struct snapshot *saved, *end;
enum run_kind { FREQUENT, PLAIN, RESTORE };
static enum run_kind kind;
enum program { MAPPED, IDLE };
static enum program program;
static int point, finish, start;

static void record(struct snapshot *s)
{
   s->handler_count = cpu_harness_gpr(S4);
   s->size = savestates_get_m64p_size();
   if (!s->size || s->size > CAPACITY || !savestates_save_m64p(s->data, CAPACITY))
      _exit(2);
}

static void checkpoint(void)
{
   if (kind == RESTORE && point == -1) {
      if (!savestates_load_m64p(saved[start].data, saved[start].size))
         _exit(3);
      point = start + 1;
      return;
   }
   if (point >= 0 && kind == FREQUENT) {
      record(&saved[point]);
      if (program == MAPPED && invalid_code[BASE >> 12])
         _exit(5);
   }
   if (point == finish) {
      if (kind != FREQUENT)
         record(end);
      cpu_harness_stop();
   }
   ++point;
}

static void call(struct mips_program *p, uint32_t address)
{
   emit_li(p, S5, address);
   emit(p, mips_jalr(RA, S5));
   emit(p, mips_nop());
}

static void map_code(struct mips_program *p, uint32_t frame)
{
   emit_li(p, T4, VIRTUAL);
   emit(p, mips_mtc0(T4, 10));
   emit_li(p, T4, (frame >> 6) | 0x1f);
   emit(p, mips_mtc0(T4, 2));
   emit(p, mips_mtc0(R0, 3));
   emit(p, mips_mtc0(R0, 5));
   emit(p, mips_mtc0(R0, 0));
   emit(p, mips_tlbwi());
}

/* Warm the new frame at a different entry so its physical page is valid,
 * but has never marked the word that the virtual block compiled. */
static void prepare_mapping(struct mips_program *p)
{
   uint32_t words[] = {mips_addiu(S6, S6, 1), mips_jr(RA), 0, mips_jr(RA), 0};
   cpu_harness_load(FRAME_A, words, 5);
   cpu_harness_load(FRAME_B, words, 5);
   call(p, 0x80000000 | (FRAME_B + 12));
   map_code(p, FRAME_A);
   call(p, VIRTUAL);
}

static void build_mapped(struct mips_program *p)
{
   struct mips_program r = {0};
   emit(&r, mips_nop());
   emit(&r, mips_addiu(T1, R0, 0));
   emit(&r, mips_addiu(T2, R0, 0));
   emit(&r, mips_beq(T1, T2, 2));
   emit(&r, mips_addiu(S1, S1, 1));
   emit(&r, mips_addiu(S2, S2, 1));
   emit(&r, mips_jr(RA));
   emit(&r, mips_nop());
   cpu_harness_load(BASE & 0xffffff, r.words, r.count);
   emit_li(p, S0, CPU_HARNESS_HOOK);
   emit(p, mips_sw(R0, 0, S0));  /* loader parks before the routine ran */
   /* The CPU first executes a JR in DMEM. SP DMA then replaces its
    * delay slot without using a CPU store or changing the JR word. */
   uint32_t dma_words[] = {mips_jr(RA), mips_addiu(S7, S7, 7)};
   cpu_harness_load(0x14000, dma_words, 2);
   emit_li(p, T4, 0xa4000300);
   emit_li(p, T5, mips_jr(RA));
   emit(p, mips_sw(T5, 0, T4));
   emit_li(p, T5, mips_addiu(S7, S7, 1));
   emit(p, mips_sw(T5, 4, T4));
   call(p, 0xa4000300);
   prepare_mapping(p);
   emit_li(p, S3, BASE);
   emit(p, mips_jalr(RA, S3));
   emit(p, mips_nop());
   emit_li(p, S3, BASE + 12);
   emit(p, mips_addiu(T1, R0, 1));
   emit(p, mips_r(0, T1, T1, 0, 0x3c));  /* DSLL32: 1 << 32 */
   for (int i = 0; i < CHECKPOINTS; ++i) {
      if (i == 0) {
         emit_li(p, T4, 0xfffffff0);
         emit(p, mips_mtc0(T4, 9));
         emit(p, mips_addiu(T4, R0, 8));
         emit(p, mips_mtc0(T4, 11));
      }
      emit(p, mips_addiu(T4, R0, 0x1111 + i));
      emit(p, mips_mtc0(T4, 1));  /* read-only Random, latches the bus word */
      emit(p, mips_sw(R0, 0, S0));
      emit(p, mips_mfc0(T4, 7));  /* nonexistent CP0 register reads the latch */
      emit(p, mips_r(S4, T4, S4, 0, 0x21));
      if (i == 0) {
         emit_li(p, T4, 0xa4040000);
         emit_li(p, T5, 0x300);
         emit(p, mips_sw(T5, 0, T4));
         emit_li(p, T5, 0x14000);
         emit(p, mips_sw(T5, 4, T4));
         emit(p, mips_addiu(T5, R0, 7));
         emit(p, mips_sw(T5, 8, T4));   /* SP_RD_LEN */
         map_code(p, FRAME_B);
         call(p, VIRTUAL);
         emit_li(p, T4, 0xa0000000 | FRAME_B);
         emit_li(p, T5, mips_addiu(S6, S6, 7));
         emit(p, mips_sw(T5, 0, T4));
         emit(p, mips_mfc0(T5, 9));
         emit(p, mips_mtc0(T5, 9));
         emit(p, mips_addiu(T5, T5, 16));
         emit(p, mips_mtc0(T5, 11));
      }
      call(p, VIRTUAL);
      call(p, 0xa4000300);
      emit(p, mips_jalr(RA, S3));
      emit(p, mips_nop());
   }
   emit_stop(p);
}

/* Compare is due before entry to an idle branch, but straight-line code has
 * not polled it yet. Record when the handler actually took the interrupt. */
static void build_idle(struct mips_program *p)
{
   struct mips_program h = {0};
   emit(&h, mips_mfc0(S4, 9));
   emit(&h, mips_mfc0(S6, 14));
   emit(&h, mips_mtc0(R0, 11));
   emit(&h, mips_mtc0(S7, 14));
   emit(&h, mips_eret());
   cpu_harness_load(0x180, h.words, h.count);
   emit_li(p, S0, CPU_HARNESS_HOOK);
   emit(p, mips_sw(R0, 0, S0));
   emit_li(p, T0, 0x34008001);
   emit(p, mips_mtc0(T0, 12));
   emit(p, mips_mtc0(R0, 9));
   emit(p, mips_addiu(T0, R0, 40));
   emit(p, mips_mtc0(T0, 11));
   for (int i = 0; i < 48; ++i)
      emit(p, mips_nop());
   emit(p, mips_sw(R0, 0, S0));
   emit(p, mips_beq(R0, R0, -1));
   emit(p, mips_nop());
   cpu_harness_set_gpr(S7, 0x80001000u + 4 * p->count);
   for (int i = 1; i < CHECKPOINTS; ++i)
      emit(p, mips_sw(R0, 0, S0));
   emit_stop(p);
}

static int run(enum run_kind k, int from, int to)
{
   int status;
   pid_t pid = fork();
   if (pid == 0) {
      struct mips_program p = {0};
      kind = k;
      start = from;
      finish = to;
      point = -1;
      if (program == MAPPED)
         build_mapped(&p);
      else
         build_idle(&p);
      cpu_harness_set_hook(checkpoint);
      int stopped = cpu_harness_run(ENGINE_DYNAREC, p.words, p.count, 0x1000);
      int correct = stopped && point == to + 1;
      if (program == MAPPED)
         correct &= cpu_harness_gpr(S7) == (unsigned)(1 + 7 * to) &&
                    cpu_harness_gpr(S6) == (unsigned)(1 + (to != 0) + 7 * to) &&
                    cpu_harness_gpr(S2) == (unsigned)to &&
                    (!to || (cpu_harness_cp0(13) & 0x8000));
      else if (to)
         correct &= cpu_harness_gpr(S4) == 108;
      if (!correct)
         fprintf(stderr, "from %d to %d: branch %llu, TLB %llu, DMEM %llu\n",
                 from, to, (unsigned long long)cpu_harness_gpr(S2),
                 (unsigned long long)cpu_harness_gpr(S6), (unsigned long long)cpu_harness_gpr(S7));
      _exit(correct ? 0 : 4);
   }
   return pid > 0 && waitpid(pid, &status, 0) == pid && WIFEXITED(status) && !WEXITSTATUS(status);
}

int main(void)
{
   saved = mmap(NULL, (CHECKPOINTS + 1) * sizeof(*saved), PROT_READ | PROT_WRITE,
                MAP_SHARED | MAP_ANONYMOUS, -1, 0);
   if (saved == MAP_FAILED)
      return 1;
   end = saved + CHECKPOINTS;
   int ok = 1;
   for (program = MAPPED; program <= IDLE; ++program) {
      ok &= run(FREQUENT, 0, CHECKPOINTS - 1);
      for (int to = 0; to < CHECKPOINTS; ++to) {
         for (int from = -1; from < to; ++from) {
            end->size = 0;
            int match = run(from < 0 ? PLAIN : RESTORE, from, to) &&
                        saved[to].size && end->size == saved[to].size &&
                        !memcmp(end->data, saved[to].data, end->size);
            printf("%s %s checkpoint %d to %d\n", match ? "ok" : "FAIL",
                   program == MAPPED ? "remap" : "idle", from, to);
            if (!match && program == IDLE)
               printf("handler Count %u, frequent saver %u\n", end->handler_count, saved[to].handler_count);
            ok &= match;
         }
      }
   }
   return !ok;
}

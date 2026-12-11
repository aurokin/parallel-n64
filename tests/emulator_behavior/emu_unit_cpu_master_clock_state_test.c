/* A savestate carries the master clock and every pending event's master
 * time (the "PRMC" chunk). A state saved before the chunk existed has only
 * Counts, and must still load and run on exactly as it would have.
 *
 * On each engine a boot program writes Count (so Count's base is not zero)
 * and Compare, then loops across several frames, a Compare match and a wrap
 * of Count. At the first frame end well after those writes, with the match
 * and the wrap still ahead, the saving run has two device events pending,
 * one of them due between two Count ticks, and saves a state. It records its
 * state again 12 frames on, with the match and the wrap behind it. Two fresh
 * processes load at their first frame end and run the same 12 frames: one
 * loads the state as saved, the other the same state with the chunk cut
 * out, as an older core wrote it.
 *
 * Required: the run that loaded the whole state ends in the same bytes as
 * the saving run, clock included, to the unit. The run that loaded the older
 * state ends in the same bytes everywhere outside the chunk; inside it the
 * same events are pending in the same order, each as far from now as in the
 * saving run (the one between ticks, rounded up to its tick), on a clock
 * that reads the same Count. */
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

#include "support/cpu_harness.h"
#include "main/master_clock.h"
#include "main/savestates.h"
#include "main/scheduler.h"
#include "r4300/interrupt.h"
#include "r4300/r4300_core.h"

/* The program's Count and Compare: Count wraps 3,000,000 ticks (a few
 * frames) after it is written, and matches Compare a third of the way
 * earlier. The save is taken once Count is well clear of the write. */
#define COUNT_WRITTEN 0xFFD23940u
#define COMPARE_WRITTEN 0xFFF0BDC0u
#define SAVE_FROM (COUNT_WRITTEN + 0x1000u)
#define FRAMES_AFTER 12
#define STATE_MAX (24u << 20)
#define SCRATCH 0x80002000u
#define CLOCK_CHUNK (12 + SCHEDULER_SAVE_SIZE)

enum role { SAVER, LOADER, CONVERTER, ROLES };

struct record {
   size_t size;
   uint32_t count, cause;
   uint64_t loops;
   unsigned char bytes[STATE_MAX];
};

/* Shared with the forked runs. */
struct shared {
   int saved_ok, loaded_ok;
   size_t saved_size;
   unsigned char saved[STATE_MAX];
   unsigned char older[STATE_MAX];
   struct record end[ROLES];
};

static struct shared *sh;
static enum role role;
static int frames, start_frame;

static uint32_t mips_addu(unsigned rd, unsigned rs, unsigned rt) { return mips_r(rs, rt, rd, 0, 0x21); }

static uint32_t le32(const unsigned char *p)
{
   return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static int64_t le64(const unsigned char *p)
{
   return (int64_t)((uint64_t)le32(p) | ((uint64_t)le32(p + 4) << 32));
}

/* Offset of the clock chunk, which sits among the trailers at the end of a
 * state; 0 if there is none. */
static size_t find_clock_chunk(const unsigned char *state, size_t size)
{
   static const unsigned char head[12] = { 'P', 'R', 'M', 'C', 1, 0, 0, 0, SCHEDULER_SAVE_SIZE, 0, 0, 0 };
   size_t at;
   if (size < 0x10000)
      return 0;
   for (at = size - CLOCK_CHUNK; at > size - 0x10000; at--)
      if (memcmp(state + at, head, sizeof(head)) == 0)
         return at;
   return 0;
}

/* The frontend's side of each frame end. */
static void frame_end(void)
{
   ++frames;
   if (role == SAVER && !start_frame && cpu_harness_cp0(9) >= SAVE_FROM
         && cpu_harness_cp0(9) < COMPARE_WRITTEN) {
      /* A device busy for a while, and one whose event falls between two
       * Count ticks and outlasts the run. */
      add_interrupt_event(SI_INT, 12000);
      schedule_event(PI_INT, mclock_from_count(0x30000000) + 3001);
      sh->saved_size = savestates_get_m64p_size();
      sh->saved_ok = sh->saved_size <= STATE_MAX && savestates_save_m64p(sh->saved, STATE_MAX);
      start_frame = frames;
   }
   if (role != SAVER && frames == 1) {
      const size_t at = find_clock_chunk(sh->saved, sh->saved_size);
      start_frame = 1;
      if (role == LOADER)
         sh->loaded_ok = savestates_load_m64p(sh->saved, sh->saved_size);
      else if (at != 0) {
         memcpy(sh->older, sh->saved, at);
         memcpy(sh->older + at, sh->saved + at + CLOCK_CHUNK, sh->saved_size - at - CLOCK_CHUNK);
         sh->loaded_ok = savestates_load_m64p(sh->older, sh->saved_size - CLOCK_CHUNK);
      }
   }
   if (start_frame && frames == start_frame + FRAMES_AFTER) {
      struct record *r = &sh->end[role];
      r->count = cpu_harness_cp0(9);
      r->cause = cpu_harness_cp0(13);
      r->loops = cpu_harness_gpr(S2);
      r->size = savestates_get_m64p_size();
      if (r->size > STATE_MAX || !savestates_save_m64p(r->bytes, STATE_MAX))
         r->size = 0;
      cpu_harness_stop();
   }
}

static void build(struct mips_program *p)
{
   size_t loop, i;
   p->count = 0;
   emit(p, mips_mtc0(R0, 13));
   emit_li(p, GP, SCRATCH);
   emit_li(p, T3, COUNT_WRITTEN);
   emit_li(p, T4, COMPARE_WRITTEN);
   emit(p, mips_mtc0(T3, 9));
   emit(p, mips_mtc0(T4, 11));
   loop = p->count;
   for (i = 0; i < 20; ++i)
      emit(p, mips_addiu(T2, T2, 1));
   emit(p, mips_mfc0(T0, 9));
   emit(p, mips_addu(S1, S1, T0));               /* the run's timing, summed */
   emit(p, mips_sw(S1, 0, GP));
   emit(p, mips_addiu(S2, S2, 1));
   emit(p, mips_beq(R0, R0, (int16_t)(loop - p->count - 1)));
   emit(p, mips_nop());
}

/* Runs one role in a fresh process: 0 when it finished, else a description. */
static const char *run_forked(enum cpu_engine e, const struct mips_program *p, enum role r)
{
   static char why[64];
   int status;
   pid_t pid = fork();
   if (pid == 0) {
      role = r;
      frames = start_frame = 0;
      cpu_harness_set_frame_hook(frame_end);
      _exit(cpu_harness_run_boot(e, p->words, p->count) ? 0 : 3);
   }
   if (pid < 0 || waitpid(pid, &status, 0) != pid)
      return "fork failed";
   if (WIFSIGNALED(status))
      snprintf(why, sizeof(why), "killed by signal %d", WTERMSIG(status));
   else if (WEXITSTATUS(status) == 3)
      snprintf(why, sizeof(why), "hung");
   else if (WEXITSTATUS(status) != 0)
      snprintf(why, sizeof(why), "exit %d", WEXITSTATUS(status));
   else
      return NULL;
   return why;
}

/* The clock chunk of a run that loaded the older state against the saving
 * run's: 0 when they describe the same machine, else what differs. */
static const char *compare_clocks(const unsigned char *saver, const unsigned char *converter)
{
   const int64_t turn = INT64_C(4) * INT64_C(0x100000000);
   const int64_t now_s = le64(saver), base_s = le64(saver + 8);
   const int64_t now_c = le64(converter), base_c = le64(converter + 8);
   const uint32_t events = le32(saver + 16);
   int between_ticks = 0;
   uint32_t i;

   if (base_s == 0 || base_c != 0)
      return "Count's base: the saving run wrote Count, the older state knows of no write";
   if ((now_s - base_s) % 4 != 0 || (now_c - base_c) % 4 != 0
         || ((now_s - base_s) - (now_c - base_c)) % turn != 0)
      return "the clocks do not read the same Count";
   if (events != le32(converter + 16) || events > SCHEDULER_CAPACITY)
      return "the number of pending events";
   for (i = 0; i < events; i++) {
      const unsigned char *es = saver + 20 + 12 * i, *ec = converter + 20 + 12 * i;
      const int64_t ahead_s = le64(es + 4) - now_s, ahead_c = le64(ec + 4) - now_c;

      if (le32(es) != le32(ec))
         return "the order of the pending events";
      if (le32(es) == PI_INT && ahead_s % 4 != 0) {
         between_ticks = 1;
         if (ahead_c != (ahead_s + 3) / 4 * 4)
            return "the event between two ticks is not at its tick";
      }
      else if (ahead_s != ahead_c)
         return "an event's distance from now";
   }
   return between_ticks ? NULL : "no pending event is between two ticks";
}

int main(void)
{
   enum cpu_engine e;
   int failures = 0;

   setvbuf(stdout, NULL, _IONBF, 0);
   sh = mmap(NULL, sizeof(*sh), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
   if (sh == MAP_FAILED)
      return 2;

   for (e = ENGINE_PURE; e <= ENGINE_DYNAREC; ++e) {
      const struct record *s = &sh->end[SAVER], *l = &sh->end[LOADER], *c = &sh->end[CONVERTER];
      struct mips_program p;
      const char *why;
      size_t at, diff, i;
      int ok;

      build(&p);
      memset(sh, 0, sizeof(*sh));
      why = run_forked(e, &p, SAVER);
      at = why ? 0 : find_clock_chunk(s->bytes, s->size);
      /* The run went where the test means it to: past the Compare match
       * (IP7) and the wrap of Count. */
      ok = !why && sh->saved_ok && s->size && at != 0 && find_clock_chunk(sh->saved, sh->saved_size) != 0
         && (s->cause & 0x8000) && s->count < 0x80000000u;
      printf("%s %-18s saving run: %s, Count %08x, Cause %08x, %llu loops\n", ok ? "ok  " : "FAIL",
            cpu_engine_names[e], why ? why : "finished", s->count, s->cause, (unsigned long long)s->loops);
      if (!ok) {
         failures++;
         continue;
      }

      why = run_forked(e, &p, LOADER);
      diff = 0;
      if (!why && l->size == s->size)
         for (i = 0; i < s->size; ++i)
            diff += s->bytes[i] != l->bytes[i];
      ok = !why && sh->loaded_ok && l->size == s->size && diff == 0;
      printf("%s %-18s loaded the state: %s, Count %08x/%08x, %zu bytes differ\n", ok ? "ok  " : "FAIL",
            cpu_engine_names[e], why ? why : "finished", s->count, l->count, diff);
      failures += !ok;

      sh->loaded_ok = 0;
      why = run_forked(e, &p, CONVERTER);
      diff = 0;
      if (!why && c->size == s->size)
         for (i = 0; i < s->size; ++i)
            if (i < at + 12 || i >= at + CLOCK_CHUNK)
               diff += s->bytes[i] != c->bytes[i];
      ok = !why && sh->loaded_ok && c->size == s->size && diff == 0;
      why = ok ? compare_clocks(s->bytes + at + 12, c->bytes + at + 12) : why;
      ok = ok && !why;
      printf("%s %-18s loaded the older state: %s, Count %08x/%08x, %zu bytes differ outside the clock\n",
            ok ? "ok  " : "FAIL", cpu_engine_names[e], why ? why : "finished", s->count, c->count, diff);
      failures += !ok;
   }
   return failures ? 1 : 0;
}

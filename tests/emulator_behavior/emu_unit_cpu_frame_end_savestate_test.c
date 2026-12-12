/* A frame end never hands the frontend a half-executed instruction, and a
 * state saved or loaded there continues exactly as the saving run does
 * (ADR-0019).
 *
 * The core yields to the frontend from the VI interrupt (retro_return);
 * RetroArch saves and loads there, with the emulation coroutine parked below.
 * The VI is taken by whichever interrupt check first sees it due, and some
 * checks sit inside an instruction: MTC0 Count (before Count is written),
 * MTC0 Status and Cause, a store to MI_INTR_MASK, and any of them inside a
 * branch delay slot (whose branch has not been taken yet).
 *
 * A boot program runs from DMEM like IPL3 and starts with IPL3's
 * "mtc0 zero, Cause; mtc0 zero, Count", so the first VI falls inside that
 * MTC0 Count, where RetroArch's content-start load arrives. It then loops
 * over one such instruction so that most later frame ends fall inside it
 * too. The saving run captures a checkpoint and records its state at frame 5, two frames
 * after the last checkpoint. Hacktarux saves at every frame and repeats the
 * comparison from checkpoints 1, 2 and 3. A fresh process (forked) runs the same program, loads that state at
 * its first frame end (content start) or its second (during play) and
 * runs to the corresponding final frame. Required: both processes finish, the
 * two records are the same bytes, no frame end is inside an instruction or a
 * delay slot, and the word a delay-slot branch jumps over never runs. The
 * MTC0 Count loop also saves while next_interrupt is the untranslated value
 * an MTC0 Count leaves behind, which a load does not restore.
 *
 * A third process runs the program without saving and records at the same
 * frame: the saving run must match it too. A frame end that waited for an
 * instruction to finish (MTC0 Status, Rogue Squadron's exception return) is
 * taken before that instruction's Count is credited; a save there must not
 * drop it.
 *
 * With the VI enabled, the VI found due by an MTC0 Count is also taken as an
 * interrupt before the write: the frame ends with PC at the vector and the
 * handler's ERET runs the write (or its branch, then the write, in a slot). */
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

#include "support/cpu_harness.h"
#include "main/device.h"
#include "main/main.h"
#include "main/savestates.h"
#include "r4300/interrupt.h"
#include "r4300/r4300_core.h"

#define SAVE_FRAME 3
#define FRAMES_AFTER 2
#define STATE_MAX (24u << 20)
#define MI_BASE 0xA4300000u
#define VI_BASE 0xA4400000u
#define SCRATCH 0x80002000u
#define STATUS_IE_MI 0x34000401u   /* power-on Status with IE and IM2 (MI) */

enum body {
   BODY_STATUS, BODY_STATUS_IE, BODY_COUNT, BODY_MI_MASK,
   BODY_COUNT_IN_SLOT, BODY_MI_MASK_IN_SLOT, BODY_COUNT_IE, BODY_COUNT_IE_IN_SLOT, BODIES
};
static const char *const body_names[BODIES] = {
   "MTC0 Status", "MTC0 Status, VI taken", "MTC0 Count", "SW MI_INTR_MASK",
   "MTC0 Count in a delay slot", "SW MI_INTR_MASK in a delay slot",
   "MTC0 Count, VI taken", "MTC0 Count in a slot, VI taken" };

/* Bodies that run with the VI interrupt enabled and so need its handler. */
static int takes_vi(enum body b)
{
   return b == BODY_STATUS_IE || b == BODY_COUNT_IE || b == BODY_COUNT_IE_IN_SLOT;
}

enum role { SAVER, LOADER, PLAIN };

struct record {
   size_t size;
   uint32_t pc, count;
   uint64_t loops, skipped;
   unsigned char bytes[STATE_MAX];
};

/* Shared with the forked runs. */
struct shared {
   int saved_ok, loaded_ok;
   int inside[3];              /* frame ends inside an instruction or a slot */
   uint32_t park_pc[3];
   size_t saved_size;
   unsigned char saved[STATE_MAX];
   struct record end[3];
};

static struct shared *sh;
static enum role role;
static int frames, load_frame;
static int checkpoint_frame = SAVE_FRAME;
static int frequent;

static uint32_t mips_addu(unsigned rd, unsigned rs, unsigned rt) { return mips_r(rs, rt, rd, 0, 0x21); }

static void record_end(struct record *r)
{
   r->pc = *r4300_pc();
   r->count = cpu_harness_cp0(9);
   r->loops = cpu_harness_gpr(S2);
   r->skipped = cpu_harness_gpr(S3);
   r->size = savestates_get_m64p_size();
   if (r->size > STATE_MAX || !savestates_save_m64p(r->bytes, STATE_MAX))
      r->size = 0;
}

/* The frontend's side of each frame end. */
static void frame_end(void)
{
   ++frames;
   sh->inside[role] += interrupt_unsafe_state || g_dev.r4300.delay_slot;
   if (role == SAVER && frequent && frames != checkpoint_frame && frames < SAVE_FRAME + FRAMES_AFTER) {
      if (!savestates_save_m64p(sh->end[SAVER].bytes, STATE_MAX))
         _exit(4);
   }
   if (role == SAVER && frames == checkpoint_frame) {
      sh->park_pc[SAVER] = *r4300_pc();
      sh->saved_size = savestates_get_m64p_size();
      sh->saved_ok = sh->saved_size <= STATE_MAX && savestates_save_m64p(sh->saved, STATE_MAX);
   }
   if (role == LOADER && frames == load_frame) {
      sh->park_pc[LOADER] = *r4300_pc();
      sh->loaded_ok = savestates_load_m64p(sh->saved, sh->saved_size);
   }
   if (frames == (role == LOADER ? load_frame + SAVE_FRAME - checkpoint_frame : SAVE_FRAME) + FRAMES_AFTER) {
      record_end(&sh->end[role]);
      cpu_harness_stop();
   }
}

/* VI handler: acknowledge the VI (write VI_CURRENT), count it, return. */
static void load_vi_handler(void)
{
   struct mips_program h;
   h.count = 0;
   emit(&h, mips_lui(K0, VI_BASE >> 16));
   emit(&h, mips_sw(R0, 0x10, K0));
   emit(&h, mips_addiu(S4, S4, 1));
   emit(&h, mips_eret());
   cpu_harness_load(0x180, h.words, h.count);
}

static void build(struct mips_program *p, enum body b)
{
   size_t loop, i;
   p->count = 0;
   emit(p, mips_mtc0(R0, 13));                   /* IPL3 (CIC-6102) starts so */
   emit(p, mips_mtc0(R0, 9));
   emit(p, mips_mfc0(T1, 12));                   /* Status as it is: IE clear */
   emit(p, mips_lui(T4, MI_BASE >> 16));
   emit_li(p, T5, STATUS_IE_MI);
   emit_li(p, GP, SCRATCH);
   if (takes_vi(b)) {
      emit(p, mips_ori(T6, R0, 0x80));           /* MI_INTR_MASK: set VI */
      emit(p, mips_sw(T6, 0xC, T4));
   }
   if (b == BODY_COUNT_IE || b == BODY_COUNT_IE_IN_SLOT)
      emit(p, mips_mtc0(T5, 12));                /* interrupts stay enabled */
   loop = p->count;
   for (i = 0; i < 20; ++i) {
      switch (b) {
      case BODY_STATUS:
         emit(p, mips_mtc0(T1, 12));
         emit(p, mips_mtc0(T1, 12));
         break;
      case BODY_STATUS_IE:
         emit(p, mips_mtc0(T5, 12));             /* a pending VI is taken here */
         emit(p, mips_mtc0(T1, 12));
         break;
      case BODY_COUNT:
      case BODY_COUNT_IE:                        /* a due VI is taken before the write */
         emit(p, mips_mfc0(T3, 9));
         emit(p, mips_mtc0(T3, 9));
         break;
      case BODY_MI_MASK:
         emit(p, mips_sw(R0, 0xC, T4));          /* no mask bit changes */
         emit(p, mips_sw(R0, 0xC, T4));
         break;
      case BODY_COUNT_IN_SLOT:
      case BODY_COUNT_IE_IN_SLOT:
         emit(p, mips_mfc0(T3, 9));
         emit(p, mips_beq(R0, R0, 2));
         emit(p, mips_mtc0(T3, 9));
         emit(p, mips_addiu(S3, S3, 1));         /* jumped over */
         break;
      case BODY_MI_MASK_IN_SLOT:
         emit(p, mips_beq(R0, R0, 2));
         emit(p, mips_sw(R0, 0xC, T4));
         emit(p, mips_addiu(S3, S3, 1));         /* jumped over */
         break;
      default:
         break;
      }
   }
   emit(p, mips_mfc0(T0, 9));
   emit(p, mips_addu(S1, S1, T0));               /* the run's timing, summed */
   emit(p, mips_sw(S1, 0, GP));
   emit(p, mips_addiu(S2, S2, 1));
   emit(p, mips_beq(R0, R0, (int16_t)(loop - p->count - 1)));
   emit(p, mips_nop());
}

/* Runs one role in a fresh process: 0 when it finished, else a description. */
static const char *run_forked(enum cpu_engine e, const struct mips_program *p, enum body b,
                              enum role r, int at)
{
   static char why[64];
   int status;
   pid_t pid = fork();
   if (pid == 0) {
      role = r;
      load_frame = at;
      frames = 0;
      if (takes_vi(b))
         load_vi_handler();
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

int main(void)
{
   enum cpu_engine e;
   int b, failures = 0;

   setvbuf(stdout, NULL, _IONBF, 0);
   sh = mmap(NULL, sizeof(*sh), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
   if (sh == MAP_FAILED)
      return 2;

   for (e = ENGINE_PURE; e <= ENGINE_DYNAREC; ++e) {
      frequent = e == ENGINE_DYNAREC;
      /* Each fresh loader continues to the same fifth VI, from each of the
       * first three checkpoints of a saver that has saved at every VI. */
      for (int trial = 0; trial < BODIES * (frequent ? SAVE_FRAME : 1); ++trial) {
         b = trial % BODIES;
         checkpoint_frame = frequent ? 1 + trial / BODIES : SAVE_FRAME;
         const struct record *s = &sh->end[SAVER], *l = &sh->end[LOADER];
         struct mips_program p;
         const char *why;
         int at;

         build(&p, (enum body)b);
         memset(sh, 0, sizeof(*sh));
         why = run_forked(e, &p, (enum body)b, SAVER, 0);
         if (why || !sh->saved_ok || !s->size) {
            printf("FAIL %-18s %-32s saving run %s\n", cpu_engine_names[e], body_names[b],
                   why ? why : "wrote no state");
            failures++;
            continue;
         }
         why = run_forked(e, &p, (enum body)b, PLAIN, 0);
         {
            const struct record *u = &sh->end[PLAIN];
            size_t diff = 0, i;
            int ok;
            if (!why && u->size == s->size)
               for (i = 0; i < s->size; ++i)
                  diff += s->bytes[i] != u->bytes[i];
            ok = !why && u->size == s->size && diff == 0;
            printf("%s %-18s %-32s saving run vs a run without the save (saved at pc %08x): ",
                   ok ? "ok  " : "FAIL", cpu_engine_names[e], body_names[b], sh->park_pc[SAVER]);
            if (why)
               printf("run without the save %s\n", why);
            else
               printf("Count %08x/%08x pc %08x/%08x loops %llu/%llu, %zu bytes differ\n",
                      s->count, u->count, s->pc, u->pc,
                      (unsigned long long)s->loops, (unsigned long long)u->loops, diff);
            failures += !ok;
         }
         for (at = 1; at <= 2; ++at) {
            size_t diff = 0, i;
            int ok;
            memset(&sh->end[LOADER], 0, sizeof(sh->end[LOADER]));
            sh->loaded_ok = 0;
            sh->inside[LOADER] = 0;
            why = run_forked(e, &p, (enum body)b, LOADER, at);
            if (!why && l->size == s->size)
               for (i = 0; i < s->size; ++i)
                  diff += s->bytes[i] != l->bytes[i];
            ok = !why && sh->loaded_ok && l->size == s->size && diff == 0
               && !sh->inside[SAVER] && !sh->inside[LOADER] && !s->skipped && !l->skipped;
            printf("%s %-18s %-32s load at frame %d (saved at pc %08x, loaded at pc %08x): ",
                   ok ? "ok  " : "FAIL", cpu_engine_names[e], body_names[b], at,
                   sh->park_pc[SAVER], sh->park_pc[LOADER]);
            if (why)
               printf("loading run %s\n", why);
            else
               printf("Count %08x/%08x pc %08x/%08x loops %llu/%llu, %zu bytes differ, "
                      "frame ends inside an instruction %d/%d, jumped-over word ran %llu/%llu\n",
                      s->count, l->count, s->pc, l->pc,
                      (unsigned long long)s->loops, (unsigned long long)l->loops, diff,
                      sh->inside[SAVER], sh->inside[LOADER],
                      (unsigned long long)s->skipped, (unsigned long long)l->skipped);
            failures += !ok;
         }
      }
   }
   return failures ? 1 : 0;
}

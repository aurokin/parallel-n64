/* A state saved while device transfers are in flight continues as the saving
 * run does (ADR-0019), on each CPU engine.
 *
 * The program switches the VI on and keeps the SI and the AI busy: it keeps
 * two audio buffers queued, sends a joybus frame to the PIF, reads it back,
 * and on every pass folds AI_STATUS, SI_STATUS, the VI's line and the read
 * buffer into a running hash, then clears the buffer. When a buffer ends,
 * when the 64 bytes arrive, when busy clears and where the raster is all
 * change what it computes.
 *
 * The saving run saves at the first frame end from SAVE_FRAME on where a DMA
 * from the PIF is in flight (its bytes not yet in RDRAM) and records its state
 * FRAMES_AFTER frames later. A fresh process (forked) runs the same program,
 * loads the state at its first frame end and records FRAMES_AFTER frames
 * later; a third process runs without saving. All three records must be the
 * same bytes.
 *
 * A second program also switches the VI off and on in every pass. No field ends
 * then; a frame does after a number of cut lines, which the state carries: the
 * save is made to fall halfway to it.
 *
 * The state also loads at full speed, without device time. Frames then end a
 * field apart from the first on: Count must pass whole fields, not run through
 * the ends of all fields since power-on at once. */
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
#define FULL_SPEED_FRAMES 3
#define FIELD_COUNT 789000u      /* 526 lines of 1500 */
#define STATE_MAX (24u << 20)
#define SI_BASE 0xA4800000u
#define VI_BASE 0xA4400000u
#define AI_BASE 0xA4500000u
#define SCRATCH 0x80002000u
#define FRAME_OUT 0x00003000u
#define FRAME_IN 0x00003100u

enum role { SAVER, LOADER, PLAIN, FULL_SPEED_LOADER };

struct record {
   size_t size;
   uint32_t pc, count;
   unsigned char bytes[STATE_MAX];
};

/* Shared with the forked runs. */
struct shared {
   int saved_ok, loaded_ok, save_frame;
   int loaded_read_pending, loaded_si_event;
   uint32_t full_speed_count;       /* Count passed in FULL_SPEED_FRAMES */
   uint32_t full_speed_field;       /* Count a field lasts, right after the load */
   size_t saved_size;
   unsigned char saved[STATE_MAX];
   struct record end[3];
};

static struct shared *sh;
static enum role role;
static int cuts_fields;
static int frames;

static uint32_t mips_addu(unsigned rd, unsigned rs, unsigned rt) { return mips_r(rs, rt, rd, 0, 0x21); }
static uint32_t mips_sll(unsigned rd, unsigned rt, unsigned sa) { return mips_r(0, rt, rd, sa, 0x00); }
static uint32_t mips_andi(unsigned rt, unsigned rs, uint16_t imm) { return mips_i(0x0C, rs, rt, imm); }

static int transfers_in_flight(void)
{
   return g_dev.si.read_pending;
}

static void record_end(struct record *r)
{
   r->pc = *r4300_pc();
   r->count = cpu_harness_cp0(9);
   r->size = savestates_get_m64p_size();
   if (r->size > STATE_MAX || !savestates_save_m64p(r->bytes, STATE_MAX))
      r->size = 0;
}

/* The frontend's side of each frame end. */
static void frame_end(void)
{
   ++frames;
   if (cuts_fields && (role == SAVER || role == PLAIN) && frames == SAVE_FRAME)
      g_dev.vi.cut_lines = 1000;
   if (role == SAVER && !sh->save_frame && frames >= SAVE_FRAME && (cuts_fields || transfers_in_flight())) {
      sh->save_frame = frames;
      sh->saved_size = savestates_get_m64p_size();
      sh->saved_ok = sh->saved_size <= STATE_MAX && savestates_save_m64p(sh->saved, STATE_MAX);
   }
   if (role == LOADER && frames == 1) {
      sh->loaded_ok = savestates_load_m64p(sh->saved, sh->saved_size);
      sh->loaded_read_pending = g_dev.si.read_pending;
      sh->loaded_si_event = has_interrupt_event(SI_INT);
   }
   if (role == FULL_SPEED_LOADER && frames == 1) {
      sh->loaded_ok = savestates_load_m64p(sh->saved, sh->saved_size);
      sh->full_speed_count = cpu_harness_cp0(9);
      sh->full_speed_field = g_dev.vi.delay;
   }
   if (role == FULL_SPEED_LOADER && frames == 1 + FULL_SPEED_FRAMES) {
      sh->full_speed_count = cpu_harness_cp0(9) - sh->full_speed_count;
      cpu_harness_stop();
   }
   if ((role == LOADER && frames == 1 + FRAMES_AFTER) ||
       ((role == SAVER || role == PLAIN) && sh->save_frame && frames == sh->save_frame + FRAMES_AFTER)) {
      record_end(&sh->end[role]);
      cpu_harness_stop();
   }
   if (frames > 200)
      cpu_harness_stop();   /* never found the transfers in flight */
}

static void build(struct mips_program *p)
{
   size_t loop, to_busy, to_read, to_join;
   p->count = 0;
   emit(p, mips_mtc0(R0, 13));
   emit(p, mips_mtc0(R0, 9));
   emit(p, mips_lui(T5, SI_BASE >> 16));
   emit_li(p, GP, SCRATCH);
   emit_li(p, S3, 0x80000000u | FRAME_OUT);
   emit_li(p, S4, 0x80000000u | FRAME_IN);
   emit_li(p, A0, FRAME_OUT);
   emit_li(p, A1, FRAME_IN);
   emit_li(p, T2, 0x1FC007C0u);
   emit_li(p, T0, 0xff010401u);                   /* port 1: read the controller */
   emit(p, mips_sw(T0, 0, S3));
   emit_li(p, T0, 0xffffffffu);
   emit(p, mips_sw(T0, 4, S3));
   emit_li(p, T0, 0xfe000000u);                   /* end of frame */
   emit(p, mips_sw(T0, 8, S3));
   emit_li(p, T0, 1);                             /* command byte: run the frame */
   emit(p, mips_sw(T0, 60, S3));

   emit(p, mips_lui(T4, VI_BASE >> 16));          /* NTSC progressive, interrupt at half-line 2 */
   emit_li(p, T0, 525);
   emit(p, mips_sw(T0, 0x18, T4));                /* VI_V_SYNC */
   emit_li(p, T0, 3093);
   emit(p, mips_sw(T0, 0x1c, T4));                /* VI_H_SYNC */
   emit_li(p, T0, 0x0C150C15u);
   emit(p, mips_sw(T0, 0x20, T4));                /* VI_LEAP */
   emit_li(p, T0, 2);
   emit(p, mips_sw(T0, 0x0c, T4));                /* VI_V_INTR */
   emit(p, mips_sw(T0, 0x00, T4));                /* VI_CTRL: on */

   emit(p, mips_lui(T9, AI_BASE >> 16));
   emit_li(p, T0, 1101);
   emit(p, mips_sw(T0, 0x10, T9));                /* AI_DACRATE: 44.2 kHz */
   emit_li(p, S5, 0x4000);
   emit_li(p, S6, 0x200);

   loop = p->count;
   emit(p, mips_lw(T7, 0x0c, T9));                /* AI_STATUS: keep both of its buffers queued */
   emit(p, mips_addu(S1, S1, T7));
   emit(p, mips_i(0x01, T7, 0, 3));               /* bltz: full */
   emit(p, mips_nop());
   emit(p, mips_sw(S5, 0x00, T9));                /* AI_DRAM_ADDR */
   emit(p, mips_sw(S6, 0x04, T9));                /* AI_LEN */
   emit(p, mips_lw(T0, 0x18, T5));                /* SI_STATUS */
   emit(p, mips_sll(T8, S1, 5));                  /* hash = hash * 33 + ...: nothing it saw is lost */
   emit(p, mips_addu(S1, S1, T8));
   emit(p, mips_addu(S1, S1, T0));
   emit(p, mips_lw(T6, 0x10, T4));                /* VI_V_CURRENT: the line the raster is on */
   emit(p, mips_addu(S1, S1, T6));
   if (cuts_fields) {
      emit(p, mips_sw(R0, 0x00, T4));
      emit(p, mips_ori(T1, R0, 2));
      emit(p, mips_sw(T1, 0x00, T4));
   }
   emit(p, mips_andi(T1, T0, 3));
   to_busy = emit(p, mips_bne(T1, R0, 0));        /* patched below */
   emit(p, mips_nop());
   emit(p, mips_sw(R0, 0x18, T5));                /* idle: acknowledge, start the next transfer */
   emit(p, mips_andi(T3, S2, 1));
   emit(p, mips_addiu(S2, S2, 1));
   to_read = emit(p, mips_bne(T3, R0, 0));
   emit(p, mips_nop());
   emit(p, mips_sw(A0, 0, T5));                   /* SI_DRAM_ADDR */
   emit(p, mips_sw(T2, 0x10, T5));                /* RDRAM -> PIF */
   to_join = emit(p, mips_beq(R0, R0, 0));
   emit(p, mips_nop());
   p->words[to_read] = mips_bne(T3, R0, (int16_t)(p->count - to_read - 1));
   emit(p, mips_sw(A1, 0, T5));
   emit(p, mips_sw(T2, 4, T5));                   /* PIF -> RDRAM */
   p->words[to_busy] = mips_bne(T1, R0, (int16_t)(p->count - to_busy - 1));
   p->words[to_join] = mips_beq(R0, R0, (int16_t)(p->count - to_join - 1));
   emit(p, mips_lw(T6, 0, S4));                   /* the read buffer, once it has arrived */
   emit(p, mips_lw(T7, 4, S4));
   emit(p, mips_sw(R0, 0, S4));
   emit(p, mips_sw(R0, 4, S4));
   emit(p, mips_addu(S1, S1, T6));
   emit(p, mips_addu(S1, S1, T7));
   emit(p, mips_sw(S1, 0, GP));
   emit(p, mips_beq(R0, R0, (int16_t)(loop - p->count - 1)));
   emit(p, mips_nop());
}

/* Runs one role in a fresh process: NULL when it finished, else a description. */
static const char *run_forked(enum cpu_engine e, const struct mips_program *p, enum role r)
{
   static char why[64];
   int status;
   pid_t pid = fork();
   if (pid == 0) {
      role = r;
      frames = 0;
      g_dev.pi.device_time = g_dev.si.device_time = g_dev.vi.device_time = g_dev.ai.device_time = r != FULL_SPEED_LOADER;
      cpu_harness_set_frame_hook(frame_end);
      _exit(cpu_harness_run_boot(e, p->words, p->count) ? 0 : 3);
   }
   if (pid < 0 || waitpid(pid, &status, 0) != pid)
      return "fork failed";
   if (WIFSIGNALED(status))
      snprintf(why, sizeof(why), "killed by signal %d", WTERMSIG(status));
   else if (WEXITSTATUS(status) == 3)
      snprintf(why, sizeof(why), "hung");
   else
      return NULL;
   return why;
}

static size_t differing(const struct record *a, const struct record *b)
{
   size_t diff = 0, i;
   if (a->size != b->size)
      return (size_t)-1;
   for (i = 0; i < a->size; ++i)
      diff += a->bytes[i] != b->bytes[i];
   return diff;
}

int main(void)
{
   enum cpu_engine e;
   int failures = 0;

   setvbuf(stdout, NULL, _IONBF, 0);
   sh = mmap(NULL, sizeof(*sh), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
   if (sh == MAP_FAILED)
      return 2;

   for (cuts_fields = 0; cuts_fields < 2; ++cuts_fields)
   for (e = ENGINE_PURE; e <= ENGINE_CACHED; ++e) {
      const struct record *s = &sh->end[SAVER];
      struct mips_program p;
      const char *why;
      size_t diff;
      int ok;

      build(&p);
      memset(sh, 0, sizeof(*sh));
      why = run_forked(e, &p, SAVER);
      if (why || !sh->saved_ok || !s->size) {
         printf("FAIL %-18s saving run %s\n", cpu_engine_names[e],
                why ? why : sh->save_frame ? "wrote no state" : "never saw the transfers in flight");
         failures++;
         continue;
      }

      why = run_forked(e, &p, PLAIN);
      diff = why ? 0 : differing(s, &sh->end[PLAIN]);
      ok = !why && diff == 0;
      printf("%s %-18s saving run vs a run without the save (frame %d): %s, %zu bytes differ\n",
             ok ? "ok  " : "FAIL", cpu_engine_names[e], sh->save_frame, why ? why : "finished", diff);
      failures += !ok;

      why = run_forked(e, &p, LOADER);
      diff = why ? 0 : differing(s, &sh->end[LOADER]);
      ok = !why && sh->loaded_ok && diff == 0 && (cuts_fields || (sh->loaded_read_pending && sh->loaded_si_event));
      printf("%s %-18s fresh process loads mid-transfer: SI read pending %d, SI event %d, %s, %zu bytes differ\n",
             ok ? "ok  " : "FAIL", cpu_engine_names[e], sh->loaded_read_pending, sh->loaded_si_event,
             why ? why : "finished", diff);
      failures += !ok;

      sh->loaded_ok = 0;
      why = run_forked(e, &p, FULL_SPEED_LOADER);
      ok = !why && sh->loaded_ok && sh->full_speed_count > (FULL_SPEED_FRAMES - 1) * FIELD_COUNT &&
           sh->full_speed_count < (FULL_SPEED_FRAMES + 1) * FIELD_COUNT && sh->full_speed_field == FIELD_COUNT;
      printf("%s %-18s loads at full speed: %s, %u Count in %d frames, %u a field\n", ok ? "ok  " : "FAIL", cpu_engine_names[e],
             why ? why : "finished", (unsigned)sh->full_speed_count, FULL_SPEED_FRAMES, (unsigned)sh->full_speed_field);
      failures += !ok;
   }
   return failures ? 1 : 0;
}

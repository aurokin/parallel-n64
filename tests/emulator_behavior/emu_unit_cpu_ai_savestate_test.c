/* A state saved with two audio buffers queued hands over, once loaded, the
 * same samples as the saving run does (ADR-0019), with and without device
 * time, on each CPU engine.
 *
 * The program keeps two buffers queued at two alternating RDRAM addresses, so
 * AI_DRAM_ADDR names the waiting buffer while the other plays. Before queueing
 * one it writes a pass counter and a running hash into it, so every buffer's
 * samples differ. It reads AI_LEN on every pass, as games poll the AI, which
 * hands over what has played so far.
 *
 * The saving run saves at the first frame end from SAVE_FRAME on where both
 * buffers are queued, then digests every hand-over (RDRAM offset, length and
 * bytes) for FRAMES_AFTER frames and records its state. A fresh process
 * (forked) loads that state at its first frame end and does the same. The
 * digests and the states must be equal. A load that took the playing buffer's
 * address from AI_DRAM_ADDR hands over the waiting buffer in place of the rest
 * of the playing one, then the waiting one again. */
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

#include "support/cpu_harness.h"
#include "main/device.h"
#include "main/main.h"
#include "main/savestates.h"
#include "r4300/r4300_core.h"

#define SAVE_FRAME 3
#define FRAMES_AFTER 2
#define STATE_MAX (24u << 20)
#define VI_BASE 0xA4400000u
#define AI_BASE 0xA4500000u
#define BUFFER_A 0x00004000u
#define BUFFER_TOGGLE 0x1000u
#define BUFFER_LENGTH 0x200u

enum role { SAVER, LOADER };

struct handovers {
   uint64_t digest;
   uint32_t count, bytes;
};

struct record {
   size_t size;
   struct handovers handovers;
   unsigned char bytes[STATE_MAX];
};

/* Shared with the forked runs. */
struct shared {
   int saved_ok, loaded_ok, save_frame;
   uint32_t saved_playing, saved_waiting;
   size_t saved_size;
   unsigned char saved[STATE_MAX];
   struct record end[2];
};

static struct shared *sh;
static enum role role;
static int frames, device_time, digesting;
static struct handovers seen;

static uint32_t mips_addu(unsigned rd, unsigned rs, unsigned rt) { return mips_r(rs, rt, rd, 0, 0x21); }
static uint32_t mips_xori(unsigned rt, unsigned rs, uint16_t imm) { return mips_i(0x0E, rs, rt, imm); }

static void fnv(uint64_t *h, const void *data, size_t size)
{
   const unsigned char *p = data;
   while (size--)
      *h = (*h ^ *p++) * UINT64_C(0x100000001b3);
}

/* Stands in for the audio backend: digests what the AI hands over. */
static void record_push(void *user_data, const void *buffer, size_t size)
{
   const uint32_t offset = (uint32_t)((const uint8_t *)buffer - (const uint8_t *)g_dev.ri.rdram.dram);
   const uint32_t length = (uint32_t)size;
   (void)user_data;
   if (!digesting || !buffer)
      return;
   fnv(&seen.digest, &offset, sizeof(offset));
   fnv(&seen.digest, &length, sizeof(length));
   fnv(&seen.digest, buffer, size);
   seen.count++;
   seen.bytes += length;
}

static void prepare(void)
{
   g_dev.ai.push_audio_samples = record_push;
}

static void start_digest(void)
{
   seen.digest = UINT64_C(0xcbf29ce484222325);
   seen.count = seen.bytes = 0;
   digesting = 1;
}

static void record_end(struct record *r)
{
   r->handovers = seen;
   r->size = savestates_get_m64p_size();
   if (r->size > STATE_MAX || !savestates_save_m64p(r->bytes, STATE_MAX))
      r->size = 0;
}

static int both_queued(void)
{
   return (g_dev.ai.regs[AI_STATUS_REG] & 0x80000000u) &&
      g_dev.ai.fifo[0].address != g_dev.ai.regs[AI_DRAM_ADDR_REG];
}

/* The frontend's side of each frame end. */
static void frame_end(void)
{
   ++frames;
   if (role == SAVER && !sh->save_frame && frames >= SAVE_FRAME && both_queued()) {
      sh->save_frame = frames;
      sh->saved_playing = g_dev.ai.fifo[0].address;
      sh->saved_waiting = g_dev.ai.fifo[1].address;
      sh->saved_size = savestates_get_m64p_size();
      sh->saved_ok = sh->saved_size <= STATE_MAX && savestates_save_m64p(sh->saved, STATE_MAX);
      start_digest();
   }
   if (role == LOADER && frames == 1) {
      sh->loaded_ok = savestates_load_m64p(sh->saved, sh->saved_size);
      start_digest();
   }
   if ((role == LOADER && frames == 1 + FRAMES_AFTER) ||
       (role == SAVER && sh->save_frame && frames == sh->save_frame + FRAMES_AFTER)) {
      record_end(&sh->end[role]);
      cpu_harness_stop();
   }
   if (frames > 200)
      cpu_harness_stop();   /* never found both buffers queued */
}

static void build(struct mips_program *p)
{
   size_t loop;
   p->count = 0;
   emit(p, mips_mtc0(R0, 13));
   emit(p, mips_mtc0(R0, 9));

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
   emit_li(p, S5, BUFFER_A);
   emit_li(p, S6, BUFFER_LENGTH);
   emit(p, mips_lui(S0, 0x8000));                 /* kseg0, to write the buffers */

   loop = p->count;
   emit(p, mips_lw(T7, 0x0c, T9));                /* AI_STATUS */
   emit(p, mips_lw(T6, 0x04, T9));                /* AI_LEN: hands over what has played */
   emit(p, mips_addu(S1, S1, T7));
   emit(p, mips_addu(S1, S1, T6));
   emit(p, mips_i(0x01, T7, 0, (uint16_t)(int16_t)(loop - p->count - 1)));   /* bltz: full, poll again */
   emit(p, mips_nop());
   emit(p, mips_or(S7, S5, S0));
   emit(p, mips_sw(S2, 0, S7));                   /* the buffer's samples: pass and hash */
   emit(p, mips_sw(S1, 4, S7));
   emit(p, mips_sw(S2, BUFFER_LENGTH - 4, S7));
   emit(p, mips_sw(S5, 0x00, T9));                /* AI_DRAM_ADDR */
   emit(p, mips_sw(S6, 0x04, T9));                /* AI_LEN */
   emit(p, mips_addiu(S2, S2, 1));
   emit(p, mips_xori(S5, S5, BUFFER_TOGGLE));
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
      digesting = 0;
      g_dev.pi.device_time = g_dev.si.device_time = g_dev.vi.device_time = g_dev.ai.device_time =
         (unsigned)device_time;
      cpu_harness_set_prepare_hook(prepare);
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

   for (device_time = 0; device_time <= 1; ++device_time)
      for (e = ENGINE_PURE; e <= ENGINE_CACHED; ++e) {
         const char *mode = device_time ? "device time" : "main line";
         const struct record *s = &sh->end[SAVER], *l = &sh->end[LOADER];
         struct mips_program p;
         const char *why;
         size_t diff;
         int ok;

         build(&p);
         memset(sh, 0, sizeof(*sh));
         why = run_forked(e, &p, SAVER);
         if (why || !sh->saved_ok || !s->size || !s->handovers.count) {
            printf("FAIL %-11s %-18s saving run %s\n", mode, cpu_engine_names[e],
                   why ? why : !sh->save_frame ? "never had both buffers queued"
                   : !s->size ? "wrote no state" : "handed nothing over");
            failures++;
            continue;
         }

         why = run_forked(e, &p, LOADER);
         diff = why ? 0 : differing(s, l);
         ok = !why && sh->loaded_ok && diff == 0 &&
            l->handovers.digest == s->handovers.digest &&
            l->handovers.count == s->handovers.count && l->handovers.bytes == s->handovers.bytes;
         printf("%s %-11s %-18s load with 0x%05x playing, 0x%05x waiting: %s; hand-overs "
                "%u/%u, bytes %u/%u, digest %016llx/%016llx (saving/loaded); %zu state bytes differ\n",
                ok ? "ok  " : "FAIL", mode, cpu_engine_names[e], sh->saved_playing, sh->saved_waiting,
                why ? why : "finished", s->handovers.count, l->handovers.count,
                s->handovers.bytes, l->handovers.bytes,
                (unsigned long long)s->handovers.digest, (unsigned long long)l->handovers.digest, diff);
         failures += !ok;
      }
   return failures ? 1 : 0;
}

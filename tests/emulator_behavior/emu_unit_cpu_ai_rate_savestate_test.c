/* A state load restores the audio sample rate at once, with and without
 * device time, on each CPU engine.
 *
 * The AI hands the backend its sample rate (set_audio_format) lazily, when a
 * DMA starts after AI_DACRATE or AI_BITRATE changed. A load restores the
 * registers, but the backend kept the rate it last heard until the next DMA
 * started, so the rest of the buffer in progress (and with it, in a fresh
 * process, everything up to that point) was resampled at the wrong pitch.
 *
 * The program keeps one RDRAM buffer queued and requeued at rate A, polling
 * AI_STATUS. At the first frame end from SAVE_FRAME on with a buffer in
 * progress the run saves, then the host writes rate B to AI_DACRATE (as a game
 * changing rate between scenes would). After SWITCH_FRAMES frames, by when
 * rate B has reached the backend, the state is loaded. Every hand-over from
 * the load to FRAMES_AFTER frames later must be at rate A, and the backend
 * must not be told rate B again. */
#include <stdio.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#include "support/cpu_harness.h"
#include "main/device.h"
#include "main/main.h"
#include "main/savestates.h"
#include "r4300/r4300_core.h"

#define SAVE_FRAME 3
#define SWITCH_FRAMES 3
#define FRAMES_AFTER 2
#define STATE_MAX (24u << 20)
#define VI_BASE 0xA4400000u
#define AI_BASE 0xA4500000u
#define BUFFER 0x00004000u
#define BUFFER_LENGTH 0x200u
#define DACRATE_A 1101u               /* 44.2 kHz NTSC */
#define DACRATE_B 2203u               /* 22.1 kHz */

/* What one run reports to the parent through its exit status and stdout. */
static int frames, device_time, save_frame, loaded, load_frame;
static unsigned int rate_now, rate_a, rate_b, rate_at_load;
static unsigned int rate_b_heard, rates_after_load, wrong_rate_after_load;
static uint32_t bytes_after, wrong_bytes_after;
static size_t state_size;
static unsigned char state[STATE_MAX];

/* Stand in for the audio backend. */
static void record_format(void *user_data, unsigned int frequency, unsigned int bits)
{
   (void)user_data; (void)bits;
   rate_now = frequency;
   rate_b_heard |= frequency == rate_b;
   if (loaded) {
      rates_after_load++;
      wrong_rate_after_load += frequency != rate_a;
   }
}

static void record_push(void *user_data, const void *buffer, size_t size)
{
   (void)user_data; (void)buffer;
   if (!loaded)
      return;
   bytes_after += (uint32_t)size;
   if (rate_now != rate_a)
      wrong_bytes_after += (uint32_t)size;
}

static void prepare(void)
{
   g_dev.ai.set_audio_format = record_format;
   g_dev.ai.push_audio_samples = record_push;
   rate_a = g_dev.vi.clock / (1 + DACRATE_A);
   rate_b = g_dev.vi.clock / (1 + DACRATE_B);
}

/* The frontend's side of each frame end. */
static void frame_end(void)
{
   ++frames;
   if (!save_frame && frames >= SAVE_FRAME && (g_dev.ai.regs[AI_STATUS_REG] & 0x40000000u)) {
      save_frame = frames;
      state_size = savestates_get_m64p_size();
      if (state_size > STATE_MAX || !savestates_save_m64p(state, STATE_MAX)) {
         printf("save failed\n");
         cpu_harness_stop();
         return;
      }
      write_ai_regs(&g_dev.ai, AI_BASE + 0x10, DACRATE_B, ~0u);
   }
   if (save_frame && !loaded && frames == save_frame + SWITCH_FRAMES) {
      if (!rate_b_heard || !savestates_load_m64p(state, state_size)) {
         printf("%s\n", rate_b_heard ? "load failed" : "rate B never reached the backend");
         cpu_harness_stop();
         return;
      }
      loaded = 1;
      load_frame = frames;
      rate_at_load = rate_now;
   }
   if (loaded && frames == load_frame + FRAMES_AFTER)
      cpu_harness_stop();
   if (frames > 200)
      cpu_harness_stop();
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
   emit_li(p, T0, DACRATE_A);
   emit(p, mips_sw(T0, 0x10, T9));                /* AI_DACRATE: rate A */
   emit_li(p, S5, BUFFER);
   emit_li(p, S6, BUFFER_LENGTH);

   loop = p->count;
   emit(p, mips_lw(T7, 0x0c, T9));                /* AI_STATUS */
   emit(p, mips_i(0x01, T7, 0, (uint16_t)(int16_t)(loop - p->count - 1)));   /* bltz: full, poll again */
   emit(p, mips_nop());
   emit(p, mips_sw(S5, 0x00, T9));                /* AI_DRAM_ADDR */
   emit(p, mips_sw(S6, 0x04, T9));                /* AI_LEN */
   emit(p, mips_beq(R0, R0, (int16_t)(loop - p->count - 1)));
   emit(p, mips_nop());
}

/* Runs in a fresh process; exit status 0 when every check held. */
static int run(enum cpu_engine e, const struct mips_program *p)
{
   const char *mode = device_time ? "device time" : "main line";
   int ok;
   g_dev.pi.device_time = g_dev.si.device_time = g_dev.vi.device_time = g_dev.ai.device_time =
      (unsigned)device_time;
   cpu_harness_set_prepare_hook(prepare);
   cpu_harness_set_frame_hook(frame_end);
   if (!cpu_harness_run_boot(e, p->words, p->count) || !loaded) {
      printf("FAIL %-11s %-18s %s\n", mode, cpu_engine_names[e], loaded ? "hung" : "never loaded");
      return 1;
   }
   ok = rate_at_load == rate_a && bytes_after > 0 && wrong_bytes_after == 0 && wrong_rate_after_load == 0;
   printf("%s %-11s %-18s rates A %u B %u; at load %u; after load %u of %u bytes at a wrong rate, "
          "%u rate changes (%u wrong)\n", ok ? "ok  " : "FAIL", mode, cpu_engine_names[e],
          rate_a, rate_b, rate_at_load, wrong_bytes_after, bytes_after,
          rates_after_load, wrong_rate_after_load);
   return !ok;
}

int main(void)
{
   enum cpu_engine e;
   int failures = 0;

   setvbuf(stdout, NULL, _IONBF, 0);
   for (device_time = 0; device_time <= 1; ++device_time)
      for (e = ENGINE_PURE; e <= ENGINE_DYNAREC; ++e) {
         struct mips_program p;
         int status;
         pid_t pid;
         build(&p);
         pid = fork();
         if (pid == 0)
            _exit(run(e, &p));
         if (pid < 0 || waitpid(pid, &status, 0) != pid || !WIFEXITED(status) || WEXITSTATUS(status)) {
            if (pid > 0 && WIFSIGNALED(status))
               printf("FAIL %-18s killed by signal %d\n", cpu_engine_names[e], WTERMSIG(status));
            failures++;
         }
      }
   return failures ? 1 : 0;
}

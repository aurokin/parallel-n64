/* Idle output (audio_plugin.h): while no AI buffer plays, the frontend still
 * receives the time that passes (a hand-over without a buffer), as the DAC's
 * held level decaying to zero (default), as silence, or not at all (off).
 * Guest RDRAM and the device are the same bytes after any hand-over.
 *
 * Links the real audio backend and the bundled resampler; the machine is a
 * zeroed device with only RDRAM and the VI clock set. */
#include "main/device.h"
#include "plugin/audio_libretro/audio_plugin.h"

#include <libretro.h>
#undef NDEBUG
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

void set_audio_format_via_libretro(void* user_data, unsigned int frequency, unsigned int bits);
void push_audio_samples_via_libretro(void* user_data, const void* buffer, size_t size);

/* Symbols the resampler's driver lookup references but never reaches here. */
int config_userdata_get_float(void *u, const char *k, float *v, float d) { (void)u; (void)k; *v = d; return 0; }
int config_userdata_get_int(void *u, const char *k, int *v, int d) { (void)u; (void)k; *v = d; return 0; }
int config_userdata_get_hex(void *u, const char *k, unsigned *v, unsigned d) { (void)u; (void)k; *v = d; return 0; }
int config_userdata_get_float_array(void *u, const char *k, float **v, unsigned *n, const float *d, unsigned nd)
{ (void)u; (void)k; (void)v; (void)n; (void)d; (void)nd; return 0; }
int config_userdata_get_int_array(void *u, const char *k, int **v, unsigned *n, const int *d, unsigned nd)
{ (void)u; (void)k; (void)v; (void)n; (void)d; (void)nd; return 0; }
int config_userdata_get_string(void *u, const char *k, char **o, const char *d) { (void)u; (void)k; (void)o; (void)d; return 0; }
void config_userdata_free(void *p) { (void)p; }

struct device g_dev;
static uint32_t ram[0x10000 / 4];

/* The frontend: counts frames and keeps the last ones. */
#define KEEP 4096
static size_t received;
static int16_t kept[KEEP * 2];
static size_t kept_frames;
static size_t frontend(const int16_t *data, size_t frames)
{
   size_t i;
   for (i = 0; i < frames; i++)
   {
      kept[(kept_frames % KEEP) * 2]     = data[i * 2];
      kept[(kept_frames % KEEP) * 2 + 1] = data[i * 2 + 1];
      kept_frames++;
   }
   received += frames;
   return frames;
}
retro_audio_sample_batch_t audio_batch_cb = frontend;

static size_t refuses(const int16_t *data, size_t frames) { (void)data; (void)frames; return 0; }

enum { NTSC_CLOCK = 48681812, RATE = 32000 };

static void start(enum audio_idle_mode mode)
{
   memset(&g_dev, 0, sizeof(g_dev));
   g_dev.ri.rdram.dram = ram;
   g_dev.ri.rdram.dram_size = sizeof(ram);
   g_dev.vi.clock = NTSC_CLOCK;
   g_dev.ai.vi = &g_dev.vi;
   deinit_audio_libretro();
   init_audio_libretro(2048);
   audio_idle_set_mode(mode);
   set_audio_format_via_libretro(&g_dev.ai, RATE, 16);
   received = kept_frames = 0;
}

/* Hands `frames` guest frames of a constant level to the backend, as the AI
 * does, from RDRAM: left in the word's upper half. */
static void hand_over(size_t frames, int16_t left, int16_t right)
{
   size_t i;
   for (i = 0; i < frames; i++)
      ram[i] = ((uint32_t)(uint16_t)left << 16) | (uint16_t)right;
   push_audio_samples_via_libretro(&g_dev.ai, ram, frames * 4);
}

static void idle(size_t frames) { push_audio_samples_via_libretro(&g_dev.ai, NULL, frames * 4); }

static int16_t last(size_t back, int channel) { return kept[((kept_frames - 1 - back) % KEEP) * 2 + channel]; }

int main(void)
{
   static uint32_t ram_before[sizeof(ram) / 4];
   static struct device dev_before;
   int i;
   size_t at;

   setvbuf(stdout, NULL, _IONBF, 0);
   /* A second of idle time is a second at 44.1 kHz. */
   start(AUDIO_IDLE_HOLD);
   for (i = 0; i < 60; i++)
      idle(i % 3 ? 533 : 534);
   printf("hold, idle second: %zu frames\n", received);
   assert(labs((long)received - 44100) <= 64);   /* the resampler rounds per call */

   /* Off: nothing while idle. */
   start(AUDIO_IDLE_OFF);
   idle(RATE);
   assert(received == 0);

   /* A gap is heard where it is, between the buffers around it. */
   start(AUDIO_IDLE_SILENCE);
   hand_over(RATE / 100, 16384, 16384);
   idle(RATE / 100);
   hand_over(RATE / 100, 16384, 16384);
   assert(labs((long)received - 1323) <= 2);
   assert(last(1323 - 220, 0) > 16000 && last(1323 - 661, 0) == 0 && last(220, 0) > 16000);

   /* Hold: the level of the last frame handed over, decaying to zero within
    * milliseconds (3 ms time constant). */
   start(AUDIO_IDLE_HOLD);
   hand_over(RATE / 60, 16384, -16384);
   at = kept_frames;
   for (i = 0; i < 3; i++)
      idle(RATE / 60);
   printf("hold: first idle frame %d %d, last %d %d\n", kept[(at + 4) % KEEP * 2], kept[(at + 4) % KEEP * 2 + 1],
          last(0, 0), last(0, 1));
   assert(kept[(at + 4) % KEEP * 2] > 12000 && kept[(at + 4) % KEEP * 2 + 1] < -12000);
   assert(abs(last(0, 0)) <= 1 && abs(last(0, 1)) <= 1);

   /* Silence: zeros once the resampler's history has passed. */
   start(AUDIO_IDLE_SILENCE);
   hand_over(RATE / 60, 16384, -16384);
   idle(RATE / 60);
   for (at = 0; at < 735 - 90; at++)   /* a frame less 64 taps at 32 kHz */
      assert(last(at, 0) == 0 && last(at, 1) == 0);

   /* Frontend-side only: idle output leaves guest RDRAM and the device the
    * same bytes. */
   start(AUDIO_IDLE_HOLD);
   hand_over(64, 1000, -1000);
   memcpy(ram_before, ram, sizeof(ram));
   memcpy(&dev_before, &g_dev, sizeof(g_dev));
   at = received;
   idle(RATE / 60);
   assert(received > at);
   assert(memcmp(ram_before, ram, sizeof(ram)) == 0);
   assert(memcmp(&dev_before, &g_dev, sizeof(g_dev)) == 0);

   /* RDRAM is only read: a buffer played twice is the same both times. The
    * backend used to exchange its channels in place. */
   start(AUDIO_IDLE_OFF);
   hand_over(2048, 8000, -4000);
   memcpy(ram_before, ram, sizeof(ram));
   push_audio_samples_via_libretro(&g_dev.ai, ram, 2048 * 4);
   assert(memcmp(ram_before, ram, sizeof(ram)) == 0);
   assert(abs(last(0, 0) - 8000) < 16 && abs(last(0, 1) + 4000) < 16);

   /* A loaded state's sound starts from the level heard last, whether a buffer
    * or a gap comes first, and is untouched after a frame (run-ahead loads one
    * every frame). The step without this is 32,000. */
   for (i = 0; i < 2; i++)
   {
      int step = 0, channel;
      start(AUDIO_IDLE_HOLD);
      hand_over(2048, 16000, -16000);
      at = kept_frames;
      audio_state_loaded_libretro();
      if (i)
         idle(2048);
      else
         hand_over(2048, -16000, 16000);
      for (; at < kept_frames; at++)
         for (channel = 0; channel < 2; channel++)
         {
            const int now = kept[at % KEEP * 2 + channel], before = kept[(at - 1) % KEEP * 2 + channel];
            step = abs(now - before) > step ? abs(now - before) : step;
         }
      printf("load before a %s: largest step %d\n", i ? "gap" : "buffer", step);
      assert(step < 400);
      for (at = 0; at < 2048 * 441 / 320 - 735; at++)
         assert(abs(last(at, 0) - (i ? 0 : -16000)) <= 1 && abs(last(at, 1) - (i ? 0 : 16000)) <= 1);
   }

   /* Any rate leaves room for input, and a frontend that takes nothing does
    * not hold the core. */
   set_audio_format_via_libretro(&g_dev.ai, 0, 16);
   push_audio_samples_via_libretro(&g_dev.ai, ram, 2048 * 4);
   /* 2,048 samples at 24 MHz are under 4 at 44.1 kHz. The step for them does
    * not fit the resampler's 32 bits. */
   set_audio_format_via_libretro(&g_dev.ai, 24340906, 16);
   at = kept_frames;
   push_audio_samples_via_libretro(&g_dev.ai, ram, 2048 * 4);
   assert(kept_frames - at <= 5);
   audio_batch_cb = refuses;
   push_audio_samples_via_libretro(&g_dev.ai, ram, 2048 * 4);
   audio_batch_cb = frontend;

   deinit_audio_libretro();
   printf("ok\n");
   return 0;
}

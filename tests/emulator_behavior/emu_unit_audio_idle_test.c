/* Idle output (audio_plugin.h): while no AI buffer plays, the frontend still
 * receives the frames machine time ran, as the DAC's held level decaying to
 * zero (default), as silence, or not at all (off), and nothing while a
 * buffer plays. A frame end reads only its arguments: guest RDRAM and the
 * device are the same bytes after it.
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

static int16_t last(size_t back, int channel) { return kept[((kept_frames - 1 - back) % KEEP) * 2 + channel]; }

int main(void)
{
   static uint32_t ram_before[sizeof(ram) / 4];
   static struct device dev_before;
   int i;
   size_t at;

   setvbuf(stdout, NULL, _IONBF, 0);
   /* A second of idle machine time at 60 frames a second: about a second at
    * 44.1 kHz (the resampler keeps a few frames of history back). */
   start(AUDIO_IDLE_HOLD);
   for (i = 0; i < 60; i++)
      audio_frame_end_libretro(60.0, 0);
   printf("hold, idle second: %zu frames\n", received);
   assert(labs((long)received - 44100) <= 64);   /* the resampler rounds per call */

   /* Off: nothing while idle, as before. */
   start(AUDIO_IDLE_OFF);
   for (i = 0; i < 60; i++)
      audio_frame_end_libretro(60.0, 0);
   assert(received == 0);

   /* A buffer plays through the frame end: nothing is added, and the frames
    * it hands over later count against the time. */
   start(AUDIO_IDLE_HOLD);
   audio_frame_end_libretro(60.0, 1);
   assert(received == 0);
   hand_over(RATE / 60 * 2, 0, 0);
   at = received;
   audio_frame_end_libretro(60.0, 0);
   printf("busy then a buffer: %zu frames, %zu idle after it\n", at, received - at);
   assert(received == at);

   /* A frame with a short buffer, idle at its end: idle output fills the
    * rest of the frame's time. */
   start(AUDIO_IDLE_HOLD);
   for (i = 0; i < 60; i++)
   {
      hand_over(RATE / 120, 0, 0);
      audio_frame_end_libretro(60.0, 0);
   }
   printf("half buffers: %zu frames a second\n", received);
   assert(labs((long)received - 44100) <= 64);   /* the resampler rounds per call */

   /* Hold: the level of the last frame handed over, decaying to zero within
    * milliseconds (3 ms time constant). */
   start(AUDIO_IDLE_HOLD);
   hand_over(RATE / 60, 16384, -16384);
   at = kept_frames;
   for (i = 0; i < 3; i++)
      audio_frame_end_libretro(60.0, 0);
   printf("hold: first idle frame %d %d, last %d %d\n", kept[(at + 4) % KEEP * 2], kept[(at + 4) % KEEP * 2 + 1],
          last(0, 0), last(0, 1));
   assert(kept[(at + 4) % KEEP * 2] > 12000 && kept[(at + 4) % KEEP * 2 + 1] < -12000);
   assert(abs(last(0, 0)) <= 1 && abs(last(0, 1)) <= 1);

   /* Silence: zeros once the resampler's history has passed. */
   start(AUDIO_IDLE_SILENCE);
   hand_over(RATE / 60, 16384, -16384);
   audio_frame_end_libretro(60.0, 0);
   audio_frame_end_libretro(60.0, 0);
   for (at = 0; at < 735 - 90; at++)   /* a frame less 64 taps at 32 kHz */
      assert(last(at, 0) == 0 && last(at, 1) == 0);

   /* Frontend-side only: a frame end with idle output leaves guest RDRAM and
    * the device the same bytes. */
   start(AUDIO_IDLE_HOLD);
   hand_over(64, 1000, -1000);
   memcpy(ram_before, ram, sizeof(ram));
   memcpy(&dev_before, &g_dev, sizeof(g_dev));
   at = received;
   audio_frame_end_libretro(60.0, 0);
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

   /* Any rate leaves room for input, and a frontend that takes nothing does
    * not hold the core. */
   set_audio_format_via_libretro(&g_dev.ai, 0, 16);
   push_audio_samples_via_libretro(&g_dev.ai, ram, 2048 * 4);
   audio_batch_cb = refuses;
   push_audio_samples_via_libretro(&g_dev.ai, ram, 2048 * 4);
   audio_batch_cb = frontend;

   deinit_audio_libretro();
   printf("ok\n");
   return 0;
}

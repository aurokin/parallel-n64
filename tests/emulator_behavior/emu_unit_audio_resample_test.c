/* What the resampler does to a game's sound on its way to the frontend: a tone
 * inside the game's band comes out as loud as it went in, alone, whatever the
 * game's rate, and however the AI cut it into pieces.
 *
 * Links the real audio backend and the bundled resampler. */
#include "main/device.h"
#include "plugin/audio_libretro/audio_plugin.h"

#include <libretro.h>
#undef NDEBUG
#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef __GLIBC__
#include <malloc.h>
#endif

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
enum { PAIRS = 32768, AMPLITUDE = 12000 };
static const double TAU = 6.283185307179586;
static uint32_t ram[PAIRS];
static int16_t out[PAIRS * 5 * 2], whole[PAIRS * 5 * 2];
static size_t received;
static size_t frontend(const int16_t *data, size_t frames)
{
   assert(received + frames <= PAIRS * 5);
   memcpy(out + received * 2, data, frames * 4);
   received += frames;
   return frames;
}
retro_audio_sample_batch_t audio_batch_cb = frontend;

static void play(unsigned rate, size_t piece)
{
   size_t at;

   memset(&g_dev, 0, sizeof(g_dev));
   g_dev.ri.rdram.dram = ram;
   g_dev.ri.rdram.dram_size = sizeof(ram);
   deinit_audio_libretro();
   init_audio_libretro(2048);
   set_audio_format_via_libretro(&g_dev.ai, rate, 16);
   received = 0;
   for (at = 0; at < PAIRS; at += piece)
      push_audio_samples_via_libretro(&g_dev.ai, ram + at, (piece < PAIRS - at ? piece : PAIRS - at) * 4);
}

/* Fits the tone `cycles` cycles a guest sample to the left channel: its gain
 * and what is left beside it, both in dB of the tone put in. */
static void measure(unsigned rate, double cycles, double *gain, double *rest)
{
   /* The step the resampler takes, in 2^-24 of a guest sample. */
   const double step = (uint32_t)(16777216.0 / (44100.0 / rate)) / 16777216.0;
   const double w = TAU * cycles * step;
   const size_t skip = 2000, n = received - 2 * skip;
   double ss = 0, cc = 0, sc = 0, ys = 0, yc = 0, yy = 0, det, a, b;
   size_t i;

   for (i = 0; i < n; i++)
   {
      const double s = sin(w * i), c = cos(w * i), y = out[(skip + i) * 2];
      ss += s * s; cc += c * c; sc += s * c; ys += y * s; yc += y * c; yy += y * y;
   }
   det = ss * cc - sc * sc;
   a = (ys * cc - yc * sc) / det;
   b = (yc * ss - ys * sc) / det;
   *gain = 20 * log10(sqrt(a * a + b * b) / AMPLITUDE);
   *rest = 10 * log10(fmax((yy - a * ys - b * yc) / n, 1e-9) / (AMPLITUDE * (double)AMPLITUDE / 2));
}

/* A session starts from silence: no sample of the one before it, and nothing
 * the allocator left in the resampler's memory, comes out first. */
static void check_start(void)
{
   size_t i;

#ifdef __GLIBC__
   /* Keep the resampler on the heap and fill what is allocated: 0x3e bytes
    * are floats of 0.19. */
   mallopt(M_MMAP_THRESHOLD, 16 << 20);
   mallopt(M_PERTURB, 0xff ^ 0x3e);
#endif
   for (i = 0; i < PAIRS; i++)
      ram[i] = 0x20002000u;
   play(32006, PAIRS);
   assert(out[PAIRS] > 8000);
   memset(ram, 0, sizeof(ram));
   play(32006, PAIRS);
   for (i = 0; i < received * 2; i++)
      assert(out[i] == 0);
#ifdef __GLIBC__
   mallopt(M_PERTURB, 0);
#endif
}

int main(void)
{
   static const unsigned rates[] = { 11025, 22050, 26800, 32006, 44136, 48009 };
   size_t i, k;

   check_start();
   for (i = 0; i < sizeof(rates) / sizeof(rates[0]); i++)
      for (k = 1; k <= 7; k++)   /* eighths of the game's band */
      {
         const double cycles = k / 16.0 * 0.9999;
         double gain, rest;
         size_t n, total;

         for (n = 0; n < PAIRS; n++)
            ram[n] = (uint32_t)(uint16_t)(int16_t)lrint(AMPLITUDE * sin(TAU * cycles * n)) << 16;
         play(rates[i], PAIRS);
         measure(rates[i], cycles, &gain, &rest);
         printf("%5u Hz, %u/8 of the band: %+.2f dB, rest %.0f dB\n", rates[i], (unsigned)k, gain, rest);
         assert(fabs(gain) < (k < 7 ? 0.1 : 3.0));
         assert(rest < -80);
         total = received;
         memcpy(whole, out, total * 4);

         /* Pieces join without a seam. */
         play(rates[i], 533);
         assert(received == total && memcmp(whole, out, total * 4) == 0);
      }
   deinit_audio_libretro();
   return 0;
}

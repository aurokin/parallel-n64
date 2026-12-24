/* * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * *
 *   Mupen64plus - audio_backend_compat.c                                  *
 *   Mupen64Plus homepage: http://code.google.com/p/mupen64plus/           *
 *   Copyright (C) 2014 Bobby Smiles                                       *
 *                                                                         *
 *   This program is free software; you can redistribute it and/or modify  *
 *   it under the terms of the GNU General Public License as published by  *
 *   the Free Software Foundation; either version 2 of the License, or     *
 *   (at your option) any later version.                                   *
 *                                                                         *
 *   This program is distributed in the hope that it will be useful,       *
 *   but WITHOUT ANY WARRANTY; without even the implied warranty of        *
 *   MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the         *
 *   GNU General Public License for more details.                          *
 *                                                                         *
 *   You should have received a copy of the GNU General Public License     *
 *   along with this program; if not, write to the                         *
 *   Free Software Foundation, Inc.,                                       *
 *   51 Franklin Street, Fifth Floor, Boston, MA 02110-1301, USA.          *
 * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * */

#include "api/m64p_types.h"
#include <libretro.h>
#include "ai/ai_controller.h"
#include "main/main.h"
#include "main/device.h"
#include "main/rom.h"
#include "plugin/plugin.h"
#include "plugin/audio_libretro/audio_plugin.h"
#include "plugin/audio_libretro/audio_record.h"
#include "ri/ri_controller.h"
#include "vi/vi_controller.h"

#include <math.h>
#include <stdio.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>

#include <audio/conversion/s16_to_float.h>
#include <audio/audio_resampler.h>

extern retro_audio_sample_batch_t audio_batch_cb;

static unsigned MAX_AUDIO_FRAMES = 2048;

/* The slowest DAC rate a 14-bit AI_DACRATE gives is 2,968 Hz (MPAL). A lower
 * one would leave no room for a single input frame in the output buffers. */
enum { MIN_GUEST_RATE = 2000 };
/* The fastest one, 24 MHz, overflows the resampler's 32-bit step, which then
 * runs backwards out of its output buffer on ARM. libultra allows no more than
 * 369 kHz. Above that every guest_stride-th sample is played at a rate as
 * much lower: a buffer or a gap still lasts as long as it should. */
enum { MAX_GUEST_RATE = 400000 };
static unsigned guest_stride = 1;
static int GameFreq = 33600;   /* of the samples played */

static const retro_resampler_t *resampler;
static void *resampler_audio_data;
static int16_t *guest_s16;
static float *audio_in_buffer_float;
static float *audio_out_buffer_float;
static int16_t *audio_out_buffer_s16;

/* Optional session totals at the libretro boundary. The frontend owns
 * device-buffer underrun reporting. */
static int count_delivery;
static uint64_t offered, accepted, batches, short_writes;

/* Idle output (audio_plugin.h): the DAC's level, as the resampler takes it,
 * which decays with a 3 ms time constant while idle. */
static enum audio_idle_mode idle_mode = AUDIO_IDLE_HOLD;
static float idle_held[2];
static float idle_decay;

/* A loaded state goes on with sound that has nothing to do with what was
 * heard last. The step between them would be a click, so what comes after the
 * load starts at the last level heard and moves to its own within LOAD_RAMP_MS.
 * The ramp then ends exactly: a frontend that loads a state every frame
 * (run-ahead) hears nothing of it in the next one. */
enum { LOAD_RAMP_MS = 5 };
static float heard[2];         /* the last level given to the resampler */
static float ramp_offset[2];
static size_t ramp_length, ramp_left;
static int ramp_pending;       /* a state was loaded, nothing played since */

void deinit_audio_libretro(void)
{
   if (resampler && resampler_audio_data)
   {
      if (count_delivery)
         fprintf(stderr, "audio-delivery batches=%llu offered=%llu accepted=%llu short=%llu\n",
            (unsigned long long)batches, (unsigned long long)offered,
            (unsigned long long)accepted, (unsigned long long)short_writes);
      resampler->free(resampler_audio_data);
      resampler = NULL;
      resampler_audio_data = NULL;
      free(guest_s16);
      free(audio_in_buffer_float);
      free(audio_out_buffer_float);
      free(audio_out_buffer_s16);
   }
}

static void set_idle_decay(void)
{
   idle_decay = (float)exp(-1.0 / (GameFreq * 0.003));
}

static void reset_levels(void)
{
   idle_held[0] = idle_held[1] = 0.0f;
   set_idle_decay();
   ramp_pending = 0;
   ramp_left    = 0;
}

void init_audio_libretro(unsigned max_audio_frames)
{
   count_delivery = getenv("PARALLEL_N64_AUDIO_TOTALS") != NULL;
   offered = accepted = batches = short_writes = 0;
   /* Most games play at 22 to 32 kHz, so the resampler's upper edge is well
    * inside hearing. The library's default is 2 dB down at three quarters of
    * the game's band and 10 dB at seven eighths, with images at -63 dB; this
    * level is flat there and 2 dB down, with images below a 16-bit step. */
   retro_resampler_realloc(&resampler_audio_data, &resampler, "sinc", RESAMPLER_QUALITY_HIGHER, 1.0);

   MAX_AUDIO_FRAMES = max_audio_frames;

   guest_s16              = malloc(2 * MAX_AUDIO_FRAMES * sizeof(int16_t));
   audio_in_buffer_float  = malloc(2 * MAX_AUDIO_FRAMES * sizeof(float));
   audio_out_buffer_float = malloc(2 * MAX_AUDIO_FRAMES * sizeof(float));
   audio_out_buffer_s16   = malloc(2 * MAX_AUDIO_FRAMES * sizeof(int16_t));

   convert_s16_to_float_init_simd();

   reset_levels();
   heard[0] = heard[1] = 0.0f;
}

/* The AI plays 16-bit samples whatever AI_BITRATE holds: the register only
 * sets the serial clock to the DAC. */
void set_audio_format_via_libretro(void* user_data,
      unsigned int frequency, unsigned int bits)
{
   (void)user_data;
   guest_stride = frequency > MAX_GUEST_RATE ? (frequency - 1) / MAX_GUEST_RATE + 1 : 1;
   frequency   /= guest_stride;
   GameFreq     = frequency > MIN_GUEST_RATE ? (int)frequency : MIN_GUEST_RATE;
   set_idle_decay();
   audio_record('R', (uint32_t)GameFreq, bits, NULL, 0);
}

/* The most guest frames one pass through the resampler takes. */
static size_t max_input_frames(void)
{
   const double ratio = (double)AUDIO_RATE / GameFreq;
   return (GameFreq > 44100) ? MAX_AUDIO_FRAMES : (size_t)(MAX_AUDIO_FRAMES / ratio - 1);
}

/* libretro-common's convert_float_to_s16 rounds whole vectors and truncates
 * what is left over, so a sample would depend on where its batch was cut. */
static void to_s16(int16_t *out, const float *in, size_t samples)
{
   size_t i;
   for (i = 0; i < samples; i++)
   {
      const float value = in[i] * 32768.0f;
      out[i] = (int16_t)(value >= 32767.0f ? 32767 : value <= -32768.0f ? -32768 : lrintf(value));
   }
}

static void apply_load_ramp(float *samples, size_t frames)
{
   size_t i;

   if (frames == 0)
      return;
   if (ramp_pending)
   {
      ramp_pending   = 0;
      ramp_offset[0] = heard[0] - samples[0];
      ramp_offset[1] = heard[1] - samples[1];
      ramp_length    = ramp_left = (size_t)GameFreq * LOAD_RAMP_MS / 1000;
   }
   for (i = 0; i < frames && ramp_left != 0; i++, ramp_left--)
   {
      const float share = (float)ramp_left / (float)ramp_length;
      samples[i * 2]     += ramp_offset[0] * share;
      samples[i * 2 + 1] += ramp_offset[1] * share;
   }
   heard[0] = samples[frames * 2 - 2];
   heard[1] = samples[frames * 2 - 1];
}

/* Resamples the `frames` guest frames in audio_in_buffer_float (at most
 * max_input_frames()) to 44.1 kHz and gives them to the frontend. */
static void resample_and_send(size_t frames)
{
   struct resampler_data data = {0};
   int16_t *out;

   apply_load_ramp(audio_in_buffer_float, frames);

   data.data_in      = audio_in_buffer_float;
   data.data_out     = audio_out_buffer_float;
   data.input_frames = frames;
   data.ratio        = (double)AUDIO_RATE / GameFreq;

   resampler->process(resampler_audio_data, &data);
   to_s16(audio_out_buffer_s16, audio_out_buffer_float, data.output_frames * 2);

   out                    = audio_out_buffer_s16;

   audio_record('O', (uint32_t)data.output_frames, 0, out, data.output_frames);
   if (count_delivery) { offered += data.output_frames; ++batches; }
   while (data.output_frames)
   {
      size_t ret          = audio_batch_cb(out, data.output_frames);
      /* A frontend that takes nothing would be asked for ever. */
      if (ret == 0 || ret > data.output_frames)
         break;
      if (count_delivery) { accepted += ret; short_writes += (ret < data.output_frames); }
      data.output_frames -= ret;
      out                += ret * 2;
   }
}

/* Plays `frames` stereo frames from RDRAM. A word holds the left sample in
 * its upper half and the right one in its lower half, whatever the host's
 * byte order. RDRAM is only read: a game may play a buffer again, or read it
 * back, and must find what it wrote. */
static void play_from_rdram(const uint32_t *words, size_t frames)
{
   frames /= guest_stride;
   while (frames)
   {
      const size_t chunk = frames < max_input_frames() ? frames : max_input_frames();
      size_t i;

      for (i = 0; i < chunk; i++)
      {
         const uint32_t word = words[i * guest_stride];
         guest_s16[i * 2]     = (int16_t)(word >> 16);
         guest_s16[i * 2 + 1] = (int16_t)word;
      }
      audio_record('G', (uint32_t)chunk, (uint32_t)((const uint8_t*)words - (const uint8_t*)g_dev.ri.rdram.dram),
            guest_s16, chunk);
      convert_s16_to_float(audio_in_buffer_float, guest_s16, chunk * 2, 1.0f);
      /* The level the DAC holds once this frame has played. */
      idle_held[0] = audio_in_buffer_float[chunk * 2 - 2];
      idle_held[1] = audio_in_buffer_float[chunk * 2 - 1];
      resample_and_send(chunk);
      words  += chunk * guest_stride;
      frames -= chunk;
   }
}

void audio_idle_set_mode(enum audio_idle_mode mode)
{
   idle_mode = mode;
}

void audio_state_loaded_libretro(void)
{
   reset_levels();
   ramp_pending = 1;
}

/* `frames` guest frames passed with no buffer playing. */
static void play_idle(size_t frames)
{
   if (idle_mode == AUDIO_IDLE_OFF)
      return;
   frames /= guest_stride;
   audio_record('I', (uint32_t)frames, 0, NULL, 0);
   if (idle_mode == AUDIO_IDLE_SILENCE)
      idle_held[0] = idle_held[1] = 0.0f;

   while (frames)
   {
      const size_t chunk = frames < max_input_frames() ? frames : max_input_frames();
      size_t i;

      for (i = 0; i < chunk; i++)
      {
         audio_in_buffer_float[i * 2]     = idle_held[0];
         audio_in_buffer_float[i * 2 + 1] = idle_held[1];
         idle_held[0] *= idle_decay;
         idle_held[1] *= idle_decay;
         /* Below the last bit of a 16-bit sample: zero, never a denormal. */
         if (fabsf(idle_held[0]) < 1e-7f)
            idle_held[0] = 0.0f;
         if (fabsf(idle_held[1]) < 1e-7f)
            idle_held[1] = 0.0f;
      }
      resample_and_send(chunk);
      frames -= chunk;
   }
}

/* `buffer` points into RDRAM and `size` is a whole number of stereo frames;
 * without a buffer they are idle time (ai_hand_over_played). */
void push_audio_samples_via_libretro(void* user_data, const void* buffer, size_t size)
{
   (void)user_data;
   if (!resampler)
      return;
   if (buffer)
      play_from_rdram((const uint32_t*)buffer, size / 4);
   else
      play_idle(size / 4);
}

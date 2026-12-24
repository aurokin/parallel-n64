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

#include <audio/conversion/float_to_s16.h>
#include <audio/conversion/s16_to_float.h>
#include <audio/audio_resampler.h>

extern retro_audio_sample_batch_t audio_batch_cb;

static unsigned MAX_AUDIO_FRAMES = 2048;

#define VI_INTR_TIME 500000

/* Read header for type definition */
static int GameFreq = 33600;
static unsigned CountsPerSecond;
static unsigned BytesPerSecond;
static unsigned CountsPerByte;

static const retro_resampler_t *resampler;
static void *resampler_audio_data;
static float *audio_in_buffer_float;
static float *audio_out_buffer_float;
static int16_t *audio_out_buffer_s16;

void (*audio_convert_s16_to_float_arm)(float *out,
      const int16_t *in, size_t samples, float gain);
void (*audio_convert_float_to_s16_arm)(int16_t *out,
      const float *in, size_t samples);

/* Optional session totals at the libretro boundary. The frontend owns
 * device-buffer underrun reporting. */
static int count_delivery;
static uint64_t offered, accepted, batches, short_writes;

/* Idle output (audio_plugin.h). owed: guest frames machine time has run
 * beyond those handed over, bounded to [-8 frames' worth, 1 s]; handed: guest
 * frames handed over since the last frame end; held: the DAC's level, as the
 * resampler takes it, which decays with a 3 ms time constant while idle. */
static enum audio_idle_mode idle_mode = AUDIO_IDLE_HOLD;
static double idle_owed;
static size_t idle_handed;
static float idle_held[2];
static float idle_decay;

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
      free(audio_in_buffer_float);
      free(audio_out_buffer_float);
      free(audio_out_buffer_s16);
   }
}

void init_audio_libretro(unsigned max_audio_frames)
{
   count_delivery = getenv("PARALLEL_N64_AUDIO_TOTALS") != NULL;
   offered = accepted = batches = short_writes = 0;
   retro_resampler_realloc(&resampler_audio_data, &resampler, "sinc", RESAMPLER_QUALITY_DONTCARE, 1.0);

   MAX_AUDIO_FRAMES = max_audio_frames;

   audio_in_buffer_float  = malloc(2 * MAX_AUDIO_FRAMES * sizeof(float));
   audio_out_buffer_float = malloc(2 * MAX_AUDIO_FRAMES * sizeof(float));
   audio_out_buffer_s16   = malloc(2 * MAX_AUDIO_FRAMES * sizeof(int16_t));

   convert_s16_to_float_init_simd();
   convert_float_to_s16_init_simd();

   audio_idle_reset_libretro();
}

static void set_idle_decay(void)
{
   idle_decay = (float)exp(-1.0 / (GameFreq * 0.003));
}

static void aiDacrateChanged(void *user_data, unsigned int frequency, unsigned int bits)
{
   GameFreq        = frequency;
   BytesPerSecond  = frequency * 4;
   CountsPerSecond = VI_INTR_TIME * 60 /* TODO/FIXME - dehardcode */;
   CountsPerByte   = CountsPerSecond / BytesPerSecond;
   set_idle_decay();
   audio_record('R', frequency, bits, NULL, 0);

#if 0
   printf("CountsPerByte: %d, GameFreq: %d\n", CountsPerByte, GameFreq);
#endif
}

/* A fully compliant implementation is not really possible with just the zilmar spec.
 * We assume bits == 16 (assumption compatible with audio-sdl plugin implementation)
 */
void set_audio_format_via_libretro(void* user_data,
      unsigned int frequency, unsigned int bits)
{
   struct ai_controller* ai = (struct ai_controller*)user_data;
   uint32_t saved_ai_dacrate = ai->regs[AI_DACRATE_REG];

   /* notify plugin of the new frequency (can't do the same for bits) */
   ai->regs[AI_DACRATE_REG] = ai->vi->clock / frequency - 1;

   aiDacrateChanged(user_data, frequency, bits);

   /* restore original registers values */
   ai->regs[AI_DACRATE_REG] = saved_ai_dacrate;
}

/* The most guest frames one pass through the resampler takes. */
static size_t max_input_frames(void)
{
   const double ratio = (double)AUDIO_RATE / GameFreq;
   return (GameFreq > 44100) ? MAX_AUDIO_FRAMES : (size_t)(MAX_AUDIO_FRAMES / ratio - 1);
}

/* Resamples the `frames` guest frames in audio_in_buffer_float (at most
 * max_input_frames()) to 44.1 kHz and gives them to the frontend. */
static void resample_and_send(size_t frames)
{
   struct resampler_data data = {0};
   int16_t *out;

   data.data_in      = audio_in_buffer_float;
   data.data_out     = audio_out_buffer_float;
   data.input_frames = frames;
   data.ratio        = (double)AUDIO_RATE / GameFreq;

   resampler->process(resampler_audio_data, &data);
   convert_float_to_s16(audio_out_buffer_s16, audio_out_buffer_float, data.output_frames * 2);

   out                    = audio_out_buffer_s16;

   audio_record('O', (uint32_t)data.output_frames, 0, out, data.output_frames);
   if (count_delivery) { offered += data.output_frames; ++batches; }
   while (data.output_frames)
   {
      size_t ret          = audio_batch_cb(out, data.output_frames);
      if (count_delivery) { accepted += ret; short_writes += (ret < data.output_frames); }
      data.output_frames -= ret;
      out                += ret * 2;
   }
}

static void aiLenChanged(void* user_data, const void* buffer, size_t size)
{
   uint32_t i;
   const int16_t *raw_data = (const int16_t*)buffer;
   size_t frames     = size / 4;
   uint8_t *p        = (uint8_t*)buffer;

   for (i = 0; i < size; i += 4)
   {
      p[i ] ^= p[i + 2];
      p[i + 2] ^= p[i ];
      p[i ] ^= p[i + 2];
      p[i + 1] ^= p[i + 3];
      p[i + 3] ^= p[i + 1];
      p[i + 1] ^= p[i + 3];
   }

   audio_record('G', (uint32_t)frames, (uint32_t)(p - (uint8_t*)g_dev.ri.rdram.dram), raw_data, frames);
   idle_handed += frames;
   while (frames)
   {
      const size_t chunk = frames < max_input_frames() ? frames : max_input_frames();

      convert_s16_to_float(audio_in_buffer_float, raw_data, chunk * 2, 1.0f);
      /* The level the DAC holds once this frame has played. */
      idle_held[0] = audio_in_buffer_float[chunk * 2 - 2];
      idle_held[1] = audio_in_buffer_float[chunk * 2 - 1];
      resample_and_send(chunk);
      raw_data += chunk * 2;
      frames   -= chunk;
   }
}

void audio_idle_set_mode(enum audio_idle_mode mode)
{
   if (mode != idle_mode)
      idle_owed = 0;
   idle_mode = mode;
}

void audio_idle_reset_libretro(void)
{
   idle_owed    = 0;
   idle_handed  = 0;
   idle_held[0] = idle_held[1] = 0.0f;
   set_idle_decay();
}

void audio_frame_end_libretro(double fps, int ai_busy)
{
   const double per_frame = GameFreq / fps;
   size_t frames;

   idle_owed  += per_frame - (double)idle_handed;
   idle_handed = 0;
   if (idle_owed > GameFreq)
      idle_owed = GameFreq;
   if (idle_owed < -8 * per_frame)
      idle_owed = -8 * per_frame;
   if (idle_mode == AUDIO_IDLE_OFF)
   {
      idle_owed = 0;
      return;
   }
   if (ai_busy || idle_owed < 1.0 || !resampler)
      return;

   frames = (size_t)idle_owed;
   if (frames > (size_t)(4 * per_frame))
      frames = (size_t)(4 * per_frame);
   idle_owed -= (double)frames;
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

/* Abuse core & audio plugin implementation details to obtain the desired effect. */
void push_audio_samples_via_libretro(void* user_data, const void* buffer, size_t size)
{
   struct ai_controller* ai = (struct ai_controller*)user_data;
   uint32_t saved_ai_length = ai->regs[AI_LEN_REG];
   uint32_t saved_ai_dram = ai->regs[AI_DRAM_ADDR_REG];

   /* notify plugin of new samples to play.
    * Exploit the fact that buffer points in ai->ri->rdram.dram to retrieve dram_addr_reg value */
   ai->regs[AI_DRAM_ADDR_REG] = (uint8_t*)buffer - (uint8_t*)g_dev.ri.rdram.dram;
   ai->regs[AI_LEN_REG] = size;

   aiLenChanged(user_data, buffer, size);

   /* restore original registers vlaues */
   ai->regs[AI_LEN_REG]       = saved_ai_length;
   ai->regs[AI_DRAM_ADDR_REG] = saved_ai_dram;
}

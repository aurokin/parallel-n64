/* * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * *
 *   Mupen64plus - ai_controller.c                                         *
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

#include "../ri/rdram_guard.h"
#include "ai_controller.h"

#include "api/audio_backend.h"
#include "main/device_time.h"
#include "memory/memory.h"
#include "r4300/interrupt.h"
#include "r4300/r4300_core.h"
#include "ri/ri_controller.h"
#include "vi/vi_controller.h"

#include <string.h>

enum
{
   AI_STATUS_BUSY = 0x40000000,
   AI_STATUS_FULL = 0x80000000,

   /* The bits a status read adds, and the registers' widths. */
   AI_STATUS_ENABLED = 0x02000000,
   AI_STATUS_ONES    = 0x01100000,
   AI_LENGTH_MASK    = 0x0003fff8,
   AI_DACRATE_MASK   = 0x00003fff
};

void init_ai(struct ai_controller* ai,
      void * user_data,
      void (*set_audio_format)(void*,unsigned int, unsigned int),
      void (*push_audio_samples)(void*,const void*,size_t),
      struct r4300_core* r4300,
      struct ri_controller *ri,
      struct vi_controller* vi,
      unsigned int fixed_audio_pos
      )
{
   ai->user_data          = user_data;
   ai->set_audio_format   = set_audio_format;
   ai->push_audio_samples = push_audio_samples;

   ai->r4300 = r4300;
   ai->ri    = ri;
   ai->vi    = vi;
   ai->fixed_audio_pos = fixed_audio_pos;
}


/* What is left of the buffer in progress at the current Count. */
static uint32_t get_remaining_dma_length(struct ai_controller* ai)
{
   uint64_t dma_length;
   unsigned int next_ai_event;
   unsigned int remaining_dma_duration;
   const uint32_t* cp0_regs;

   if (ai->fifo[0].duration == 0)
      return 0;

   /* With device time the buffer's duration and what is left of it are in
    * master units. */
   if (ai->device_time)
   {
      const mclock_t now = master_clock_now();
      mclock_t end;

      if (!scheduled_event_time(AI_INT, &end) || end <= now)
         return 0;
      dma_length = (uint64_t)(end - now) * ai->fifo[0].length / ai->fifo[0].duration;
      return dma_length & ~7;
   }

   next_ai_event          = get_event(AI_INT);

   if (next_ai_event == 0)
      return 0;

   cp0_regs = r4300_cp0_regs();
   /* Compare cycle deltas across CP0 COUNT wraparound. */
   if ((int)(cp0_regs[CP0_COUNT_REG] - next_ai_event) >= 0)
      return 0;

   remaining_dma_duration = next_ai_event - cp0_regs[CP0_COUNT_REG];

   dma_length = (uint64_t)remaining_dma_duration * ai->fifo[0].length / ai->fifo[0].duration;
   return dma_length & ~7;
}

/* Video clock cycles a stereo sample lasts: the register holds 14 bits, and
 * what a game writes above them must not reach a division. */
static unsigned int dac_period(const struct ai_controller* ai)
{
   return 1 + (ai->regs[AI_DACRATE_REG] & AI_DACRATE_MASK);
}

/* Counts in a second of sound: estimated from the VI, so that sound keeps pace
 * with the frames, unless the VI itself runs off the video clock. */
static unsigned int counts_per_second(const struct ai_controller* ai)
{
   return ai->vi->device_time ? (unsigned int)(MCLOCK_HZ / MCLOCK_PER_COUNT)
      : ai->vi->delay * ai->vi->expected_refresh_rate;
}

static unsigned int get_dma_duration(struct ai_controller* ai)
{
   unsigned int samples_per_sec = ai->vi->clock / dac_period(ai);
   unsigned int bytes_per_sample = 4; /* stereo, always 16 bits */
   unsigned int cpu_counts_per_sec = counts_per_second(ai);

   uint64_t bytes_per_sec = (uint64_t)bytes_per_sample * samples_per_sec;

   if (bytes_per_sec == 0)
      return 0;

   /* Scale before dividing so the per-byte rounding error is not amplified. */
   return (unsigned int)(((uint64_t)ai->regs[AI_LEN_REG] * cpu_counts_per_sec)
         / bytes_per_sec);
}

/* Tells the backend the sample rate and width AI_DACRATE and AI_BITRATE give. */
static void apply_format(struct ai_controller* ai)
{
   unsigned int frequency = dac_period(ai) == 1
      ? 44100 /* default sample rate */
      : ai->vi->clock / dac_period(ai);

   unsigned int bits      = (ai->regs[AI_BITRATE_REG] == 0)
      ? 16 /* default bit rate */
      : 1 + ai->regs[AI_BITRATE_REG];

   ai->set_audio_format(ai, frequency, bits);

   ai->samples_format_changed = 0;
}

void ai_format_after_load(struct ai_controller* ai)
{
   ai->idle_known = 0;   /* the clock is another one now */
   apply_format(ai);
}

/* Hands over the idle time since the last call. */
static void hand_over_idle(struct ai_controller* ai)
{
   const mclock_t now = master_clock_now();
   const uint64_t second = ai->device_time ? (uint64_t)MCLOCK_HZ
      : (uint64_t)counts_per_second(ai) * MCLOCK_PER_COUNT;

   /* Idle time is counted in the DAC's samples: the backend has to know their
    * rate, also before the first buffer and after a rate change. */
   if (ai->samples_format_changed)
      apply_format(ai);

   if (ai->idle_known && now > ai->idle_from && second != 0)
   {
      const unsigned int rate = dac_period(ai) == 1 ? 44100 : ai->vi->clock / dac_period(ai);
      uint64_t elapsed = (uint64_t)(now - ai->idle_from);
      uint64_t samples;

      /* A frame end comes every field; more than a second is no gap to fill. */
      if (elapsed > second)
         elapsed = second;
      samples = (elapsed * rate + ai->idle_fraction) / second;
      ai->idle_fraction = (elapsed * rate + ai->idle_fraction) % second;
      if (samples != 0)
         ai->push_audio_samples(&ai->backend, NULL, (size_t)samples * 4);
   }
   ai->idle_from  = now;
   ai->idle_known = 1;
}

/* Twisted Edge plays every buffer from the first one's address (rom_luts.c),
 * except with device time. */
static int fixed_address(const struct ai_controller* ai)
{
   return ai->fixed_audio_pos && !ai->device_time;
}

/* The buffer in fifo[0] starts to play. When the one before it ended on an
 * 8 KiB boundary, the carry out of the address counter's lower 13 bits only
 * arrives with this buffer's first sample and moves it 8 KiB on. libultra
 * knows: osAiSetNextBuffer programs such a buffer 8 KiB too low, so without
 * the carry it plays the wrong samples. A buffer without samples leaves the
 * carry waiting. A fixed address is not what libultra programmed, so it gets
 * no carry. */
static void take_carry(struct ai_controller* ai)
{
   if (!ai->carry || ai->fifo[0].length == 0 || fixed_address(ai))
      return;
   ai->fifo[0].address = (ai->fifo[0].address + 0x2000) & UINT32_C(0x00fffff8);
   ai->carry = 0;
}

/* The buffer in fifo[0] has played. */
static void leave_carry(struct ai_controller* ai)
{
   if (ai->fifo[0].length != 0)
      ai->carry = ((ai->fifo[0].address + ai->fifo[0].length) & 0x1fff) == 0;
}

static void do_dma(struct ai_controller* ai, const struct ai_dma* dma)
{
   take_carry(ai);

   /* lazy initialization of sample format */
   if (ai->samples_format_changed)
   {
      apply_format(ai);
      ai->last_read = 0;
   }

   ai->last_read = dma->length;

   /* schedule end of dma event */
   cp0_update_count();
   add_interrupt_event(AI_INT, dma->duration);
}

/* Device time: the AI as the DAC clocks it.
 *
 * Without the development switch (main/device_time.h) the AI keeps the main
 * line's times: a buffer lasts its length at a rate estimated from the VI
 * period, and the interrupt comes at the end of every buffer. The registers
 * and the address carry are the same either way.
 *
 * A buffer of N stereo samples lasts N x (DACRATE + 1) video clock cycles.
 * The interrupt is raised when a DMA starts: at the length write that finds
 * the AI idle, and when the buffer waiting behind the one in progress takes
 * over. Nothing is raised when the last buffer runs out. Back-to-back
 * buffers are timed from one another's ends and carry the fraction of a
 * master unit, so audio neither drifts nor depends on when the event was
 * handled. A zero-length DMA raises its interrupt and ends a sample later.
 * The longest buffer (65,534 samples at the slowest DAC rate, 22.1 s) is
 * inside what the body's 32-bit duration and the scheduler hold.
 *
 * Not modelled: AI_CONTROL's DMA enable holding a buffer back (the bit is
 * only reported in AI_STATUS), and a DACRATE change within a buffer. */
static void start_dma(struct ai_controller* ai, int from_idle)
{
   const uint64_t samples = ai->fifo[0].length / 4;
   const uint64_t cycles  = (samples != 0 ? samples : 1)
      * (uint64_t)dac_period(ai);
   uint64_t remainder;
   mclock_t duration;

   take_carry(ai);

   /* lazy initialization of sample format */
   if (ai->samples_format_changed)
      apply_format(ai);
   ai->last_read = ai->fifo[0].length;

   cp0_update_count();
   if (from_idle)
   {
      ai->dma_end   = master_clock_now();
      ai->remainder = 0;
   }
   remainder = ai->remainder;
   duration  = mclock_from_clock(cycles, ai->vi->clock, &remainder);
   ai->fifo[0].duration = (unsigned int)duration;
   ai->remainder = (unsigned int)remainder;
   ai->dma_end  += duration;

   /* An end already past (the event that ended the last buffer ran late and
    * this one is short) is due now. */
   schedule_event_at(AI_INT, ai->dma_end);
}

/* A length write with device time. */
static void set_length(struct ai_controller* ai)
{
   const uint32_t address = ai->regs[AI_DRAM_ADDR_REG] & UINT32_C(0x00fffff8);

   if (ai->regs[AI_STATUS_REG] & AI_STATUS_BUSY)
   {
      ai->fifo[1].address = address;
      ai->fifo[1].length  = ai->regs[AI_LEN_REG];
      ai->regs[AI_STATUS_REG] |= AI_STATUS_FULL;
   }
   else
   {
      ai->fifo[0].address = address;
      ai->fifo[0].length  = ai->regs[AI_LEN_REG];
      ai->regs[AI_STATUS_REG] |= AI_STATUS_BUSY;
      start_dma(ai, 1);
      signal_rcp_interrupt(ai->r4300, MI_INTR_AI);
   }
}

/* The DMA in progress has ended, with device time. */
static void end_dma(struct ai_controller* ai)
{
   if (ai->regs[AI_STATUS_REG] & AI_STATUS_FULL)
   {
      ai->fifo[0].address = ai->fifo[1].address;
      ai->fifo[0].length  = ai->fifo[1].length;
      ai->regs[AI_STATUS_REG] &= ~AI_STATUS_FULL;
      start_dma(ai, 0);
      raise_rcp_interrupt(ai->r4300, MI_INTR_AI);
   }
   else
   {
      ai->regs[AI_STATUS_REG] &= ~AI_STATUS_BUSY;
   }
}

/* Fill the next FIFO entry in the DMA engine. */
static void fifo_push(struct ai_controller* ai)
{
   unsigned int duration = get_dma_duration(ai);

   if (ai->regs[AI_STATUS_REG] & AI_STATUS_BUSY)
   {
      ai->fifo[1].address = ai->regs[AI_DRAM_ADDR_REG] & UINT32_C(0x00fffff8);
      ai->fifo[1].length = ai->regs[AI_LEN_REG];
      ai->fifo[1].duration = duration;
      ai->regs[AI_STATUS_REG] |= AI_STATUS_FULL;
   }
   else
   {
      /* If we're not DMA-ing already, start DMA engine. */
      ai->fifo[0].address = ai->regs[AI_DRAM_ADDR_REG] & UINT32_C(0x00fffff8);
      ai->fifo[0].length = ai->regs[AI_LEN_REG];
      ai->fifo[0].duration = duration;
      ai->regs[AI_STATUS_REG] |= AI_STATUS_BUSY;

      do_dma(ai, &ai->fifo[0]);
   }
}


static void fifo_pop(struct ai_controller* ai)
{
   if (ai->regs[AI_STATUS_REG] & AI_STATUS_FULL)
   {
      ai->fifo[0].address  = ai->fifo[1].address;
      ai->fifo[0].length   = ai->fifo[1].length;
      ai->fifo[0].duration = ai->fifo[1].duration;
      ai->regs[AI_STATUS_REG] &= ~AI_STATUS_FULL;

      do_dma(ai, &ai->fifo[0]);
   }
   else
   {
      ai->regs[AI_STATUS_REG] &= ~AI_STATUS_BUSY;
   }
}

/* Initializes the AI. */
void poweron_ai(struct ai_controller* ai)
{
    memset(ai->regs, 0, AI_REGS_COUNT*sizeof(uint32_t));
    memset(ai->fifo, 0, AI_DMA_FIFO_SIZE*sizeof(struct ai_dma));
    ai->dma_end = ai->remainder = ai->carry = 0;
    ai->idle_from = 0;
    ai->idle_fraction = 0;
    ai->idle_known = 0;
    /* The backend may still have the last session's rate. */
    ai->samples_format_changed = 1;
    ai->audio_pos = 0;
	  ai->last_read = 0;
}

/* Clamp at handover as FIFO values can also come from a savestate.
 * The backend takes whole stereo frames, so never pass a partial one. */
static void ai_push_span(struct ai_controller* ai, unsigned int diff, unsigned int length)
{
   size_t dram_size = ai->ri->rdram.dram_size;
   uint32_t start = ai->fifo[0].address & ~UINT32_C(7);

   if (start >= dram_size || diff > dram_size - start)
      return;
   if (length > dram_size - start - diff)
      length = (unsigned int)(dram_size - start - diff);
   length &= ~UINT32_C(3);
   if (length == 0)
      return;

   /* The backend swaps the samples in place, so this is a write as well. */
   rdram_guard_before_dma(start + diff, length);
   ai->push_audio_samples(&ai->backend,
         (unsigned char*)ai->ri->rdram.dram + start + diff, length);
}

/* Hands over the samples between what was handed over last and `remaining`. */
static void hand_over_to(struct ai_controller* ai, uint32_t remaining)
{
   if (remaining < ai->last_read)
      ai_push_span(ai, ai->fifo[0].length - ai->last_read, ai->last_read - remaining);
   ai->last_read = remaining;
}

void ai_hand_over_played(struct ai_controller* ai)
{
   uint32_t remaining;

   if (!(ai->regs[AI_STATUS_REG] & AI_STATUS_BUSY))
   {
      hand_over_idle(ai);
      return;
   }
   remaining = get_remaining_dma_length(ai);
   if (remaining < ai->last_read)
      hand_over_to(ai, remaining);
}

/* Reads a word from the AI MMIO register space. */
int read_ai_regs(void* opaque, uint32_t address, uint32_t* value)
{
    struct ai_controller* ai = (struct ai_controller*)opaque;
    uint32_t reg = AI_REG(address);

    if (reg == AI_STATUS_REG)
    {
       /* Bit 0 repeats full, two bits always read 1, and bit 25 is
        * AI_CONTROL's DMA enable. */
       *value = (ai->regs[AI_STATUS_REG] & (AI_STATUS_BUSY | AI_STATUS_FULL)) | AI_STATUS_ONES;
       if (ai->regs[AI_STATUS_REG] & AI_STATUS_FULL)
          *value |= 1;
       if (ai->regs[AI_CONTROL_REG] & 1)
          *value |= AI_STATUS_ENABLED;
    }
    /* The other registers are write-only and read as the length. */
    else if (reg < AI_REGS_COUNT)
    {
       cp0_update_count();
       *value = get_remaining_dma_length(ai);
       hand_over_to(ai, *value);
    }
    else
        *value = 0u;

    return 0;
}

/* Writes a word to the AI MMIO register space. */
int write_ai_regs(void* opaque, uint32_t address,
      uint32_t value, uint32_t mask)
{
   struct ai_controller* ai = (struct ai_controller*)opaque;
   uint32_t reg = AI_REG(address);

   switch (reg)
   {
      case AI_DRAM_ADDR_REG:
         ai->regs[AI_DRAM_ADDR_REG] = MASKED_WRITE(&ai->regs[AI_DRAM_ADDR_REG], value, mask);
         /* The per-game fixed position is the main line's. */
         if (fixed_address(ai))
	 {
             if (ai->audio_pos == 0)
                 ai->audio_pos = ai->regs[AI_DRAM_ADDR_REG];
             ai->regs[AI_DRAM_ADDR_REG] = ai->audio_pos;
         }
         return 0;
      case AI_LEN_REG:
         /* With both FIFO slots taken the write is dropped; queueing it
          * anyway replaced the buffer already waiting in the second slot. */
         if (ai->regs[AI_STATUS_REG] & AI_STATUS_FULL)
            return 0;
         ai->regs[AI_LEN_REG] = MASKED_WRITE(&ai->regs[AI_LEN_REG], value, mask) & AI_LENGTH_MASK;
         if (!(ai->regs[AI_STATUS_REG] & AI_STATUS_BUSY))
         {
            cp0_update_count();
            hand_over_idle(ai);
         }
         if (ai->device_time)
            set_length(ai);
         else
            fifo_push(ai);
         return 0;

      case AI_STATUS_REG:
         clear_rcp_interrupt(ai->r4300, MI_INTR_AI);
         return 0;
      case AI_BITRATE_REG:
      case AI_DACRATE_REG:
         /* lazy audio format setting */
         if ((ai->regs[reg]) != (value & mask))
            ai->samples_format_changed = 1;

         ai->regs[reg] = MASKED_WRITE(&ai->regs[reg], value, mask);
         return 0;
   }

   if (reg < AI_REGS_COUNT)
       ai->regs[reg] = MASKED_WRITE(&ai->regs[reg], value, mask);

   return 0;
}

void ai_end_of_dma_event(struct ai_controller* ai)
{
   if (ai->last_read != 0)
   {
      unsigned int diff = ai->fifo[0].length - ai->last_read;
      ai_push_span(ai, diff, ai->last_read);
      ai->last_read = 0;
   }
   leave_carry(ai);
   if (!(ai->regs[AI_STATUS_REG] & AI_STATUS_FULL))
   {
      ai->idle_from  = master_clock_now();
      ai->idle_known = 1;
   }

   if (ai->device_time)
   {
      end_dma(ai);
      return;
   }

   fifo_pop(ai);
   raise_rcp_interrupt(ai->r4300, MI_INTR_AI);
}

/* * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * *
 *   Mupen64plus - ai_controller.h                                         *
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

#ifndef M64P_AI_AI_CONTROLLER_H
#define M64P_AI_AI_CONTROLLER_H

#include "../api/m64p_types.h"
#include "../main/master_clock.h"

#include <stddef.h>
#include <stdint.h>

#ifndef AI_REG
#define AI_REG(a) ((a & 0xFFFF) >> 2)
#endif

struct r4300_core;
struct ri_controller;
struct vi_controller;

enum ai_registers
{
    AI_DRAM_ADDR_REG,
    AI_LEN_REG,
    AI_CONTROL_REG,
    AI_STATUS_REG,
    AI_DACRATE_REG,
    AI_BITRATE_REG,
    AI_REGS_COUNT
};

struct ai_dma
{
   uint32_t address;
   uint32_t length;
   unsigned int duration;
};

enum { AI_DMA_FIFO_SIZE = 2 };

struct ai_controller
{
   uint32_t regs[AI_REGS_COUNT];
   struct ai_dma fifo[AI_DMA_FIFO_SIZE];
   unsigned int samples_format_changed;

   struct m64p_audio_backend backend;

   /* external speaker output */
   void* user_data;
   void (*set_audio_format)(void*,unsigned int, unsigned int);
   void (*push_audio_samples)(void*,const void*,size_t);

   struct r4300_core* r4300;
   struct ri_controller* ri;
   struct vi_controller* vi;
   uint32_t fixed_audio_pos;
   uint32_t audio_pos;
   /* Bytes of the buffer in progress not handed to the backend yet. */
   uint32_t last_read;

   /* Output while no buffer plays, frontend-side only and not in a state:
    * machine time up to which it has been handed over (known: valid), and the
    * fraction of a sample carried, in 1/(master units a second). */
   mclock_t idle_from;
   uint64_t idle_fraction;
   unsigned int idle_known;

   /* Development switch (main/device_time.h): the rest is its state. */
   unsigned int device_time;
   /* Machine time the DMA in progress ends at, kept apart from its event
    * so that the next buffer starts where this one ends, not where the
    * event was handled. */
   mclock_t dma_end;
   /* Fraction of a master unit carried from one buffer's duration to the
    * next, in 1/video-clock units. */
   unsigned int remainder;
   /* The last buffer ended on an 8 KiB boundary: the next one starts 8 KiB
    * further on (take_carry). Used with and without device time. */
   unsigned int carry;
};


void init_ai(struct ai_controller* ai,
      void * user_data,
      void (*set_audio_format)(void*,unsigned int, unsigned int),
      void (*push_audio_samples)(void*,const void*,size_t),
      struct r4300_core* r4300,
      struct ri_controller *ri,
      struct vi_controller* vi,
      unsigned int fixed_audio_pos
      );

void poweron_ai(struct ai_controller* ai);

int read_ai_regs(void* opaque, uint32_t address, uint32_t* value);
int write_ai_regs(void* opaque, uint32_t address, uint32_t value, uint32_t mask);

void ai_end_of_dma_event(struct ai_controller* ai);

/* Hands the backend what the DAC has played since the last hand-over: samples
 * of the buffer in progress, or the time the AI has been idle. Called at every
 * frame end, so that sound leaves with the frame it was played in and not when
 * its buffer ends, and is read from RDRAM before a game that refills a buffer
 * behind the DAC gets to it.
 *
 * Idle time is a push_audio_samples call with a NULL buffer and the size its
 * samples would have. It comes between the buffers it lay between, so gaps are
 * heard where they were and the stream is as long as machine time. */
void ai_hand_over_played(struct ai_controller* ai);

/* Tells the backend the sample format of the loaded AI registers. The backend
 * keeps the rate it was last told, and the AI otherwise tells it only when a
 * DMA starts, so the rest of the buffer in progress would play at the rate
 * the run had before the load. */
void ai_format_after_load(struct ai_controller* ai);

#endif

/* * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * *
 *   Mupen64plus - emulate_speaker_via_audio_plugin.h                      *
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

#ifndef M64P_PLUGIN_EMULATE_SPEAKER_VIA_LIBRETRO_H
#define M64P_PLUGIN_EMULATE_SPEAKER_VIA_LIBRETRO_H

#include <stddef.h>

/* The one rate the frontend is told for the whole session; the DAC's output
 * is resampled to it (ADR-0028, amendment of 2026-12-16). */
enum { AUDIO_RATE = 44100 };

void init_audio_libretro(unsigned max_frames);
void deinit_audio_libretro(void);

/* What the frontend receives while the AI is idle (no buffer playing). */
enum audio_idle_mode
{
   AUDIO_IDLE_HOLD,     /* the DAC's last level, decaying to zero (default) */
   AUDIO_IDLE_SILENCE,  /* zeros */
   AUDIO_IDLE_OFF       /* nothing: the stream is shorter than machine time */
};
void audio_idle_set_mode(enum audio_idle_mode mode);
/* Ends a frame (one retro_run, `fps` of them a second). The AI hands over
 * samples only while a buffer plays, so a stream with idle gaps is shorter
 * than machine time. When the AI is idle at a frame's end, everything that
 * played has been handed over, and the frontend receives idle output for the
 * difference: machine time at the guest's rate less the frames handed over,
 * at most four frames' worth per call. Frontend-side only: it reads nothing
 * of the machine but its arguments and writes no machine state. */
void audio_frame_end_libretro(double fps, int ai_busy);
/* Forgets the idle bookkeeping and the held level (content load, state load). */
void audio_idle_reset_libretro(void);

#endif

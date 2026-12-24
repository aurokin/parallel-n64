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

/* What the frontend receives while the AI is idle (no buffer playing), for as
 * long as it is idle. */
enum audio_idle_mode
{
   AUDIO_IDLE_HOLD,     /* the DAC's last level, decaying to zero (default) */
   AUDIO_IDLE_SILENCE,  /* zeros */
   AUDIO_IDLE_OFF       /* nothing: the stream is shorter than machine time */
};
void audio_idle_set_mode(enum audio_idle_mode mode);
/* A state was loaded: what plays next starts from the last level heard. */
void audio_state_loaded_libretro(void);

#endif

/* * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * *
 *   Mupen64plus - savestates.h                                            *
 *   Mupen64Plus homepage: http://code.google.com/p/mupen64plus/           *
 *   Copyright (C) 2012 CasualJames                                        *
 *   Copyright (C) 2009 Olejl Tillin9                                      *
 *   Copyright (C) 2008 Richard42 Tillin9                                  *
 *   Copyright (C) 2002 Hacktarux                                          *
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

#ifndef __SAVESTAVES_H__
#define __SAVESTAVES_H__

typedef enum _savestates_job
{
    savestates_job_nothing,
    savestates_job_load,
    savestates_job_save
} savestates_job;

int savestates_load_m64p(const unsigned char *data, size_t size);
size_t savestates_get_m64p_size(void);
int savestates_save_m64p(unsigned char *data, size_t size);

/* Optional renderer state carried after the event queue in a tagged trailer
 * ("PRDP", version, parallel-RDP noise-seed counter). Set while ParaLLEl-RDP is
 * active; NULL writes no trailer. States without the trailer load unchanged. */
extern uint32_t (*savestate_rdp_noise_get)(void);
extern void (*savestate_rdp_noise_set)(uint32_t);

/* Optional "PRVI" chunk after "PRSP": ParaLLEl-RDP's VI scanout state (the
 * frame counter that seeds gamma-dither noise, and the blank-frame history),
 * SAVESTATE_VI_PAYLOAD bytes whose layout the renderer defines. Set while
 * ParaLLEl-RDP is active; NULL writes no chunk. On load, set receives the
 * payload, or NULL for a state without the chunk, which restores the values a
 * freshly started renderer has. */
#define SAVESTATE_VI_PAYLOAD 12u
extern void (*savestate_vi_state_get)(unsigned char *payload);
extern void (*savestate_vi_state_set)(const unsigned char *payload);


#endif /* __SAVESTAVES_H__ */

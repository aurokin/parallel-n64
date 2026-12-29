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

/* The padding word after the header and ten RDRAM registers is ignored
 * by the reader. Only same-instance replay buffers use it, after saving. */
#define SAVESTATE_REPLAY_TAG_OFFSET (8u + 4u + 32u + 10u * 4u)

/* Optional renderer state carried after the event queue in a tagged trailer
 * ("PRDP", version, parallel-RDP noise-seed counter). Set while ParaLLEl-RDP is
 * active; NULL writes no trailer. States without the trailer load unchanged. */
extern uint32_t (*savestate_rdp_noise_get)(void);
#define SAVESTATE_LIVE_RDP_PAYLOAD 5120u
/* Byte of the payload that is 1 when a renderer gave it, and else 0. */
#define SAVESTATE_LIVE_RDP_GIVEN 1020u
extern void (*savestate_live_rdp_get)(unsigned char *payload);
/* `loads` is the "PRTL" payload, or NULL when the state has none. */
extern void (*savestate_live_rdp_set)(const unsigned char *payload, const unsigned char *loads);
/* "PRTL": which texture loads TMEM came from. */
#define SAVESTATE_TEXTURE_LOADS_PAYLOAD 1280u
extern void (*savestate_texture_loads_get)(unsigned char *payload);
extern void (*savestate_rdp_noise_set)(uint32_t);

/* "PRPI" chunk, always written, after the event queue (and "PRDP") and
 * before "PRSP": the PI bus value of a CPU write to cartridge space still in
 * flight (PI_STATUS IO-busy without DMA-busy), 0 when none, little-endian.
 * The write's deadline is its PI_INT event in the queue. A state without the
 * chunk loads with no write in flight. */
#define SAVESTATE_PI_PAYLOAD 4u
#define SAVESTATE_PI_CHUNK_SIZE (12u + SAVESTATE_PI_PAYLOAD)

/* "PRSI" chunk, always written, after "PRPI": whether a DMA from the PIF is
 * in flight (its 64 bytes not yet in RDRAM) and whether PIF RAM holds a CIC
 * challenge's response. A state without the chunk loads with neither. */
#define SAVESTATE_SI_PAYLOAD 4u
#define SAVESTATE_SI_CHUNK_SIZE (12u + SAVESTATE_SI_PAYLOAD)

/* "PRVT" chunk, always written, after "PRSI": the VI raster's position (the
 * line, the machine time it began at, the carried fraction of a master
 * unit), the time of the next raster event, whether a field's end is still
 * owed to the frontend and the field's place in the leap pattern. ("PRVI" is
 * the renderer's.) A state without a raster starts a field at its pending VI
 * event. */
#define SAVESTATE_VI_TIMING_PAYLOAD 28u
#define SAVESTATE_VI_TIMING_CHUNK_SIZE (12u + SAVESTATE_VI_TIMING_PAYLOAD)

/* "PRAI" chunk, always written, after "PRVT": the AI's two buffer addresses,
 * the machine time the buffer in progress ends at, the carried fraction of
 * a master unit and the address carry owed to the next buffer. */
#define SAVESTATE_AI_PAYLOAD 24u
#define SAVESTATE_AI_CHUNK_SIZE (12u + SAVESTATE_AI_PAYLOAD)

/* "PRPL" chunk, always written, after "PRAI": a ROM load in progress with
 * device time (pi_controller.h's `load`), all 0 without one. A state without
 * the chunk has none: the cores before it moved a load's bytes when it was
 * requested. */
#define SAVESTATE_PI_LOAD_PAYLOAD 20u
#define SAVESTATE_PI_LOAD_CHUNK_SIZE (12u + SAVESTATE_PI_LOAD_PAYLOAD)

/* The device-state chunks written between "PRPI" and "PRSP". */
#define SAVESTATE_DEVICE_CHUNKS_SIZE \
   (SAVESTATE_SI_CHUNK_SIZE + SAVESTATE_VI_TIMING_CHUNK_SIZE + SAVESTATE_AI_CHUNK_SIZE + \
    SAVESTATE_PI_LOAD_CHUNK_SIZE)

/* "PRIQ" version 1, the last chunk of every state: the event queue section is
 * an exact checkpoint, the queue the saving run goes on with, and the one-byte
 * payload is its wrap phase (0 or 1). Cores before every engine wrote it
 * wrote 2 (queue the events again on load) for every engine but the former
 * x86-64 recompiler, and builds without that recompiler wrote no PRIQ; a load then
 * derives the phase from the queue (load_eventqueue_infos). */
#define SAVESTATE_IRQ_CHUNK_SIZE 13u

/* Optional "PRVI" chunk after "PRSP": ParaLLEl-RDP's VI scanout state (the
 * frame counter that seeds gamma-dither noise, and the blank-frame history),
 * SAVESTATE_VI_PAYLOAD bytes whose layout the renderer defines. Set while
 * ParaLLEl-RDP is active; NULL writes no chunk. On load, set receives the
 * payload, or NULL for a state without the chunk, which restores the values a
 * freshly started renderer has. */
#define SAVESTATE_VI_PAYLOAD 12u
extern void (*savestate_vi_state_get)(unsigned char *payload);
extern void (*savestate_vi_state_set)(const unsigned char *payload);

/* Called before a save writes RDRAM and before a load reads it: a renderer
 * with outstanding work finishes it, so the RDRAM a save writes holds every
 * write of the commands it has taken, and no write of them lands in loaded
 * RDRAM. Not called when only measuring a state. */
extern void (*savestate_renderer_sync)(void);

/* What a title's changed program needs (title_code.h). The first is called
 * with the copy of RDRAM a save has just written, not when only measuring;
 * the second once a load has filled RDRAM. */
extern void (*savestate_rdram_saved)(unsigned char *rdram);
extern void (*savestate_rdram_loaded)(void);

/* Optional "PRDC" chunk after "PRVI": the DP command ingest's pending partial
 * command (a command split across DPC_END writes), SAVESTATE_DP_INGEST_PAYLOAD
 * bytes whose layout the renderer defines. get returns 0 if it cannot describe
 * its state; the save then fails. set receives NULL for a state without it
 * (nothing pending). */
#define SAVESTATE_DP_INGEST_PAYLOAD 176u
extern int (*savestate_dp_ingest_get)(unsigned char *payload);
extern void (*savestate_dp_ingest_set)(const unsigned char *payload);

/* Optional "PRHR" chunk after "PRDC": RDRAM's hidden bits, two per 16-bit
 * halfword, four halfwords per byte, for the configured RDRAM (dram_size / 8
 * bytes). set receives NULL for a state without it (hidden RDRAM returns to
 * its power-on 3s), or the payload and its size. */
extern void (*savestate_hidden_rdram_get)(unsigned char *packed, size_t size);
/* The RDRAM size the configuration will give the device, set when content is
 * loaded (before main_init creates the device), so the size of a state is
 * known from then on. 0: use the device's. */
extern size_t savestate_rdram_size;
extern void (*savestate_hidden_rdram_set)(const unsigned char *packed, size_t size);

/* Optional "PRCT" chunk after "PRHR", before "PRIQ": the CPU cost model's
 * state (r4300/cpu_time_model.h), SAVESTATE_CPU_TIME_PAYLOAD bytes whose
 * layout the model defines. Set at content load while the CPU time switch is
 * on; NULL writes no chunk, so a state made with the switch off is what it
 * always was. set receives NULL for a state without the chunk (the model
 * then starts from its power-on state). */
#define SAVESTATE_CPU_TIME_PAYLOAD 4688u
extern void (*savestate_cpu_time_get)(unsigned char *payload);
extern void (*savestate_cpu_time_set)(const unsigned char *payload);

/* Optional "PRDD" chunk after "PRTP", before "PRIQ": the 64DD's registers and
 * its sector buffer, SAVESTATE_DD_PAYLOAD bytes whose layout the drive defines
 * (dd/dd_controller.c). Set at content load in a session with a disk; NULL
 * writes no chunk. set is not called for a state without it. */
#define SAVESTATE_DD_PAYLOAD 336u
extern void (*savestate_dd_get)(unsigned char *payload);
extern void (*savestate_dd_set)(const unsigned char *payload);

/* "PRAT" chunk, written only while the accurate-timing core option is on
 * (main/device_time.h), after "PRSP" and the time-slice chunks: the
 * device-time members the option adds, little-endian. Without the option
 * nothing is written, so those states are byte for byte what a core without
 * the option writes. A load compares the chunk with the running setting and
 * never changes the setting: on a mismatch it reports one line through
 * savestate_warning and goes on (or reports why it refuses). */
#define SAVESTATE_ACCURATE_PAYLOAD 4u
#define SAVESTATE_ACCURATE_CHUNK_SIZE (12u + SAVESTATE_ACCURATE_PAYLOAD)
/* The members the running option adds; 0 with the option off. Set with the
 * other machine-time flags (main/machine_time.h) before any state loads. */
extern uint32_t savestate_accurate_timing;
/* Called when a load's accurate-timing setting differs from the running one:
 * log is one line for the log, player a sentence to show on screen in the
 * option's own terms (NULL when both ran at N64 speed and only the timed
 * devices differ). Neither ends in a newline. NULL: not reported. */
extern void (*savestate_warning)(const char *log, const char *player);


#endif /* __SAVESTAVES_H__ */

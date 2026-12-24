/* * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * *
 *   Mupen64plus - vi_controller.h                                         *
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

#ifndef M64P_VI_VI_CONTROLLER_H
#define M64P_VI_VI_CONTROLLER_H

#include <stdint.h>

#include "api/m64p_types.h"
#include "main/master_clock.h"

#ifndef VI_REG
#define VI_REG(a) ((a & 0xFFFF) >> 2)
#endif

struct r4300_core;

enum vi_registers
{
    VI_STATUS_REG,
    VI_ORIGIN_REG,
    VI_WIDTH_REG,
    VI_V_INTR_REG,
    VI_CURRENT_REG,
    VI_BURST_REG,
    VI_V_SYNC_REG,
    VI_H_SYNC_REG,
    VI_LEAP_REG,
    VI_H_START_REG,
    VI_V_START_REG,
    VI_V_BURST_REG,
    VI_X_SCALE_REG,
    VI_Y_SCALE_REG,
    VI_REGS_COUNT
};

/* Where the raster is. Without device time only `field` is used. */
struct vi_raster
{
    unsigned int line;        /* line of the field, from 0 */
    unsigned int field;       /* VI_V_CURRENT bit 0 */
    unsigned int leap;        /* the field's place in the five-field leap pattern */
    mclock_t line_start;      /* machine time the line began at */
    unsigned int remainder;   /* fraction of a master unit carried, in 1/clock units */
};

struct vi_controller
{
    uint32_t regs[VI_REGS_COUNT];
    struct vi_raster raster;

    unsigned int clock;
    unsigned int expected_refresh_rate;

    /* The main line's field period and the Count of its next VI event;
     * unused with device time. */
    unsigned int delay;
    unsigned int next_vi;
    /* Device time: machine time of the next raster event. Zero until a
     * raster has been started. */
    mclock_t next_event;
    /* What vi_line_start() found last: a line and when the next one begins.
     * line_until is 0 for nothing, and set so by whatever changes the raster
     * or its registers. */
    mclock_t line_from, line_until;
    /* A field has ended and the frontend has not been given its frame. */
    unsigned int field_ended;
    /* Device time: lines of fields begun since the last field's end and cut
     * short because the VI was switched off and on (vi_set_raster_reg). */
    unsigned int cut_lines;

    /* A field has ended and its frame has not been presented yet: the game's
     * retrace handler is about to say what the next field shows (see
     * vi_frame_configured). */
    unsigned int frame_due;
    /* VI_ORIGIN has been written since that field ended. Not in the savestate:
     * a frame ends either after the VI_CTRL write that uses it up, or at the
     * field's end, which clears it. */
    unsigned int origin_written;
    /* A frame has been presented since the controllers were last polled for a
     * read at full speed (si_controller.c). Not machine state. */
    unsigned int poll_due;

    /* Development switch (main/device_time.h): the raster state machine. */
    unsigned int device_time;
    /* Development switch (PARALLEL_N64_PRESENT_AT_FIELD_END): present before
     * the game's retrace handler has run, to compare the two. */
    unsigned int present_at_field_end;

    struct r4300_core* r4300;
};

void init_vi(struct vi_controller* vi,
      unsigned int clock, unsigned int expected_refresh_rate,
      /* unsigned int count_per_scanline, unsigned int alternate_timing, */
      struct r4300_core* r4300);

unsigned int vi_clock_from_tv_standard(m64p_system_type tv_standard);
unsigned int vi_expected_refresh_rate_from_tv_standard(m64p_system_type tv_standard);

void poweron_vi(struct vi_controller* vi);

/* Count between the main line's VI interrupts at the current VI_V_SYNC. */
unsigned int vi_field_count(const struct vi_controller* vi);

/* After a state is loaded: if its event queue or its raster is so damaged that
 * no frame would end, drops the queue and starts a field, so that the frontend
 * gets control back whatever the state does to the game. */
void vi_ensure_frame_end(struct vi_controller* vi);

int read_vi_regs(void* opaque, uint32_t address, uint32_t* value);
int write_vi_regs(void* opaque, uint32_t address, uint32_t value, uint32_t mask);

/* The TV standard's field rate, as the video clock gives it. */
double vi_field_rate_from_tv_standard(m64p_system_type tv_standard);

/* The share of the RDRAM bus the VI's reads take at machine time `when`, not
 * before the raster's line, and until when that holds if no register changes.
 * Without device time there is no raster: the average over a field, always. */
#define VI_BUS_ALL 65536u
uint32_t vi_bus_share(const struct vi_controller* vi, mclock_t when, mclock_t* until);

/* When the raster line that machine time `when` falls in began, or -1 without
 * a raster. The CPU's bus asks at every cache miss, mostly in one line. */
mclock_t vi_line_start(struct vi_controller* vi, mclock_t when);

/* Starts the VI's events after power-on or a reset that emptied the queue. */
void vi_restart(struct vi_controller* vi);

/* How the shown picture has moved since power-on, for the log. A picture is new
 * when a field starts from another frame buffer: an interlaced game moves the
 * origin by a line or two between fields, which is less than NEW_PICTURE. A game
 * that draws into the buffer on screen has no new pictures by this measure. */
struct vi_pictures
{
    uint32_t origin;  /* VI_ORIGIN at the last field */
    uint32_t fields;  /* since power-on */
    uint32_t count;   /* new pictures */
    uint32_t last;    /* field of the last new picture */
    uint32_t longest; /* most fields from one new picture to the next */
};
extern struct vi_pictures vi_pictures;

/* Handles the VI event. Returns whether the frontend takes a frame now. */
int vi_vertical_interrupt_event(struct vi_controller* vi);

#endif

/* * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * *
 *   Mupen64plus - interrupt.h                                              *
 *   Mupen64Plus homepage: http://code.google.com/p/mupen64plus/           *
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

#ifndef M64P_R4300_INTERUPT_H
#define M64P_R4300_INTERUPT_H

#include <stdint.h>

void init_interrupt(void);

// set to avoid savestates/reset if state may be inconsistent
// (e.g. in the middle of an instruction)
extern int interrupt_unsafe_state;

/* The frontend gets control at a frame end (the VI) and may save or load a
 * state there, so the core never yields to it inside an instruction. A VI
 * taken by an interrupt check inside an instruction (interrupt_unsafe_state)
 * or inside a branch delay slot leaves the switch pending. An instruction that
 * may take such a check (MTC0, a store to MI_INTR_MASK) calls this when it has
 * finished: outside a delay slot the switch happens there; in a delay slot it
 * happens at the branch's own interrupt check, which ends the branch. */
void take_deferred_frame_end(void);

/* Drops a pending frame end left by an earlier run (power-on). */
void clear_deferred_frame_end(void);

void raise_maskable_interrupt(uint32_t cause);

void gen_interrupt(void);
void check_interrupt(void);

void translate_event_queue(unsigned int base);
void remove_event(int type);
void add_interrupt_event_count(int type, unsigned int count);
void add_unique_interrupt_event(int type, unsigned int delay);
void add_interrupt_event(int type, unsigned int delay);
unsigned int get_event(int type);
int has_interrupt_event(int type);
int get_next_event_type(void);

/* The queue holds at most this many events: add_interrupt_event_count drops
 * (and logs) one more. A saved queue is therefore at most
 * EVENT_QUEUE_CAPACITY (type, count) pairs and the terminator. */
#define EVENT_QUEUE_CAPACITY 16
#define EVENT_QUEUE_SAVE_SIZE (EVENT_QUEUE_CAPACITY * 8 + 4)

int save_eventqueue_infos(char *buf);
int interrupt_wrap_marker_serviced(void);
void load_eventqueue_infos(char *buf, int serviced);

#define VI_INT      0x001
#define COMPARE_INT 0x002
#define CHECK_INT   0x004
#define SI_INT      0x008
#define PI_INT      0x010
#define SPECIAL_INT 0x020
#define AI_INT      0x040
#define SP_INT      0x080
#define DP_INT      0x100
#define HW2_INT     0x200
#define NMI_INT     0x400
#define RSP_SLICE_INT 0x1000
#define CART_INT    0x800

#endif /* M64P_R4300_INTERUPT_H */

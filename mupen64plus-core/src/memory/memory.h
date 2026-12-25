/* * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * *
 *   Mupen64plus - memory.h                                                *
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

#ifndef M64P_MEMORY_MEMORY_H
#define M64P_MEMORY_MEMORY_H

#include <stdint.h>

#ifndef MASKED_WRITE
#define MASKED_WRITE(dst, value, mask) ((*(dst) & ~(mask)) | ((value) & (mask)))
#endif

#include "libretro_memory.h"

#define AI_STATUS_FIFO_FULL	0x80000000		/* Bit 31: full */
#define AI_STATUS_DMA_BUSY	   0x40000000		/* Bit 30: busy */

/* While the yield-loop probe traces a turn (r4300/idle_yield.h), every access
 * through these is reported to it before the handler runs. */
extern int idle_yield_tracing;
void idle_yield_trace_access(void (*handler)(void), unsigned size, int store);
#define IDLE_YIELD_TRACE(table, size, store) \
   (idle_yield_tracing ? idle_yield_trace_access(table[address >> 16], (size), (store)) : (void)0)

#define read_word_in_memory() (IDLE_YIELD_TRACE(readmem, 4, 0), readmem[address>>16]())
#define read_byte_in_memory() (IDLE_YIELD_TRACE(readmemb, 1, 0), readmemb[address>>16]())
#define read_hword_in_memory() (IDLE_YIELD_TRACE(readmemh, 2, 0), readmemh[address>>16]())
#define read_dword_in_memory() (IDLE_YIELD_TRACE(readmemd, 8, 0), readmemd[address>>16]())
#define write_word_in_memory() (IDLE_YIELD_TRACE(writemem, 4, 1), writemem[address>>16]())
#define write_byte_in_memory() (IDLE_YIELD_TRACE(writememb, 1, 1), writememb[address >>16]())
#define write_hword_in_memory() (IDLE_YIELD_TRACE(writememh, 2, 1), writememh[address >>16]())
#define write_dword_in_memory() (IDLE_YIELD_TRACE(writememd, 8, 1), writememd[address >>16]())

extern uint32_t address, cpu_word;
extern uint8_t cpu_byte;
extern uint16_t cpu_hword;
extern uint64_t cpu_dword, *rdword;

extern void (*readmem[0x10000])(void);
extern void (*readmemb[0x10000])(void);
extern void (*readmemh[0x10000])(void);
extern void (*readmemd[0x10000])(void);
extern void (*writemem[0x10000])(void);
extern void (*writememb[0x10000])(void);
extern void (*writememh[0x10000])(void);
extern void (*writememd[0x10000])(void);

#ifdef MSB_FIRST
#define sl(mot) mot
#define S8 0
#define S16 0
#define Sh16 0
#else
#define sl(mot) \
( \
((mot & 0x000000FF) << 24) | \
((mot & 0x0000FF00) <<  8) | \
((mot & 0x00FF0000) >>  8) | \
((mot & 0xFF000000) >> 24) \
)

#define S8 3
#define S16 2
#define Sh16 1
#endif

void poweron_memory(void);

void map_region(uint16_t region,
      int type,
 void (*read8)(void),
 void (*read16)(void),
 void (*read32)(void),
 void (*read64)(void),
 void (*write8)(void),
 void (*write16)(void),
 void (*write32)(void),
 void (*write64)(void));

/* XXX: cannot make them static because of dynarec + rdp fb */
void read_rdram(void);
void read_rdramb(void);
void read_rdramh(void);
void read_rdramd(void);
void write_rdram(void);
void write_rdramb(void);
void write_rdramh(void);
void write_rdramd(void);

/* The handlers of pages that translate through the TLB; the block JIT
 * recognises such pages by them. */
void read_nomem(void);
void read_nomemb(void);
void read_nomemh(void);
void read_nomemd(void);
void write_nomem(void);
void write_nomemb(void);
void write_nomemh(void);
void write_nomemd(void);

void read_rdramFB(void);
void read_rdramFBb(void);
void read_rdramFBh(void);
void read_rdramFBd(void);
void write_rdramFB(void);
void write_rdramFBb(void);
void write_rdramFBh(void);
void write_rdramFBd(void);

/* What a handler in the tables above reaches: plain RDRAM (read_rdram* and
 * write_rdram*), the MI registers, a TLB-mapped page (the handler translates
 * and dispatches again), or anything else (other devices, the frame-buffer
 * and RDRAM-guard wrappers, unmapped space). */
enum memory_handler_kind
{
   MEMORY_HANDLER_OTHER,
   MEMORY_HANDLER_RDRAM,
   MEMORY_HANDLER_MI,
   MEMORY_HANDLER_MAPPED
};
enum memory_handler_kind memory_handler_kind(void (*handler)(void));

/* For the block JIT: the wrappers the RDRAM guard installs, by access size
 * (byte, half, word, doubleword), and per 64 KiB bank (0..127) whether the
 * handlers they replaced are the plain RDRAM ones. */
struct memory_guard_wrappers
{
   void (*read[4])(void);
   void (*write[4])(void);
   const uint8_t *over_plain;
};
void memory_get_guard_wrappers(struct memory_guard_wrappers *wrappers);

/* Returns a pointer to a block of contiguous memory
 * Can access RDRAM, SP_DMEM, SP_IMEM and ROM, using TLB if necessary
 * Useful for getting fast access to a zone with executable code.
 * Never NULL: where nothing answers (past the end of RDRAM or of the
 * cartridge image, device registers) the words read 0, as a load's do, so a
 * program that jumps there runs NOPs. */
uint32_t *fast_mem_access(uint32_t address);

/* A page, and a delay slot after it. */
#define EMPTY_MEMORY_WORDS (0x1000 / 4 + 4)
extern uint32_t empty_memory[EMPTY_MEMORY_WORDS];

/* Whether `word`, from fast_mem_access, is one that no memory answered. An
 * engine checks for interrupts as it runs these: the way through empty memory
 * is up to 268 million NOPs long and has no branch, where the check otherwise
 * is, and the frontend gets control back only through the VI interrupt. */
static inline int is_empty_memory(const uint32_t *word)
{
   return (uintptr_t)word - (uintptr_t)empty_memory < sizeof(empty_memory);
}

/* The 1024 words of the page around `address`, which translates. They stay
 * valid until the next call: a page that the cartridge image ends in is a
 * copy, with zeroes after the image. */
const uint32_t *fetch_page(uint32_t address);

#ifdef DBG
void activate_memory_break_read(uint32_t address);
void deactivate_memory_break_read(uint32_t address);
void activate_memory_break_write(uint32_t address);
void deactivate_memory_break_write(uint32_t address);
int get_memory_type(uint32_t address);
#endif

#endif

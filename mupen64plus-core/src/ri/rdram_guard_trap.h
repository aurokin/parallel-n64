/* Test build only (make RDRAM_GUARD_TRAP=1; x86-64 Linux): finds every RDRAM
 * access that does not pass the RDRAM guard (ri/rdram_guard.h).
 *
 * RDRAM becomes shared memory mapped twice. The renderer and the GPU use the
 * second mapping. In the first, which everything else uses, pages with marks
 * lose their access rights, so the processor faults on each access there. The
 * fault handler looks up the exact doubleword: an access that conflicts with
 * a mark should have waited, which would have retired the mark, so it is a
 * violation and is reported with its code address. The instruction then runs
 * alone with the page open, and the page closes again.
 *
 * Reports go to the file PARALLEL_N64_RDRAM_TRAP_LOG names, or to stderr.
 * PARALLEL_N64_RDRAM_TRAP_BREAK=1 makes CPU stores and DMA writes skip the
 * guard, to show that a missed access is reported.
 *
 * PARALLEL_N64_RDRAM_TRAP_WRITES=1 instead checks the other side, that the
 * renderer writes only what it marked as output: each range of RDP commands
 * runs alone, and every doubleword it changed must lie in one of its marks.
 * =2 leaves the last 2 KiB off each mark, to show that a miss is reported. */
#ifndef M64P_RI_RDRAM_GUARD_TRAP_H
#define M64P_RI_RDRAM_GUARD_TRAP_H

#include <stdint.h>

/* Maps `rdram` twice, once per process; returns the renderer's mapping. */
void *rdram_guard_trap_install(void *rdram);
/* Page flags changed (rdram_guard_page). */
void rdram_guard_trap_page(unsigned page);
/* The next store to this address keeps the bytes it finds: it needs no wait. */
void rdram_guard_trap_allow_store(uint32_t address);
/* Nonzero for a doubleword with a mark (any, or output only). */
int rdram_guard_trap_conflict(uint32_t address, int store);
int rdram_guard_trap_broken(void);
/* Around one range of RDP commands, with no renderer work outstanding at
 * either end; may_write for each output mark in between. */
void rdram_guard_trap_begin_writes(void);
void rdram_guard_trap_may_write(uint32_t address, uint32_t length);
void rdram_guard_trap_end_writes(void);
int rdram_guard_trap_checks_writes(void);
/* Writes the totals line. */
void rdram_guard_trap_report(void);

#endif

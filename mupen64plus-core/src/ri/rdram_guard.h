/* RDRAM write ordering against RDP work in flight.
 *
 * The renderer accepts RDP commands on the emulation thread, inside the
 * DPC_END write that delivers them, but its worker thread and the host GPU
 * read (and write) RDRAM for those commands later, at a time that depends on
 * the host. Under the Count-budgeted RSP the CPU keeps running while that work
 * is outstanding, so an unordered RDRAM write can land before or after the
 * GPU's access and the emulated result would depend on host GPU timing.
 *
 * Invariant: an accepted RDP command accesses RDRAM as it was when the command
 * was accepted. The renderer marks every RDRAM byte a command may access
 * before handing it over (rdram_guard_mark). Until the renderer reports that
 * all accepted work has completed (rdram_guard_retire), any writer that would
 * change a marked doubleword first waits for that work (the drain callback)
 * and only then writes. A write that touches no marked doubleword does not
 * wait. A CPU store that leaves the bytes unchanged does not wait either, but
 * only in pages holding no RDP output (rdram_guard_mark_output): there the
 * current bytes depend on whether the GPU has written yet, so comparing them
 * would let host timing decide. Waiting never changes emulated state, only
 * when the host blocks, so the result is the same whether the GPU happened to
 * be early or late.
 *
 * Writers and how each reaches the check:
 *  - CPU stores, all three engines: a 64 KiB RDRAM bank holding any marked
 *    byte has its write handlers replaced (both kseg0 and kseg1 aliases), so
 *    the interpreters and TLB-mapped stores reach rdram_guard_before_cpu_store.
 *    The x86 recompiler's inline RDRAM store first compares the masked address
 *    with rdram_guard_fast_tag; while nothing is marked that is the plain
 *    RDRAM test it always made. Otherwise it consults rdram_guard_page and
 *    calls the bank handler only for a marked 4 KiB page.
 *  - PI, SI and SP (CPU-initiated) DMA, flash/SRAM reads and both RSPs' DMA
 *    call rdram_guard_before_dma with the destination span.
 *
 * All of this runs on the emulation thread. With nothing marked every hook
 * returns after one comparison. */
#ifndef M64P_RI_RDRAM_GUARD_H
#define M64P_RI_RDRAM_GUARD_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define RDRAM_GUARD_SIZE       0x800000u
#define RDRAM_GUARD_PAGE_SHIFT 12
#define RDRAM_GUARD_PAGES      (RDRAM_GUARD_SIZE >> RDRAM_GUARD_PAGE_SHIFT)
#define RDRAM_GUARD_BANKS      (RDRAM_GUARD_SIZE >> 16)
/* Value of rdram_guard_fast_tag while nothing is marked: the result of
 * (address & 0xDF800000) for a kseg0/kseg1 RDRAM address. Any other value
 * makes that comparison fail for every address. */
#define RDRAM_GUARD_IDLE_TAG   0x80000000u

/* Read by recompiled stores: nonzero for a page with marks
 * (RDRAM_GUARD_PAGE_INPUT, plus RDRAM_GUARD_PAGE_OUTPUT if any is output). */
#define RDRAM_GUARD_PAGE_INPUT  1u
#define RDRAM_GUARD_PAGE_OUTPUT 2u
extern uint32_t rdram_guard_fast_tag;
extern uint8_t rdram_guard_page[RDRAM_GUARD_PAGES];
/* Nonzero while marks are accepted (rdram_guard_set_enabled). */
extern int rdram_guard_on;

/* Routes CPU stores to a bank (0..127) through the guarded handlers or back.
 * The memory map installs this; standalone tests may install their own. */
typedef void (*rdram_guard_bank_router)(unsigned bank, int guarded);
void rdram_guard_set_bank_router(rdram_guard_bank_router router);

/* RDRAM contents, to tell whether a CPU store changes a marked byte. */
void rdram_guard_set_memory(const uint32_t *dram);

/* `drain` must return only once every command handed to the renderer has
 * finished accessing RDRAM. NULL means nothing can be in flight. */
void rdram_guard_set_drain(void (*drain)(void));

/* Marking does nothing while disabled. Disabling retires any marks. */
void rdram_guard_set_enabled(int enabled);

/* Physical span the next accepted command may read. Wraps at 8 MiB, the
 * span the renderer addresses. A length of 8 MiB or more marks everything. */
void rdram_guard_mark(uint32_t address, uint32_t length);

/* As rdram_guard_mark, for a span the command may also write (colour and
 * depth images). Every CPU store to a page holding such a span waits. */
void rdram_guard_mark_output(uint32_t address, uint32_t length);

/* All accepted work has completed: forget every mark. */
void rdram_guard_retire(void);

/* Waits for accepted work if anything is marked, then retires. */
void rdram_guard_drain(void);

/* Incremented by every retire, so a client can tell its marks are gone. */
uint32_t rdram_guard_generation(void);

/* Nonzero when [address, address + length) overlaps a marked doubleword. */
int rdram_guard_overlaps(uint32_t address, uint32_t length);

/* A DMA is about to write [address, address + length) (physical, wrapping
 * at 8 MiB): waits first if the span overlaps a mark. */
void rdram_guard_before_dma(uint32_t address, uint32_t length);

/* A CPU store of `size` bytes (1, 2, 4 or 8) at physical `address` whose new
 * big-endian value is `value`: waits first if it changes a marked byte. */
void rdram_guard_before_cpu_store(uint32_t address, unsigned size, uint64_t value);

/* Called after the renderer has accepted a DPC range. Where recompiled CPU
 * stores cannot be routed (the ARM recompilers), it waits for the work just
 * accepted instead, so the invariant still holds. */
void rdram_guard_end_ingest(void);

/* Statistics for tests and diagnostics. */
struct rdram_guard_stats
{
   uint64_t marks;
   uint64_t drains;
   uint64_t retires;
   uint64_t cpu_checks; /* CPU stores that reached a guarded bank handler */
   uint64_t dma_checks; /* DMA writes made while something was marked */
};
void rdram_guard_get_stats(struct rdram_guard_stats *stats);

static inline int rdram_guard_pending(void)
{
   return rdram_guard_fast_tag != RDRAM_GUARD_IDLE_TAG;
}

static inline int rdram_guard_enabled(void)
{
   return rdram_guard_on;
}

#ifdef __cplusplus
}
#endif

#endif

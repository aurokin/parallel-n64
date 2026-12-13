/* RDRAM ordering against RDP work in flight.
 *
 * The renderer accepts RDP commands on the emulation thread, inside the
 * DPC_END write that delivers them, but its worker thread and the host GPU
 * read and write RDRAM for those commands later, at a time that depends on
 * the host. Under the Count-budgeted RSP the CPU keeps running while that work
 * is outstanding between SyncFulls, so any unordered access could land before
 * or after the GPU's and the emulated result would depend on host timing.
 *
 * Invariant: an accepted RDP command runs at the moment it is accepted, as far
 * as anything emulated can tell. Before handing a command over, the renderer
 * marks the RDRAM it may read (rdram_guard_mark) and the RDRAM it may also
 * write (rdram_guard_mark_output). Until the work is known to be complete:
 *  - a writer that would change a marked doubleword first waits for it, so the
 *    RDP read the bytes as of acceptance and its own writes land first;
 *  - a reader of an output doubleword first waits for it, so it sees the RDP's
 *    result.
 * A CPU store that leaves the bytes unchanged skips the wait, but only in
 * pages without output marks: there the current bytes could still change
 * under the comparison. Waiting changes only when the host blocks, never what
 * is read or written, so the outcome is the same whether the GPU ran early or
 * late.
 *
 * Marks live in two sets. The open set collects marks since the last
 * SyncFull. At SyncFull the renderer integration raises the DP interrupt
 * without waiting and closes the open set under the renderer timeline value
 * that covers it (rdram_guard_close_epoch). An access that conflicts only
 * with the closed set waits for that value unless it has been reached, then
 * retires the set; one that conflicts with the open set waits for
 * everything (the renderer's drain). Closing a set while the previous one is
 * outstanding first completes the previous one, so the CPU runs at most one
 * SyncFull ahead of the GPU. Nothing polls the GPU otherwise.
 *
 * Who reaches the checks:
 *  - CPU stores and loads, all three engines: a 64 KiB bank holding a mark
 *    (any mark for stores, an output mark for loads) has its kseg0/kseg1
 *    handlers wrapped, which interpreters, TLB-mapped accesses and the
 *    recompiler's slow path call. The x86 recompiler's inline access first
 *    compares the masked address with rdram_guard_fast_tag (stores) or
 *    rdram_guard_read_tag (loads): while nothing relevant is marked that is
 *    the plain RDRAM test it always made. Otherwise it consults
 *    rdram_guard_page / rdram_guard_read_page and calls the handler only for
 *    a marked 4 KiB page. Loads, and 32-bit x86 stores, mask with
 *    RDRAM_GUARD_SEGMENT_MASK. x86-64 stores mask with rdram_store_mask, the
 *    MI repeat mode gate (mi_repeat_mode_changed). It is
 *    RDRAM_GUARD_REPEAT_SEGMENT_MASK while repeat mode is set, so bit 29
 *    survives and a kseg1 store fails both compares and reaches its handler.
 *    Whatever a tag holds while busy must have a bit outside every mask.
 *  - MI repeat mode: the handler fills up to 128 bytes and orders the fill
 *    as a DMA write (write_rdram_repeat).
 *  - DMA: rdram_guard_before_dma (writes) and rdram_guard_before_dma_read
 *    (reads) for PI, SI, AI, CPU-started SP DMA, both RSPs, cheats.
 *  - The frontend: once it holds the RDRAM pointer, the core drains at every
 *    return to it; savestates complete outstanding work themselves.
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
/* Address masks of the x86 recompiler's inline RDRAM tests, each used with
 * up to RDRAM_GUARD_ALIGN_MASK alignment bits. The plain mask drops bit 29,
 * so kseg0 and kseg1 RDRAM both mask to 0x80000000. The repeat mask keeps it,
 * so a kseg1 store masks to 0xA0000000. */
#define RDRAM_GUARD_SEGMENT_MASK        0xDF800000u
#define RDRAM_GUARD_REPEAT_SEGMENT_MASK 0xFF800000u
#define RDRAM_GUARD_ALIGN_MASK          7u
/* Value of the tags while nothing relevant is marked: the result of
 * (address & RDRAM_GUARD_SEGMENT_MASK) for a kseg0/kseg1 RDRAM address. A
 * busy tag must have a bit outside every mask, so that no address, kuseg ones
 * included, can match it (rdram_guard.c checks its own at compile time). */
#define RDRAM_GUARD_IDLE_TAG   0x80000000u

/* Page flags: rdram_guard_page holds INPUT (any mark) and OUTPUT bits;
 * rdram_guard_read_page is nonzero for pages holding an output mark. */
#define RDRAM_GUARD_PAGE_INPUT  1u
#define RDRAM_GUARD_PAGE_OUTPUT 2u
extern uint32_t rdram_guard_fast_tag;   /* stores: idle unless anything is marked */
extern uint32_t rdram_guard_read_tag;   /* loads: idle unless output is marked */
extern uint8_t rdram_guard_page[RDRAM_GUARD_PAGES];
extern uint8_t rdram_guard_read_page[RDRAM_GUARD_PAGES];
/* Nonzero while marks are accepted (rdram_guard_set_enabled). */
extern int rdram_guard_on;

/* Routes CPU accesses to a bank (0..127) through the guarded handlers or
 * back: stores when `loads` is 0, loads when it is 1. The memory map installs
 * this; standalone tests may install their own. */
typedef void (*rdram_guard_bank_router)(unsigned bank, int loads, int guarded);
void rdram_guard_set_bank_router(rdram_guard_bank_router router);

/* RDRAM contents, to tell whether a CPU store changes a marked byte. */
void rdram_guard_set_memory(const uint32_t *dram);

/* The renderer's completion interface. `drain` returns once every accepted
 * command has finished accessing RDRAM; `reached` tells, without blocking,
 * whether work up to a timeline value has; `wait` blocks until it has.
 * NULL means nothing can be in flight. */
struct rdram_guard_renderer
{
   void (*drain)(void);
   int (*reached)(uint64_t timeline);
   void (*wait)(uint64_t timeline);
};
void rdram_guard_set_renderer(const struct rdram_guard_renderer *renderer);

/* Marking does nothing while disabled. Disabling drains; enabling starts a
 * new session's statistics. */
void rdram_guard_set_enabled(int enabled);

/* Physical span the next accepted command may read. Wraps at 8 MiB, the span
 * the renderer addresses. A length of 8 MiB or more marks everything. */
void rdram_guard_mark(uint32_t address, uint32_t length);

/* As rdram_guard_mark, for a span the command may also write. */
void rdram_guard_mark_output(uint32_t address, uint32_t length);

/* SyncFull: everything accepted so far completes at `timeline`. Closes the
 * open set without waiting (completing an older closed set first). */
void rdram_guard_close_epoch(uint64_t timeline);

/* All accepted work has completed: forget every mark. */
void rdram_guard_retire(void);

/* Why the CPU waited for the renderer, for the statistics. */
enum rdram_guard_cause
{
   RDRAM_GUARD_CAUSE_INPUT_WRITE,  /* a write into RDP input */
   RDRAM_GUARD_CAUSE_OUTPUT_WRITE, /* a write into RDP output */
   RDRAM_GUARD_CAUSE_OUTPUT_READ,  /* a read of RDP output */
   RDRAM_GUARD_CAUSE_EPOCH_LIMIT,  /* SyncFull with the previous set outstanding */
   RDRAM_GUARD_CAUSE_FRONTEND,     /* return to a frontend holding RDRAM */
   RDRAM_GUARD_CAUSE_OTHER,        /* savestate, teardown, ARM ingest, ... */
   RDRAM_GUARD_CAUSES
};

/* Waits for accepted work if anything is marked, then retires. */
void rdram_guard_drain(void);
void rdram_guard_drain_for(enum rdram_guard_cause cause);

/* Incremented whenever the open set is closed or retired, so a client knows
 * to mark again what it marked once per set. */
uint32_t rdram_guard_generation(void);

/* Nonzero when [address, address + length) overlaps a mark (any, or output
 * only). */
int rdram_guard_overlaps(uint32_t address, uint32_t length);
int rdram_guard_overlaps_output(uint32_t address, uint32_t length);

/* A DMA (or other direct access) is about to write / read
 * [address, address + length), physical, wrapping at 8 MiB. */
void rdram_guard_before_dma(uint32_t address, uint32_t length);
void rdram_guard_before_dma_read(uint32_t address, uint32_t length);

/* A CPU store of `size` bytes (1, 2, 4 or 8) at physical `address` whose new
 * big-endian value is `value`; a CPU load of `size` bytes. */
void rdram_guard_before_cpu_store(uint32_t address, unsigned size, uint64_t value);
void rdram_guard_before_cpu_load(uint32_t address, unsigned size);

/* Called after the renderer has accepted a DPC range. Where recompiled CPU
 * accesses cannot be routed (the ARM recompilers), it waits for all accepted
 * work instead, so the invariant still holds. */
void rdram_guard_end_ingest(void);

/* For differential tests: with `on`, every bank's CPU loads and stores go
 * through the guarded handlers and every page fails the recompiler's inline
 * test, while nothing is marked. Every RDRAM access then takes its slow path
 * and finds nothing to wait for, so results must equal an unguarded run. Call
 * right after the memory map is built and while nothing is marked; it does
 * not survive a map rebuild. */
void rdram_guard_route_all(int on);

/* Statistics for tests and diagnostics. */
struct rdram_guard_stats
{
   uint64_t marks;
   uint64_t drains;       /* waits for all accepted work */
   uint64_t epoch_waits;  /* waits for a closed set only */
   uint64_t retires;
   uint64_t cpu_checks;   /* CPU stores and loads that reached a guarded handler */
   uint64_t dma_checks;   /* DMA accesses made while something was marked */
   uint64_t waits[RDRAM_GUARD_CAUSES]; /* drains and epoch waits that blocked, by cause */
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

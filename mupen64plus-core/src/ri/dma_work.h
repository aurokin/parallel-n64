/* A bound on the RDRAM a program can have copied in one field.
 *
 * At full speed a DMA is done at once, inside the store that starts it, and
 * the store costs the program one instruction. A loop of such stores can ask
 * for hundreds of gigabytes in one field (the SP moves up to 1 MiB for one
 * store, the PI up to 16 MiB), and the frontend would wait minutes for its
 * frame. A console's RDRAM moves less than 10 MiB in a field, so transfers
 * past 64 MiB are refused until the next one: the SP's as if a later request
 * had replaced them in its queue, the PI's as if it were busy. Not saved in
 * states: only a program that is out of control gets here. */
#ifndef M64P_RI_DMA_WORK_H
#define M64P_RI_DMA_WORK_H

#include <stdint.h>

#include "main/master_clock.h"
#include "ri_controller.h"

enum
{
    DMA_WORK_PER_FIELD = 64 << 20,
    /* What a row costs beside its bytes: checks for changed code and for the
     * renderer's reads. */
    DMA_WORK_PER_ROW   = 64
};

/* Whether `rows` rows of `length` bytes may still be copied in this field. */
static inline int dma_work_take(struct ri_controller *ri, uint32_t length, uint32_t rows)
{
    const uint32_t work = (length + DMA_WORK_PER_ROW) * rows;
    if (work > DMA_WORK_PER_FIELD - ri->dma_work)
    {
        ri->dma_refused = 1;
        return 0;
    }
    ri->dma_work += work;
    return 1;
}

/* At each VI event, `now` on the master clock. A program can set the VI to
 * fields of a few lines, so half a sixtieth of a second must have passed too;
 * a loaded state may turn the clock back. Returns whether a transfer was
 * refused since the last time. */
static inline int dma_work_renew(struct ri_controller *ri, mclock_t now)
{
    const mclock_t passed = now - ri->dma_since;
    const int refused     = ri->dma_refused;
    if (passed >= 0 && passed < MCLOCK_HZ / 120)
        return 0;
    ri->dma_since   = now;
    ri->dma_work    = 0;
    ri->dma_refused = 0;
    return refused;
}

#endif

#ifndef M64P_RI_SAFE_RDRAM_H
#define M64P_RI_SAFE_RDRAM_H

#include <stdint.h>
#include "../r4300/r4300_core.h"

/* Match the 26-bit bus decode used below, including a DMA crossing
 * the end of the bus window. Only the first 8 MiB has backing bytes. */
static inline void invalidate_rdram_dma(uint32_t address, size_t size)
{
    address &= 0x3ffffffu;
    while (size) {
        size_t span = 0x4000000u - address;
        if (span > size)
            span = size;
        if (address < 0x800000u) {
            size_t available = 0x800000u - address;
            invalidate_r4300_physical_range(address, span < available ? span : available);
        }
        size -= span;
        address = 0;
    }
}

static inline uint8_t rdram_safe_read_byte(const void *rdram, uint32_t addr)
{
    addr &= 0x3ffffffu;
    return (addr < 0x800000u) ? ((const uint8_t*)rdram)[addr] : 0;
}

static inline void rdram_safe_write_byte(void *rdram, uint32_t addr, uint8_t value)
{
    addr &= 0x3ffffffu;
    if (addr < 0x800000u)
        ((uint8_t*)rdram)[addr] = value;
}

static inline uint32_t rdram_safe_read_word(const void *rdram, uint32_t addr)
{
    addr = (addr & 0x3ffffffu) >> 2;
    return (addr < 0x200000u) ? ((const uint32_t*)rdram)[addr] : 0u;
}

static inline void rdram_safe_write_word(void *rdram, uint32_t addr, uint32_t value)
{
    addr = (addr & 0x3ffffffu) >> 2;
    if (addr < 0x200000u)
        ((uint32_t*)rdram)[addr] = value;
}

static inline void rdram_safe_masked_write_word(void *rdram, uint32_t addr, uint32_t value, uint32_t mask)
{
    addr = (addr & 0x3ffffffu) >> 2;
    if (addr >= 0x200000u) return;
    uint32_t *word = &((uint32_t*)rdram)[addr];
    *word = (*word & ~mask) | (value & mask);
}

#endif

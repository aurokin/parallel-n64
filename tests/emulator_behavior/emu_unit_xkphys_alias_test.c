/* A data access whose full 64-bit address is in xkphys (64-bit kernel mode,
 * bits 63:62 = 10, bits 58:32 clear) is unmapped on the VR4300 (n64-systemtest
 * tlb64 "Loads from 64 bit address (0x90/0x98...)"). The core forms data
 * addresses from the low 32 bits, so the access reaches the TLB lookup as an
 * unmapped kuseg address; the lookup serves it through the kseg1 (uncached
 * attribute) or kseg0 alias instead of raising a TLB miss. Anything else
 * still misses. */
#include "r4300/tlb.h"
#include "main/rom.h"
#include "r4300/cp0_private.h"
#include "r4300/r4300.h"
#include "r4300/recomp.h"
#undef NDEBUG
#include <assert.h>
#include <stdint.h>
#include <string.h>

struct precomp_instr *PC;
unsigned int r4300emu = CORE_PURE_INTERPRETER;
m64p_rom_header ROM_HEADER;
static int64_t gpr[32];
static uint32_t code_word;
static unsigned refills;
int64_t *r4300_regs(void) { return gpr; }
uint32_t *fast_mem_access(uint32_t address) { assert(address == 0x80001000); return &code_word; }
void TLB_refill_exception(uint32_t address, int w) { (void)address; (void)w; ++refills; }

static struct precomp_instr next;
static struct r4300_core core;

/* op rt=4, base=3, offset; PC already points at the following instruction. */
static uint32_t translate(uint32_t op, uint64_t base, int16_t offset, int w)
{
    code_word = (op << 26) | (3u << 21) | (4u << 16) | (uint16_t)offset;
    gpr[3] = (int64_t)base;
    return virtual_to_physical_address(&core, (uint32_t)(base + (uint64_t)(int64_t)offset), w);
}

int main(void)
{
    next.addr = 0x80001004;
    PC = &next;
    poweron_tlb();
    g_cp0_regs[CP0_STATUS_REG] = CP0_STATUS_KX;

    /* LW and LD from the uncached and cached xkphys windows. */
    assert(translate(0x23, UINT64_C(0x9000000000212e40), 0, 0) == 0xa0212e40);
    assert(translate(0x37, UINT64_C(0x9800000000212e40), 8, 0) == 0x80212e48);
    /* SW is served the same way. */
    assert(translate(0x2b, UINT64_C(0x9000000000212e40), 4, 1) == 0xa0212e44);
    assert(refills == 0);

    /* Not xkphys, or not servable: still a TLB miss. */
    assert(translate(0x23, UINT64_C(0x0000000000212e40), 0, 0) == 0);           /* kuseg */
    assert(translate(0x23, UINT64_C(0x9000000100212e40), 0, 0) == 0);           /* bits 58:32 set */
    assert(translate(0x23, UINT64_C(0x900000007ffffff8), 0, 0) == 0);           /* beyond kseg1 reach */
    g_cp0_regs[CP0_STATUS_REG] = 0;
    assert(translate(0x23, UINT64_C(0x9000000000212e40), 0, 0) == 0);           /* 32-bit kernel mode */
    g_cp0_regs[CP0_STATUS_REG] = CP0_STATUS_KX;
    code_word = 0;                                                              /* not a load or store */
    gpr[3] = (int64_t)UINT64_C(0x9000000000212e40);
    assert(virtual_to_physical_address(&core, 0x00212e40, 0) == 0);
    assert(refills == 5);
    return 0;
}

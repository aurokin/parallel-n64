/* A valid TLB entry whose physical address is 0x20000000 or higher must not
 * fault, though no device of this core answers there. libultra's osInitialize
 * makes one (entry 31: 0xC0000000 -> physical 0x80000000, the development
 * board's debugger port) and osSyncPrintf stores through it. On a retail
 * console that write is ignored; Elmo's Number Journey relies on this, and
 * its main thread died of a TLB miss here instead. */
#include "r4300/tlb.h"
#include "main/rom.h"
#include "r4300/cp0_private.h"
#include "r4300/r4300.h"
#include "r4300/recomp.h"
#undef NDEBUG
#include <assert.h>
#include <stdint.h>

struct precomp_instr *PC;
unsigned int r4300emu = CORE_PURE_INTERPRETER;
m64p_rom_header ROM_HEADER;
static int64_t gpr[32];
static unsigned faults;
int64_t *r4300_regs(void) { return gpr; }
uint32_t *fast_mem_access(uint32_t address) { (void)address; return NULL; }
void TLB_refill_exception(uint32_t address, int w) { (void)address; (void)w; ++faults; }

static struct r4300_core core;

/* A global 4 KiB pair at 0xC0000000 with only its even page valid. */
static void map_debug_port(uint32_t phys, int dirty)
{
    tlb e = {0};
    e.vpn2 = UINT32_C(0x7fe0000);
    e.r = 3;
    e.g = 1;
    e.pfn_even = phys >> 12;
    e.v_even = 1;
    e.d_even = dirty;
    e.start_even = UINT32_C(0xc0000000);
    e.end_even = UINT32_C(0xc0000fff);
    e.phys_even = phys;
    e.start_odd = UINT32_C(0xc0001000);
    e.end_odd = UINT32_C(0xc0001fff);
    tlb_unmap(&tlb_e[31]);
    tlb_e[31] = e;
    tlb_map(&tlb_e[31]);
}

static uint32_t translate(uint32_t vaddr, int w)
{
    return virtual_to_physical_address(&core, vaddr, w);
}

int main(void)
{
    poweron_tlb();

    /* Without the entry the store misses. */
    assert(translate(0xc0000000, 1) == 0);
    assert(faults == 1);

    /* With it, the access goes to registers nothing answers at. */
    map_debug_port(UINT32_C(0x80000000), 1);
    assert(translate(0xc0000008, 1) == 0xa4900008);
    assert(translate(0xc0000008, 0) == 0xa4900008);
    assert(faults == 1);

    /* The other page of the pair is invalid, and still faults. */
    assert(translate(0xc0001000, 1) == 0);
    assert(faults == 2);

    /* A store to a clean page faults; a load from it does not. */
    map_debug_port(UINT32_C(0x80000000), 0);
    assert(translate(0xc0000000, 1) == 0);
    assert(faults == 3);
    assert(translate(0xc0000000, 0) == 0xa4900000);

    /* An entry for real memory is unaffected. */
    map_debug_port(UINT32_C(0x00001000), 1);
    assert(translate(0xc0000004, 1) == 0x80001004);
    assert(faults == 3);
    return 0;
}

/* The pure interpreter's LL and LLD, decoded from instruction words, record
 * the load's physical address >> 4 in CP0 LLAddr like the cached interpreter
 * (emu_unit_ll_lladdr_test.c; n64-systemtest arithmetic/ll_sc.rs). */
#include "../../mupen64plus-core/src/r4300/pure_interp.c"
#undef NDEBUG
#include <assert.h>
#include <stdlib.h>

struct device g_dev;
unsigned int r4300emu;
struct precomp_instr *PC;
char invalid_code[0x100000];
struct precomp_block *blocks[0x100000];
uint32_t *r4300_pc(void) { return &interp_PC.addr; }
unsigned int llbit;
int64_t reg[32];
void init_interrupt(void) {}
void master_clock_poweron(void) {}
/* The aligned loads here never take an address error. */
int raise_data_address_error(uint64_t vaddr, uint32_t align_mask, int store)
{ (void)vaddr; (void)align_mask; (void)store; abort(); }
void set_fpr_pointers(uint32_t newStatus) { (void)newStatus; }

uint32_t address;
uint64_t *rdword;
void (*readmem[0x10000])(void);
void (*readmemd[0x10000])(void);
/* The yield-loop probe never traces here (memory/memory.h). */
int idle_yield_tracing;
void idle_yield_trace_access(void (*handler)(void), unsigned size, int store)
{ (void)handler; (void)size; (void)store; }

static void read_word_stub(void) { *rdword = 0x89abcdef; }
static void read_dword_stub(void) { *rdword = UINT64_C(0x0123456789abcdef); }

/* LL/LLD rt=2, base=rs 3, offset imm. */
static uint32_t encode(uint32_t opcode, int16_t offset)
{
    return (opcode << 26) | (3u << 21) | (2u << 16) | (uint16_t)offset;
}

int main(void)
{
    unsigned int i;

    for (i = 0; i < 0x10000; ++i) {
        readmem[i] = read_word_stub;
        readmemd[i] = read_dword_stub;
    }
    poweron_tlb();
    interp_PC.addr = 0x80001000;

    reg[3] = (int64_t)(int32_t)0x807ffba0;
    LL(encode(0x30, 4));
    assert(reg[2] == (int64_t)INT32_C(-0x76543211) && llbit == 1);
    assert(g_cp0_regs[CP0_LLADDR_REG] == 0x7ffba);
    assert(interp_PC.addr == 0x80001004);

    llbit = 0;
    reg[3] = (int64_t)(int32_t)0xa0123450;
    LLD(encode(0x34, 0));
    assert(reg[2] == INT64_C(0x0123456789abcdef) && llbit == 1);
    assert(g_cp0_regs[CP0_LLADDR_REG] == 0x12345);

    g_cp0_regs[CP0_ENTRYHI_REG] = 0x0dea0000;
    g_cp0_regs[CP0_ENTRYLO0_REG] = ((0x00234000 >> 12) << 6) | 7;
    g_cp0_regs[CP0_ENTRYLO1_REG] = 0;
    g_cp0_regs[CP0_PAGEMASK_REG] = 0;
    TLBWrite(0);
    reg[3] = 0x0dea0040;
    LL(encode(0x30, 0));
    assert(g_cp0_regs[CP0_LLADDR_REG] == (0x00234040 >> 4));
    return 0;
}

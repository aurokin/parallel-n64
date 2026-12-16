/* LL and LLD record the load's physical address, shifted right by four, in
 * CP0 LLAddr (n64-systemtest arithmetic/ll_sc.rs; ares interpreter-ipu.cpp
 * sets scc.ll = paddr >> 4). The dynamic recompiler calls these same
 * interpreter functions for LL and LLD. Also checks the power-on PRId. */
#include "../../mupen64plus-core/src/r4300/cached_interp.c"
#undef NDEBUG
#include <assert.h>
#include <stdlib.h>

struct device g_dev;

unsigned int r4300emu;
static uint32_t test_pc = 0x80000000;
uint32_t *r4300_pc(void) { return &test_pc; }

struct precomp_instr *PC;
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
static unsigned reads;

static void read_word_stub(void) { *rdword = 0x89abcdef; ++reads; }
static void read_dword_stub(void) { *rdword = UINT64_C(0x0123456789abcdef); ++reads; }

static struct precomp_instr code[2];

static void load_linked(void (*op)(void), uint32_t base, int16_t offset, int64_t *rt)
{
    static int64_t rs;
    rs = (int64_t)(int32_t)base;
    code[0].f.i.rs = &rs;
    code[0].f.i.rt = rt;
    code[0].f.i.immediate = offset;
    PC = &code[0];
    op();
}

int main(void)
{
    int64_t value = 0;
    unsigned int i;

    for (i = 0; i < 0x10000; ++i) {
        readmem[i] = read_word_stub;
        readmemd[i] = read_dword_stub;
    }
    poweron_tlb();

    /* kseg0: the physical address is the low 29 bits. */
    load_linked(LL, 0x807ffba0, 4, &value);
    assert(value == (int64_t)INT32_C(-0x76543211) && llbit == 1);
    assert(g_cp0_regs[CP0_LLADDR_REG] == 0x7ffba);

    /* kseg1 and LLD. */
    llbit = 0;
    load_linked(LLD, 0xa0123450, 0, &value);
    assert(value == INT64_C(0x0123456789abcdef) && llbit == 1);
    assert(g_cp0_regs[CP0_LLADDR_REG] == 0x12345);

    /* A TLB-mapped address resolves through the entry's physical page. */
    g_cp0_regs[CP0_ENTRYHI_REG] = 0x0dea0000;
    g_cp0_regs[CP0_ENTRYLO0_REG] = ((0x00234000 >> 12) << 6) | 7;
    g_cp0_regs[CP0_ENTRYLO1_REG] = 0;
    g_cp0_regs[CP0_PAGEMASK_REG] = 0;
    TLBWrite(0);
    load_linked(LL, 0x0dea0040, 0, &value);
    assert(g_cp0_regs[CP0_LLADDR_REG] == (0x00234040 >> 4));

    /* PRId reads implementation 0x0B, revision 2.2 after power-on. */
    poweron_cp0();
    assert(g_cp0_regs[CP0_PREVID_REG] == 0xb22);
    return 0;
}

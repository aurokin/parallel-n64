/* An SP DMA the RSP starts through MTC0 in CXD4 stays inside its DMEM/IMEM
 * bank and leaves the registers as the hardware does: end addresses and a
 * 0xFF8 length with the skip kept (n64-systemtest rsp/registers.rs
 * "SP Register Read Access From RSP"; ares rsp/dma.cpp). */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "vu/add.c"
#include "vu/divide.c"
#include "vu/logical.c"
#include "vu/multiply.c"
#include "vu/select.c"
#include "vu/vu.c"
#include "su.c"

RSP_INFO RSP_INFO_NAME;
static ALIGNED u32 sp_memory[0x2000 / 4];
static ALIGNED u32 dram_memory[0x400 / 4];
static u32 cp0[16], pc, mi;

void message(const char *body) { (void)body; }

/* BeforeDramWrite calls: each row's span, and the DRAM word there at the
 * call, which must still be the old one. */
static u32 hook_address[4], hook_length[4], hook_seen[4];
static unsigned hook_calls;

static u32 read_address[4], read_length[4];
static unsigned read_calls;

static void before_dram_read(u32 address, u32 length)
{
    if (read_calls < 4) {
        read_address[read_calls] = address;
        read_length[read_calls] = length;
    }
    ++read_calls;
}

static void before_dram_write(u32 address, u32 length)
{
    if (hook_calls < 4) {
        hook_address[hook_calls] = address;
        hook_length[hook_calls] = length;
        hook_seen[hook_calls] = dram_memory[(address & 0x3ff) / 4];
    }
    ++hook_calls;
}

static void expect(const char *what, u32 actual, u32 expected)
{
    if (actual != expected) {
        fprintf(stderr, "%s: got %08x, expected %08x\n", what, (unsigned)actual, (unsigned)expected);
        exit(1);
    }
}

static void reset(void)
{
    unsigned i;
    memset(sp_memory, 0, sizeof sp_memory);
    memset(cp0, 0, sizeof cp0);
    memset(SR, 0, sizeof SR);
    for (i = 0; i < 16; ++i)
        CR[i] = &cp0[i];
    for (i = 0; i < 0x400 / 4; ++i)
        dram_memory[i] = 0x01010101u * i;
    GET_RSP_INFO(SP_PC_REG) = &pc;
    GET_RSP_INFO(SP_STATUS_REG) = &cp0[4];
    GET_RSP_INFO(SP_RD_LEN_REG) = &cp0[2];
    GET_RSP_INFO(SP_WR_LEN_REG) = &cp0[3];
    GET_RSP_INFO(SP_DMA_BUSY_REG) = &cp0[6];
    GET_RSP_INFO(MI_INTR_REG) = &mi;
    DMEM = (pu8)sp_memory;
    IMEM = DMEM + 0x1000;
    DRAM = (pu8)dram_memory;
    pc = mi = 0;
    GET_RSP_INFO(BeforeDramWrite) = NULL;
    GET_RSP_INFO(BeforeDramRead) = NULL;
    hook_calls = 0;
    read_calls = 0;
}

static void instruction(unsigned address, u32 word)
{
    sp_memory[(0x1000 + address) / 4] = word;
}

/* MTC0 r1 -> SP_MEM_ADDR, r2 -> SP_DRAM_ADDR, r3 -> the length register. */
static void run_dma(u32 mem, u32 dram, unsigned length_reg, u32 length)
{
    SR[1] = mem;
    SR[2] = dram;
    SR[3] = length;
    instruction(0, 0x40810000);                       /* MTC0 r1, c0 */
    instruction(4, 0x40820800);                       /* MTC0 r2, c1 */
    instruction(8, 0x40830000 | (length_reg << 11));  /* MTC0 r3, c2/c3 */
    instruction(12, 0x0000000d);                      /* BREAK */
    run_task();
}

int main(void)
{
    /* systemtest's case: 16 bytes from DRAM 0x10 to DMEM 0x50. */
    reset();
    run_dma(0x50, 0x10, 2, 15);
    expect("data", sp_memory[0x50 / 4], dram_memory[0x10 / 4]);
    expect("data end", sp_memory[0x5c / 4], dram_memory[0x1c / 4]);
    expect("mem address", cp0[0], 0x60);
    expect("dram address", cp0[1], 0x20);
    expect("read length", cp0[2], 0xff8);
    expect("write length", cp0[3], 0xff8);

    /* The row wraps inside DMEM instead of running into IMEM. */
    reset();
    run_dma(0xff8, 0x40, 2, 15);
    expect("wrapped dword", sp_memory[0], dram_memory[0x48 / 4]);
    expect("IMEM untouched", sp_memory[0x1000 / 4], 0x40810000);
    expect("wrapped mem address", cp0[0], 0x008);

    /* Two rows of 8 bytes with a skip of 8: the skip falls between rows. */
    reset();
    run_dma(0x100, 0x80, 2, (8u << 20) | (1u << 12) | 7);
    expect("row 0", sp_memory[0x100 / 4], dram_memory[0x80 / 4]);
    expect("row 1", sp_memory[0x108 / 4], dram_memory[0x90 / 4]);
    expect("rows dram end", cp0[1], 0x98);
    expect("skip kept", cp0[2], (8u << 20) | 0xff8);

    /* DMEM to DRAM through the write length; the bank bit is kept. */
    reset();
    sp_memory[(0x1000 + 0x200) / 4] = 0xdeadbeef;
    run_dma(0x1200, 0x300, 3, 7);
    expect("written to DRAM", dram_memory[0x300 / 4], 0xdeadbeef);
    expect("IMEM bank kept", cp0[0], 0x1208);
    expect("write length after", cp0[3], 0xff8);

    /* DMEM to DRAM announces each row before writing it; DRAM to DMEM
     * announces nothing (ri/rdram_guard.h). */
    reset();
    GET_RSP_INFO(BeforeDramWrite) = before_dram_write;
    sp_memory[0x100 / 4] = 0x11111111;
    sp_memory[0x108 / 4] = 0x22222222;
    run_dma(0x100, 0x80, 3, (8u << 20) | (1u << 12) | 7);
    expect("hook calls", hook_calls, 2);
    expect("row 0 span", hook_address[0], 0x80);
    expect("row 0 length", hook_length[0], 8);
    expect("row 0 old word", hook_seen[0], 0x01010101u * (0x80 / 4));
    expect("row 1 span", hook_address[1], 0x90);
    expect("row 1 old word", hook_seen[1], 0x01010101u * (0x90 / 4));
    expect("row 1 written", dram_memory[0x90 / 4], 0x22222222);

    reset();
    GET_RSP_INFO(BeforeDramWrite) = before_dram_write;
    GET_RSP_INFO(BeforeDramRead) = before_dram_read;
    run_dma(0x100, 0x80, 2, (8u << 20) | (1u << 12) | 7);
    expect("no write hook for DRAM to DMEM", hook_calls, 0);
    expect("read hook per row", read_calls, 2);
    expect("read row 0", read_address[0], 0x80);
    expect("read row 0 length", read_length[0], 8);
    expect("read row 1", read_address[1], 0x90);

    reset();
    GET_RSP_INFO(BeforeDramRead) = before_dram_read;
    run_dma(0x100, 0x80, 3, 7);
    expect("no read hook for DMEM to DRAM", read_calls, 0);
    return 0;
}

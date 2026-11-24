/* CXD4's MTC0 to CMD_START/CMD_END follows the same rules as a CPU write
 * (emu_unit_dpc_registers_test.c): addresses keep bits 23:3, START is held
 * with START_VALID and moved to CURRENT by the next END write, and a second
 * START while one is held is ignored. ares routes RSP COP0 8-15 to the same
 * RDP registers as the CPU. */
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
static u32 start, end, current, status, bufbusy, seen_current;

void message(const char *body) { (void)body; }

static void process_list(void) { seen_current = current; }

static void expect(const char *what, u32 actual, u32 expected)
{
    if (actual != expected) {
        fprintf(stderr, "%s: got %08x, expected %08x\n", what, (unsigned)actual, (unsigned)expected);
        exit(1);
    }
}

static void write(void (*handler)(unsigned int), u32 value)
{
    SR[1] = value;
    handler(1);
}

static void reset(void)
{
    start = end = current = status = bufbusy = seen_current = 0;
    GET_RSP_INFO(DPC_START_REG) = &start;
    GET_RSP_INFO(DPC_END_REG) = &end;
    GET_RSP_INFO(DPC_CURRENT_REG) = &current;
    GET_RSP_INFO(DPC_STATUS_REG) = &status;
    GET_RSP_INFO(DPC_BUFBUSY_REG) = &bufbusy;
    GET_RSP_INFO(ProcessRdpList) = process_list;
}

int main(void)
{
    static const u32 values[] = { 0xfff, 0xffffff, 0x12ffffff, 0x12800000, 0xffffffff, 0 };
    unsigned i;

    reset();
    for (i = 0; i < sizeof values / sizeof values[0]; ++i) {
        write(MT_CMD_START, values[i]);
        write(MT_CMD_END, values[i]);
        expect("START masked", start, values[i] & 0xfffff8);
        expect("CURRENT = START", current, values[i] & 0xfffff8);
        expect("END masked", end, values[i] & 0xfffff8);
    }

    reset();
    current = end = 0x500;
    write(MT_CMD_START, 0x1238);
    expect("START_VALID after START", status & 0x600, 0x400);
    write(MT_CMD_START, 0x123450);
    expect("second START ignored", start, 0x1238);
    expect("START leaves CURRENT", current, 0x500);
    expect("START leaves END", end, 0x500);
    write(MT_CMD_END, 0x1300);
    expect("END clears START_VALID", status & 0x600, 0);
    expect("list starts at START", seen_current, 0x1238);
    reset();
    cxd4_budgeted = 1;
    GET_RSP_INFO(DPC_CLOCK_REG) = GET_RSP_INFO(DPC_TMEM_REG) = &bufbusy;
    write(MT_CMD_STATUS, 8);
    write(MT_CMD_START, 0x200);
    write(MT_CMD_END, 0x300);
    expect("frozen END held", seen_current, 0);
    write(MT_CMD_STATUS, 4);
    expect("unfreeze submits held list", seen_current, 0x200);
    return 0;
}

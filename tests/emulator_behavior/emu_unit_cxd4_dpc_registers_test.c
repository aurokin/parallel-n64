/* CXD4 hands MTC0 to the DPC registers to the core, which keeps them for both
 * processors (emu_unit_dpc_registers_test.c has the rules). CURRENT, CLOCK and
 * the busy counters are read-only. */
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
static u32 cp0[16], writes, written_reg, written_value;

void message(const char *body) { (void)body; }

static void write_dpc(u32 reg, u32 value)
{
    ++writes;
    written_reg = reg;
    written_value = value;
}

static void expect(const char *what, u32 actual, u32 expected)
{
    if (actual != expected) {
        fprintf(stderr, "%s: got %08x, expected %08x\n", what, (unsigned)actual, (unsigned)expected);
        exit(1);
    }
}

int main(void)
{
    unsigned rd;

    for (rd = 0; rd < 16; ++rd)
        CR[rd] = &cp0[rd];
    GET_RSP_INFO(WriteDpc) = write_dpc;
    SR[1] = 0x12fffffful;
    for (rd = 8; rd < 16; ++rd) {
        const int writable = rd == 8 || rd == 9 || rd == 11;

        writes = 0;
        SP_CP0_MT[rd](1);
        expect("writes", writes, writable);
        if (writable) {
            expect("register", written_reg, rd - 8);
            expect("value", written_value, 0x12fffffful);
        }
        expect("the plugin changes nothing itself", cp0[rd], 0);
    }
    return 0;
}

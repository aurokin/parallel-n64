/* A block ends at its page boundary in kseg0 too: words of the next page are
 * never decoded into it, so invalidating that page cannot leave a stale copy
 * behind. A branch in the last word takes its delay slot through the first
 * FIN_BLOCK entry and its not-taken path lands on the second. Exercises the
 * real shared decoder with the extended page layout both backends allocate. */
#undef NDEBUG
#include <assert.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include "main/device.h"
#include "r4300/r4300.h"
#include "r4300/cp0_private.h"
#include "r4300/cp1_private.h"
#include "r4300/recomp.h"

struct device g_dev;
struct precomp_block *blocks[0x100000];
char invalid_code[0x100000];
int64_t reg[32];
unsigned int r4300emu = CORE_INTERPRETER;
cpu_instruction_table current_instruction_table;
uint32_t g_cp0_regs[CP0_REGS_COUNT];

static void nop(void) {}
static void branch(void) {}
static void finish(void) {}
static void uncompiled(void) {}

void DebugMessage(int level, const char *message, ...) { (void)level; (void)message; }
uint32_t virtual_to_physical_address(struct r4300_core *cpu, uint32_t address, int write)
{ (void)cpu; (void)address; (void)write; assert(0); return 0; }

int main(void)
{
    enum { LENGTH = 1024, CAPACITY = 1281 };
    uint32_t source[CAPACITY + 1] = {0};
    struct precomp_block block = {0};
    struct precomp_instr *decoded = calloc(CAPACITY + 1, sizeof(*decoded));
    unsigned i;
    assert(decoded != NULL);
    block.start = 0x80090000;
    block.end = 0x80091000;
    block.block = decoded;
    /* An impossible opcode pointer marks entries that must stay undecoded. */
    for (i = LENGTH + 2; i <= CAPACITY; ++i)
        decoded[i].ops = uncompiled;
    current_instruction_table.NOP = nop;
    current_instruction_table.BNE = branch;
    current_instruction_table.BNE_OUT = branch;
    current_instruction_table.BNE_IDLE = branch;
    current_instruction_table.FIN_BLOCK = finish;
    current_instruction_table.NOTCOMPILED = uncompiled;
    current_instruction_table.NOTCOMPILED2 = uncompiled;
    source[LENGTH - 1] = 0x1400ffff; /* BNE zero, zero, self in the last word: not taken. */
    source[LENGTH + 5] = 0x1400ffff; /* a branch in the next page must not be decoded */

    recompile_block(source, &block, block.start + 4 * (LENGTH - 8));
    assert(decoded[LENGTH - 1].ops == branch);
    assert(decoded[LENGTH].ops == finish);
    assert(decoded[LENGTH].addr == 0x80091000);
    assert(decoded[LENGTH + 1].ops == finish);
    assert(decoded[LENGTH + 1].addr == 0x80091004);
    for (i = LENGTH + 2; i <= CAPACITY; ++i)
        assert(decoded[i].ops == uncompiled);
    free(decoded);
    return 0;
}

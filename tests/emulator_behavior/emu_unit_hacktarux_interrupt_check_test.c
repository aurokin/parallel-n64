/* The Hacktarux recompiler's jump-end interrupt check takes the next event
 * when (int)(Count - next_interrupt) >= 0, as the interpreters do since
 * a12d994f: an event scheduled just after Count wraps is not taken early and
 * an overdue one from just before the wrap is not missed. Runs the real
 * emitted x86-64 code; gen_interrupt is a counting stub.
 */
#define _GNU_SOURCE
#include <inttypes.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>

#include "r4300/r4300.h"
#include "r4300/recomph.h"
#include "r4300/cp0_private.h"
#include "r4300/hacktarux_dynarec/assemble.h"

#if !defined(__linux__) || !defined(__x86_64__)
#error "This private harness requires Linux x86_64 and the SysV ABI"
#endif

/* State the emitted code reads, normally supplied by r4300.c and cp0.c. */
int64_t reg[32];
uint32_t g_cp0_regs[CP0_REGS_COUNT];
uint32_t next_interrupt;
struct precomp_instr *PC;
int code_length, max_code_length;
unsigned char **inst_pointer;

static unsigned char *code;
static unsigned interrupts_taken;

void gen_interrupt(void) { ++interrupts_taken; }

/* Calls the generated code with R15 = reg, as rel_r15_offset assumes. The
 * stub it may call keeps no stack alignment requirement. */
extern void execute_native(void *entry, void *register_base);
__asm__(
    ".text\n"
    ".globl execute_native\n"
    ".type execute_native,@function\n"
    "execute_native:\n"
    "push %rbx\n"
    "push %r15\n"
    "sub $8,%rsp\n"
    "mov %rsi,%r15\n"
    "call *%rdi\n"
    "add $8,%rsp\n"
    "pop %r15\n"
    "pop %rbx\n"
    "ret\n"
    ".size execute_native,.-execute_native\n");

void *realloc_exec(void *ptr, size_t oldsize, size_t newsize)
{
    (void)ptr; (void)oldsize; (void)newsize;
    fputs("Harness code buffer exhausted\n", stderr);
    abort();
}

void DebugMessage(int level, const char *format, ...)
{
    va_list args;
    (void)level;
    va_start(args, format);
    vfprintf(stderr, format, args);
    va_end(args);
    fputc('\n', stderr);
    abort();
}

/* One emitted jump-end check (the JR/JALR form, target address in EAX). */
static unsigned run_check(uint32_t count, uint32_t next)
{
    code_length = 0;
    max_code_length = 4096;
    inst_pointer = &code;
    mov_reg32_imm32(EAX, 0x80001000u);
    gencheck_interrupt_reg();
    put8(0xc3); /* RET */
    __builtin___clear_cache((char *)code, (char *)code + code_length);
    g_cp0_regs[CP0_COUNT_REG] = count;
    next_interrupt = next;
    interrupts_taken = 0;
    execute_native(code, reg);
    return interrupts_taken;
}

int main(void)
{
    static const struct {
        const char *what;
        uint32_t count, next;
        unsigned taken;
    } cases[] = {
        {"event still ahead", 0x00000100u, 0x00000200u, 0},
        {"event due now", 0x00000200u, 0x00000200u, 1},
        {"event overdue", 0x00000300u, 0x00000200u, 1},
        {"event after the wrap, Count before it", 0xffffff00u, 0x00000100u, 0},
        {"event before the wrap, Count after it", 0x00000010u, 0xfffffff0u, 1},
        {"far-ahead event near the wrap", 0xdb8b4275u, 0x00001000u, 0},
    };
    unsigned i, failures = 0;

    code = mmap(NULL, 4096, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS | MAP_32BIT, -1, 0);
    if (code == MAP_FAILED) {
        perror("mmap");
        return 1;
    }
    for (i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
        unsigned taken = run_check(cases[i].count, cases[i].next);
        if (taken != cases[i].taken) {
            fprintf(stderr, "%s (Count %08" PRIx32 ", next %08" PRIx32 "): taken %u, expected %u\n",
                    cases[i].what, cases[i].count, cases[i].next, taken, cases[i].taken);
            ++failures;
        }
    }
    return failures != 0;
}

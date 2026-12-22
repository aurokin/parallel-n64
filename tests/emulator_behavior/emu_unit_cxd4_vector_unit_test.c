/* CXD4's vector unit, SIMD against plain C: every COP2 vector operation with
 * every element selector, on the same register, accumulator and flag values.
 *
 * Built twice. The scalar build (CXD4_VU_SCALAR) prints a digest of the state
 * after each operation; the SIMD build, SSE2 or NEON as the core uses it, is
 * given the scalar one's path and compares. Both need -O2: the NEON build once
 * lost its register stores to alias analysis, which -O0 does not run. */
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#ifdef CXD4_VU_SCALAR
#undef ARCH_MIN_SSE2
#include "vu/add.c"
#include "vu/divide.c"
#include "vu/logical.c"
#include "vu/multiply.c"
#include "vu/select.c"
#include "vu/vu.c"
#include "su.c"
RSP_INFO RSP_INFO_NAME;
void message(const char *body) { (void)body; }
#else
#include "rsp.c"
#ifndef ARCH_MIN_SSE2
#error "this processor has no SIMD build of CXD4 to compare"
#endif
void DebugMessage(int level, const char *format, ...) { (void)level; (void)format; }
#endif

enum { OPERATIONS = 64, SELECTORS = 16, ROUNDS = 200 };

static ALIGNED u32 sp_memory[0x2000 / 4];
static u32 cp0[16], pc, mi;
static uint64_t random_state;

static u32 random_word(void)
{
    random_state ^= random_state << 13;
    random_state ^= random_state >> 7;
    random_state ^= random_state << 17;
    return (u32)(random_state >> 16);
}

/* One lane in four is a value where saturation, carry or sign changes. */
static i16 random_lane(void)
{
    static const uint16_t edges[8] = {
        0, 1, 0x7fff, 0x8000, 0xffff, 0x8001, 0x4000, 0xc000
    };
    const u32 r = random_word();

    return (i16)((r & 3) ? (uint16_t)(r >> 8) : edges[(r >> 8) & 7]);
}

static u32 digest(u32 hash, const void *data, size_t size)
{
    const unsigned char *bytes = data;

    while (size--)
        hash = (hash ^ *bytes++) * 16777619u;
    return hash;
}

static u32 run_operation(unsigned operation, unsigned selector)
{
    u32 hash = 2166136261u;
    int round, r, i;

    random_state = 88172645463325252ull + operation * 977 + selector;
    for (round = 0; round < ROUNDS; round++) {
        uint16_t flags[3];

        for (r = 0; r < 4; r++)
            for (i = 0; i < N; i++)
                VR[r][i] = random_lane();
        for (r = 0; r < 3; r++)
            for (i = 0; i < N; i++)
                VACC[r][i] = random_lane();
        set_VCO((u16)random_word());
        set_VCC((u16)random_word());
        set_VCE((u8)random_word());

        /* v3 = v1 op v2[selector] */
        inst_word = 0x4a000000u | selector << 21 | 2 << 16 | 1 << 11 | 3 << 6 | operation;
        COP2(inst_word);

        flags[0] = get_VCO();
        flags[1] = get_VCC();
        flags[2] = get_VCE();
        hash = digest(hash, VR[3], N * sizeof(i16));
        hash = digest(hash, VACC, sizeof(VACC));
        hash = digest(hash, flags, sizeof(flags));
    }
    return hash;
}

int main(int argc, char **argv)
{
    FILE *scalar = NULL;
    unsigned operation, selector, failures = 0;

    for (operation = 0; operation < 16; operation++)
        CR[operation] = &cp0[operation];
    GET_RSP_INFO(SP_PC_REG) = &pc;
    GET_RSP_INFO(SP_STATUS_REG) = &cp0[4];
    GET_RSP_INFO(MI_INTR_REG) = &mi;
    DMEM = (pu8)sp_memory;
    IMEM = DMEM + 0x1000;

    if (argc > 1 && !(scalar = popen(argv[1], "r"))) {
        perror(argv[1]);
        return 1;
    }
    for (operation = 0; operation < OPERATIONS; operation++) {
        unsigned differing = 0;

        for (selector = 0; selector < SELECTORS; selector++) {
            const u32 actual = run_operation(operation, selector);
            unsigned expected;

            if (!scalar) {
                printf("%08x\n", (unsigned)actual);
            } else if (fscanf(scalar, "%x", &expected) != 1) {
                fprintf(stderr, "the scalar build stopped at operation %02o\n", operation);
                return 1;
            } else if (actual != expected) {
                differing |= 1u << selector;
            }
        }
        if (differing) {
            fprintf(stderr, "operation %02o differs from the scalar build (element selectors %04x)\n",
                operation, differing);
            failures++;
        }
    }
    if (scalar && pclose(scalar) != 0) {
        fprintf(stderr, "the scalar build failed\n");
        return 1;
    }
    return failures != 0;
}

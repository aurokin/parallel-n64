/* RDP time (rdp/rdp_time.h): what a command list costs, held to published
 * console timings, and when the machine sees a Sync Full. */
#undef NDEBUG
#include <math.h>
#include <assert.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <boolean.h>
#include "api/m64p_types.h"
#include "main/device.h"
#include "main/rom.h"
#include "plugin/plugin.h"
#include "rdp/rdp_core.h"
#include "rsp/rsp_core.h"
#include "r4300/cp0_private.h"
#include "r4300/cpu_time_model.h"
#include "r4300/exception.h"
#include "r4300/interrupt.h"
#include "r4300/r4300.h"
#include "r4300/tlb.h"
#include "ri/rdram_bus.h"

struct device g_dev;
rom_params ROM_PARAMS;
gfx_plugin_functions gfx;
uint32_t g_cp0_regs[CP0_REGS_COUNT];
uint32_t g_cp0_regs_hi[CP0_REGS_COUNT];
uint32_t cp0_upper_half_of(unsigned reg, uint32_t low) { (void)reg; (void)low; return 0; }
unsigned int tlb_extended_entries;
void tlb_change_addressing(uint32_t status) { g_cp0_regs[CP0_STATUS_REG] = status; }
struct precomp_instr *PC;
uint32_t skip_jump, next_interrupt, last_addr;
unsigned int dyna_interp, count_per_op = 2, r4300emu = CORE_INTERPRETER;
int stop, reset_hard_job, g_gs_vi_counter;
tlb tlb_e[32];
static struct precomp_instr current;
static unsigned warnings;

void DebugMessage(int level, const char *message, ...) { (void)message; warnings += level <= M64MSG_WARNING; }
void cp0_update_count(void) {}
uint32_t *r4300_cp0_regs(void) { return g_cp0_regs; }
uint32_t *r4300_pc(void) { return &current.addr; }
void interrupt_exception(void) { g_cp0_regs[CP0_STATUS_REG] |= CP0_STATUS_EXL; }
void generic_jump_to(uint32_t address) { current.addr = address; }
void dyna_jump(void) {}
void dyna_stop(void) {}
void invalidate_r4300_cached_code(uint32_t address, size_t size) { (void)address; (void)size; }
void init_blocks(void) {}
void free_blocks(void) {}
void reset_hard(void) {}
int retro_return(bool flipping) { (void)flipping; return 0; }
void pifbootrom_hle_execute(struct device *dev) { (void)dev; }
int vi_vertical_interrupt_event(struct vi_controller *vi) { (void)vi; return 1; }
void vi_restart(struct vi_controller *vi) { (void)vi; }
/* What the VI takes of the bus, from machine time vi_from to vi_to only. */
static uint32_t vi_share;
static mclock_t vi_from, vi_to;
uint32_t vi_bus_share(const struct vi_controller *vi, mclock_t when, mclock_t *until)
{
    const int fetching = when >= vi_from && when < vi_to;
    (void)vi;
    *until = when < vi_from ? vi_from : fetching ? vi_to : when + 1000000000;
    return fetching ? vi_share : 0;
}
mclock_t vi_line_start(struct vi_controller *vi, mclock_t when) { (void)vi; (void)when; return -1; }
uint32_t (*cpu_time_bus_wait)(enum cpu_bus_access kind, uint32_t paddr, uint32_t bytes, uint32_t ahead);
void si_end_of_dma_event(struct si_controller *si) { (void)si; }
void si_drop_transfer(struct si_controller *si) { (void)si; }
void pi_end_of_dma_event(struct pi_controller *pi) { (void)pi; }
void ai_end_of_dma_event(struct ai_controller *ai) { (void)ai; }
#define FIELD 700000u
unsigned int vi_field_count(const struct vi_controller *vi) { (void)vi; return FIELD; }
void poweron_fb(struct fb *fb) { (void)fb; }
void mi_repeat_mode_changed(struct r4300_core *r4300) { (void)r4300; }
rsp_plugin_functions rsp;
void rsp_sync(struct rsp_core *sp) { (void)sp; }
void rsp_sync_registers(struct rsp_core *sp) { (void)sp; }
void do_SP_Task(struct rsp_core *sp) { (void)sp; }
void rsp_interrupt_event(struct rsp_core *sp) { (void)sp; }
void rsp_slice_event(struct rsp_core *sp) { (void)sp; }

/* What the renderer does with a list: every command, Sync Full (0x29) last. */
static const uint32_t (*list)[2];
static unsigned list_length;
static void process_list(void)
{
    unsigned i;
    g_dev.dp.dpc_regs[DPC_STATUS_REG] |= DPC_STATUS_PIPE_BUSY | DPC_STATUS_START_GCLK;
    for (i = 0; i < list_length; i++) {
        rdp_time_command(list[i]);
        if ((list[i][0] >> 24 & 63) == 0x29) {
            g_dev.dp.dpc_regs[DPC_STATUS_REG] &= ~(DPC_STATUS_PIPE_BUSY | DPC_STATUS_CMD_BUSY | DPC_STATUS_START_GCLK);
            rdp_time_sync_full();
        }
    }
    rdp_time_list_end();
}

static void submit(const uint32_t (*commands)[2], unsigned length)
{
    list = commands;
    list_length = length;
    write_dpc_regs(&g_dev.dp, 0x0410000c - 0x8, 0x1000, 0xffffffffu); /* DPC_END */
}

static void reset(void)
{
    memset(&g_dev, 0, sizeof g_dev);
    memset(g_cp0_regs, 0, sizeof g_cp0_regs);
    vi_share = 0;
    vi_from = 0;
    vi_to = INT64_C(1) << 60;
    g_cp0_regs[CP0_COUNT_REG] = 100;
    g_cp0_regs[CP0_STATUS_REG] = UINT32_C(0x0400);
    PC = &current;
    skip_jump = 0;
    warnings = 0;
    init_interrupt();
    remove_event(SPECIAL_INT);
    init_rdp(&g_dev.dp, &g_dev.r4300, &g_dev.sp, &g_dev.ri);
    g_dev.dp.device_time = 1;
    poweron_rdp(&g_dev.dp);
    gfx.processRDPList = process_list;
}

/* 320x240 at 16 bits, scissored to itself. `z`: 1 compare, 2 update. */
static struct rdp_time_registers screen(unsigned cycle_type, unsigned read, unsigned z)
{
    static const uint32_t color_image[2] = { 0x3f000000u | 2u << 19 | 319, 0x100000u };
    struct rdp_time_registers r;
    uint32_t loaded;
    memset(&r, 0, sizeof r);
    rdp_time_command_cost(&r, color_image, &loaded);
    r.other_modes[0] = 0x2f000000u | cycle_type << 20;
    r.other_modes[1] = read << 6 | z << 4;
    r.scissor[0] = 0x2d000000u;
    r.scissor[1] = (320u * 4) << 12 | (240u * 4);
    return r;
}

static const uint32_t full_rectangle[2] = { 0x36000000u | (320u * 4) << 12 | (240u * 4), 0 };

/* Where the images of a test lie: colour at 1 MB, and by RDP_BANKS_DEPTH the
 * depth image in the same bank or another. */
#define DEPTH(banks) ((banks) & RDP_BANKS_DEPTH ? 0x140000u : 0x240000u)

/* Thar0's RDP-Timing-Tests, sample_results.txt, average PIPEBUSY time in
 * nanoseconds with the VI off, every pixel passing. */
static void rectangles_take_what_a_console_takes(void)
{
    static const struct { unsigned banks, cycle_type, read, z, ns; } measured[] = {
        { 0, 0, 0, 0, 1288089 }, { 0, 0, 1, 0, 2617260 },
        { 0, 0, 0, 1, 2805074 }, { 0, 0, 1, 1, 3726876 },
        { 0, 0, 0, 2, 2226264 }, { 0, 0, 1, 2, 3551613 },
        { 0, 0, 0, 3, 3611780 }, { 0, 0, 1, 3, 4495612 },
        { 0, 1, 0, 0, 2518348 }, { 0, 1, 1, 0, 2593401 },
        { 0, 1, 0, 1, 2928314 }, { 0, 1, 1, 1, 3452346 },
        { 0, 1, 0, 2, 2591184 }, { 0, 1, 1, 2, 3434876 },
        { 0, 1, 0, 3, 3435056 }, { 0, 1, 1, 3, 4445715 },
        { 2, 0, 0, 0, 1288089 }, { 2, 0, 1, 0, 2617260 },
        { 2, 0, 0, 1, 3192102 }, { 2, 0, 1, 1, 4217024 },
        { 2, 0, 0, 2, 3002161 }, { 2, 0, 1, 2, 4353605 },
        { 2, 0, 0, 3, 4397247 }, { 2, 0, 1, 3, 5760662 },
        { 2, 1, 0, 0, 2518348 }, { 2, 1, 1, 0, 2593401 },
        { 2, 1, 0, 1, 3019043 }, { 2, 1, 1, 1, 3925519 },
        { 2, 1, 0, 2, 3072551 }, { 2, 1, 1, 2, 4436047 },
        { 2, 1, 0, 3, 4463245 }, { 2, 1, 1, 3, 5851958 },
    };
    unsigned i;
    for (i = 0; i < sizeof measured / sizeof measured[0]; i++) {
        struct rdp_time_registers r = screen(measured[i].cycle_type, measured[i].read, measured[i].z);
        const uint32_t depth_image[2] = { 0x3e000000u, DEPTH(measured[i].banks) };
        uint64_t ns, off;
        uint32_t loaded;
        rdp_time_command_cost(&r, depth_image, &loaded);
        ns = (uint64_t)rdp_time_command_cost(&r, full_rectangle, &loaded) * 16 / RDP_COST_CYCLE;
        off = ns > measured[i].ns ? ns - measured[i].ns : measured[i].ns - ns;
        if (off * 200 > measured[i].ns) {
            fprintf(stderr, "case %u: %u ns, measured %u\n", i, (unsigned)ns, measured[i].ns);
            assert(0);
        }
    }
}

static uint32_t cycles(struct rdp_time_registers r, const uint32_t *words)
{
    uint32_t loaded;
    return rdp_time_command_cost(&r, words, &loaded) / RDP_COST_CYCLE;
}

static void geometry(void)
{
    struct rdp_time_registers r = screen(0, 1, 3), fill = screen(3, 0, 0);
    /* Right-angled: (32,16) to (32,80) down the major edge, 64 pixels wide
     * at the bottom; the minor edge is one line, so ym = yl. */
    static const uint32_t triangle[8] = {
        0x08800000u | 80 * 4, (80u * 4) << 16 | 16 * 4,
        0, 0, 32u << 16, 0, 32u << 16, 1u << 16
    };
    uint32_t moved[8], area, whole;

    /* Half of its 64x64 box, half a pixel more a line, and 74 cycles a line,
     * which the 935/256 of a pixel hold too, spread over 320 pixels. */
    area = cycles(r, triangle);
    whole = (64 * 64 / 2 + 64 / 2) * (935 - 58) / 256 + 64 * 74;
    assert(area > whole * 97 / 100 && area < whole * 103 / 100);

    /* Off the right of the screen only the command is left. */
    memcpy(moved, triangle, sizeof moved);
    moved[4] = moved[6] = 400u << 16;
    assert(cycles(r, moved) == 4);
    /* Atomic mode idles the pipe behind a primitive that drew something. */
    r.other_modes[0] |= 1u << 23;
    assert(cycles(r, triangle) == area + 35 && cycles(r, moved) == 4);
    r.other_modes[0] &= ~(1u << 23);
    /* Lines above the scissor cost 8.6 cycles each and draw nothing, so they
     * neither idle the pipe nor wait for the bus. */
    r.scissor[0] |= 80u * 4;
    assert(cycles(r, triangle) == 4 + 64 * 86 / 10);
    r.scissor[0] = 0x2d000000u;
    memcpy(moved, triangle, sizeof moved);
    moved[0] = 0x08800000u | (-20 * 4 & 0x3fff);  /* from line -84 to -20 */
    moved[1] = (uint32_t)(-20 * 4 & 0x3fff) << 16 | (-84 * 4 & 0x3fff);
    assert(cycles(r, moved) == 4 + 64 * 86 / 10);
    {
        uint32_t loaded;
        const uint32_t cost = rdp_time_command_cost(&r, moved, &loaded);
        assert(rdp_time_exposed(&r, 0, moved, cost) == 0);
    }
    /* The upper half above it: only the wider lower half is drawn. */
    r.scissor[0] |= 48u * 4;
    whole = cycles(r, triangle);
    r.scissor[0] = 0x2d000000u;
    assert(whole > area / 2 && whole < area);
    /* A triangle that starts on the scissor's first line has none above it. */
    r.scissor[0] |= 16u * 4;
    assert(cycles(r, triangle) == area);
    r.scissor[0] = 0x2d000000u;
    /* From line -32 on, half of it above the picture; ending below it adds
     * nothing; and one that ends before it starts has no lines. */
    memcpy(moved, triangle, sizeof moved);
    moved[0] = 0x08800000u | 32 * 4;
    moved[1] = (32u * 4) << 16 | (-32 * 4 & 0x3fff);
    assert(cycles(r, moved) == whole);
    moved[0] = 0x08800000u | 300 * 4;
    moved[1] = (300u * 4) << 16 | 236 * 4;
    assert(cycles(r, moved) > 4 && rdp_time_walk(&r, moved) == 0);
    moved[0] = 0x08800000u | (-84 * 4 & 0x3fff);
    moved[1] = (uint32_t)(-84 * 4 & 0x3fff) << 16 | (-20 * 4 & 0x3fff);
    assert(cycles(r, moved) == 4);
    /* Half the lines of an interlaced scissor. */
    r.scissor[1] |= 1u << 25;
    assert(cycles(r, triangle) > area * 45 / 100 && cycles(r, triangle) < area * 55 / 100);

    /* Fill includes the last line. A console takes 198,854 to 200,494 Count
     * (0.75 of a cycle) for 1440 lines more of 320 pixels: Accu64 test 386. */
    {
        static const uint32_t clear[2] = { 0x36000000u | (319u * 4) << 12 | (239u * 4), 0 };
        static const uint32_t sliver[2] = { 0x36000000u | (4u * 4) << 12, (3u * 4) << 12 };
        const uint32_t cleared = cycles(fill, clear);
        assert(cleared * 6 > 198854 / .75 && cleared * 6 < 200494 / .75);
        fill.other_modes[0] |= 1u << 23; /* no span buffers to protect */
        assert(cycles(fill, clear) == cleared);
        /* Pixels 3 and 4 lie in two doublewords. */
        assert(cycles(fill, sliver) == 1 + 5);
    }
}

/* Narrow lines cost far more a pixel than a full-width rectangle: cycles a
 * line on consoles, from Accu64's lists of triangles `left` pixels wide at the
 * top and `right` at the bottom. One rate for all cannot meet every list; the
 * model is within a fifth of each. */
static void narrow_lines(void)
{
    static const struct { unsigned banks, read, z, rows, left, right; double cycles; } measured[] = {
        { 0, 0, 0,  80, 192,  0, 125.4 }, { 0, 1, 0,  80, 192, 0, 239.7 }, /* 1147 */
        { 0, 0, 0,  80,  96,  0,  77.0 }, { 0, 1, 0,  80,  96, 0, 141.4 }, /* 1152 */
        { 2, 0, 1,  64, 128,  0, 196.3 }, { 2, 1, 1,  64, 128, 0, 263.1 }, /* 1140 */
        { 2, 1, 1,  64,   0,  0,  52.3 },
        { 0, 1, 0, 108,   0,  0,  24.1 }, { 2, 1, 1, 108,  16, 0,  79.4 }, /* 1510, zero-width edges */
        { 2, 1, 3,  16,  64,  0, 222.2 }, { 2, 0, 3,  16,  64, 0, 166.5 }, /* 1131, 1132 */
        { 2, 1, 3,  16,  24, 24, 184.3 }, { 2, 1, 3,  16,  48, 48, 291.3 }, /* width and END cadence */
        { 1, 1, 3,  20,  20, 20, 166.5 },                                  /* 1510, TPD1 */
        { 0, 1, 0,  24,  96, 96, 217.0 }, { 0, 1, 0,  27, 108,  0, 142.7 }, /* 1437, R0E4 and R0E7: mean of 8 places */
    };
    unsigned i;
    for (i = 0; i < sizeof measured / sizeof measured[0]; i++) {
        struct rdp_time_registers r = screen(0, measured[i].read, measured[i].z);
        const unsigned rows = measured[i].rows, bottom = (16 + rows) * 4;
        const uint32_t depth_image[2] = { 0x3e000000u, DEPTH(measured[i].banks) };
        const uint32_t triangle[8] = {
            0x08800000u | bottom, bottom << 16 | 16 * 4, 8u << 16, 0, 8u << 16, 0,
            (8 + measured[i].left) << 16, 0u - ((measured[i].left - measured[i].right) << 16) / rows
        };
        uint32_t loaded;
        double line;
        rdp_time_command_cost(&r, depth_image, &loaded);
        line = (double)rdp_time_command_cost(&r, triangle, &loaded) / RDP_COST_CYCLE / rows;
        if (line < measured[i].cycles * .8 || line > measured[i].cycles * 1.2) {
            fprintf(stderr, "case %u: %.1f cycles a line, measured %.1f\n", i, line, measured[i].cycles);
            assert(0);
        }
    }
}

/* What a line costs beside its pixels, as a console has it from rectangles of
 * the same area: 32 lines of 4 pixels against 4 lines of 32 (sm64-lightning,
 * revision e1e6ebfb, docs/optimization-notes.md, "RDPLAB results"). */
static void the_fixed_part_of_a_line(void)
{
    static const struct { unsigned read, z; double cycles; } measured[] = { { 0, 0, 14 }, { 0, 3, 52 }, { 1, 3, 72 } };
    static const uint32_t narrow[4] = { 0x24000000u | (12u * 4) << 12 | 40 * 4, (8u * 4) << 12 | 8 * 4 };
    static const uint32_t wide[4] = { 0x24000000u | (40u * 4) << 12 | 12 * 4, (8u * 4) << 12 | 8 * 4 };
    for (unsigned i = 0; i < sizeof measured / sizeof measured[0]; i++) {
        struct rdp_time_registers r = screen(0, measured[i].read, measured[i].z);
        const double line = ((double)cycles(r, narrow) - cycles(r, wide)) / 28;
        if (line < measured[i].cycles - 2.5 || line > measured[i].cycles + 2.5) {
            fprintf(stderr, "read %u depth %u: a line costs %.1f, measured %.1f\n", measured[i].read, measured[i].z, line, measured[i].cycles);
            assert(0);
        }
    }
}

/* Depth followed at N64 speed (rdp/rdp_depth.h). */
static struct rdp_depth depth;

#define PRIMITIVE_DEPTH(z, dz) { 0x2e000000u, (z) << 16 | (dz) }
/* Texture Rectangle over the whole screen, whose depth is the primitive one. */
static const uint32_t whole_screen[4] = { 0x24000000u | (320u * 4) << 12 | 240 * 4, 0 };

static uint32_t at_depth(struct rdp_time_registers *r, uint32_t z, const uint32_t *words)
{
    const uint32_t set[2] = PRIMITIVE_DEPTH(z, 0);
    cycles(*r, set);
    return cycles(*r, words);
}

static struct rdp_time_registers deep_screen(unsigned cycle_type, unsigned read, unsigned z)
{
    static const uint32_t depth_image[2] = { 0x3e000000u, DEPTH(0) };
    struct rdp_time_registers r = screen(cycle_type, read, z);
    uint32_t loaded;
    rdp_depth_reset(&depth);
    r.depth = &depth;
    r.other_modes[1] |= 4; /* primitive depth */
    rdp_time_command_cost(&r, depth_image, &loaded);
    return r;
}

/* The depth image's own format keeps what it stores, and the order. */
static void depth_format(void)
{
    uint32_t stored, last = 0;
    for (stored = 0; stored < 0x4000; stored++) {
        const uint32_t z = rdp_depth_decode(stored);
        assert(rdp_depth_encode(z) == stored && z < 0x40000 && (!stored || z > last));
        last = z;
    }
    assert(last == 0x3ffff);
}

/* Full screens that pass the depth test against the same that fail it, and
 * lines that fail, on a console (sm64-lightning, revision e1e6ebfb,
 * docs/optimization-notes.md, "RDPLAB results"). */
static void failing_pixels(void)
{
    static const struct { unsigned cycle_type, read; double share; } measured[] = { { 0, 0, .48 }, { 0, 1, .59 }, { 1, 1, .71 } };
    static const uint32_t narrow[4] = { 0x24000000u | (16u * 4) << 12 | 40 * 4, (8u * 4) << 12 | 8 * 4 };
    static const uint32_t wide[4] = { 0x24000000u | (40u * 4) << 12 | 16 * 4, (8u * 4) << 12 | 8 * 4 };
    struct rdp_time_registers r;
    double line;
    for (unsigned i = 0; i < sizeof measured / sizeof measured[0]; i++) {
        double pass, fail;
        r = deep_screen(measured[i].cycle_type, measured[i].read, 3);
        pass = at_depth(&r, 0x1000, whole_screen);
        fail = at_depth(&r, 0x2000, whole_screen);
        assert(fabs(fail / pass - measured[i].share) < .01);
        assert(at_depth(&r, 0x0800, whole_screen) == pass);
    }
    r = deep_screen(0, 1, 3);
    at_depth(&r, 0x1000, whole_screen);
    line = ((double)at_depth(&r, 0x2000, narrow) - at_depth(&r, 0x2000, wide)) / 24;
    assert(fabs(line - 44) < 2.5);
}

/* Which pixels fail: those behind what was drawn before, in the picture that
 * was drawn there, and not those of the surface itself. */
static void what_the_depth_image_holds(void)
{
    static const uint32_t left_half[4] = { 0x24000000u | (160u * 4) << 12 | 240 * 4, 0 };
    static const uint32_t to_depth[2] = { 0x3f000000u | 2u << 19 | 319, DEPTH(0) };
    static const uint32_t to_color[2] = { 0x3f000000u | 2u << 19 | 319, 0x100000u };
    static const uint32_t far_away[2] = { 0x37000000u, 0xfffcfffcu };
    static const uint32_t clear[2] = { 0x36000000u | (319u * 4) << 12 | (239u * 4), 0 };
    static const uint32_t other_image[2] = { 0x3e000000u, 0x280000u };
    struct rdp_time_registers r = deep_screen(0, 0, 3), decal;
    const uint32_t pass = at_depth(&r, 0x1000, whole_screen), fail = at_depth(&r, 0x2000, whole_screen);
    uint32_t loaded, modes;

    r = deep_screen(0, 0, 3);
    at_depth(&r, 0x1000, left_half);
    {
        const uint32_t half = at_depth(&r, 0x2000, whole_screen);
        assert(half > (pass + fail) / 2 * 97 / 100 && half < (pass + fail) / 2 * 108 / 100);
    }
    /* Fill clears the depth image through the colour image's registers. */
    at_depth(&r, 0x1000, whole_screen);
    modes = r.other_modes[0];
    rdp_time_command_cost(&r, to_depth, &loaded);
    rdp_time_command_cost(&r, far_away, &loaded);
    r.other_modes[0] = 0x2f000000u | 3u << 20;
    rdp_time_command_cost(&r, clear, &loaded);
    r.other_modes[0] = modes;
    rdp_time_command_cost(&r, to_color, &loaded);
    assert(at_depth(&r, 0x2000, whole_screen) == pass);
    assert(at_depth(&r, 0x3000, whole_screen) == fail);
    /* Nothing is known of another image. */
    rdp_time_command_cost(&r, other_image, &loaded);
    assert(at_depth(&r, 0x3000, whole_screen) == pass);
    /* Without the update the image keeps what it held. */
    r = deep_screen(0, 0, 1);
    at_depth(&r, 0x1000, whole_screen);
    assert(depth.cell[10][10] == RDP_DEPTH_FAR);
    /* A decal passes on the surface it lies on and nowhere else. */
    r = deep_screen(0, 0, 3);
    at_depth(&r, 0x1000, whole_screen);
    decal = r;
    decal.other_modes[1] |= 3u << 10;
    assert(at_depth(&decal, 0x1000, whole_screen) == pass);
    assert(at_depth(&decal, 0x0800, whole_screen) == fail);
    /* Beside and below what is followed every pixel passes, and nothing is written. */
    r.scissor[1] = 0xfffu << 12 | 0xfffu;
    {
        static const uint32_t huge[4] = { 0x24000000u | 0xfffu << 12 | 0xfffu, 0 };
        at_depth(&r, 0x0100, huge);
        at_depth(&r, 0x3000, huge);
    }
}

/* A triangle's depth runs across it: the same one again passes nowhere behind
 * itself, and one that starts nearer and ends further away fails in part. */
static void triangle_depth(void)
{
    struct rdp_time_registers r = deep_screen(0, 0, 3);
    uint32_t flat[12] = { /* the left lower half of 256x256 from (0, 0), depth 0x10000 of 0x40000 */
        0x09800000u | 240 * 4, 240u * 4 << 16, 0, 0, 0, 0, 0, 1u << 16, 0x10000u << 13, 0, 0, 0
    };
    uint32_t behind[12], through[12], first, hidden, part;

    r.other_modes[1] &= ~4u;
    memcpy(behind, flat, sizeof flat);
    behind[8] = 0x18000u << 13;
    memcpy(through, flat, sizeof flat);
    through[8] = 0x0c000u << 13;  /* level with the other at the 120th pixel */
    through[9] = 0x4000u / 120 << 13;
    first = cycles(r, flat);
    hidden = cycles(r, behind);
    part = cycles(r, through);
    assert(hidden < first * 60 / 100 && hidden > first * 40 / 100);
    assert(part > hidden * 105 / 100 && part < first * 98 / 100);

    /* A slope passes in front of its own neighbours. */
    r = deep_screen(0, 0, 3);
    r.other_modes[1] &= ~4u;
    first = cycles(r, through);
    through[8] -= 1u << 13;
    assert(cycles(r, through) == first);
}

static void loads(void)
{
    struct rdp_time_registers r = screen(0, 0, 0);
    static const uint32_t tile[2] = { 0x34000000u, 7u << 24 | (31u * 4) << 12 | (31u * 4) }; /* 32x32 */
    static const uint32_t palette[2] = { 0x30000000u, 7u << 24 | (255u * 4) << 12 };
    r.texture_image = 0x3d000000u | 2u << 19;
    /* Sixteen Load Blocks of 128, 512 and 2048 bytes in place of as many Load
     * Syncs: what consoles take, in Count (Accu64 tests 1100 and 1128). */
    {
        static const struct { uint32_t bytes, least, most; } measured[] = {
            { 128, 711, 976 }, { 512, 2638, 3001 }, { 2048, 10344, 11017 },
        };
        unsigned int i;
        for (i = 0; i < 3; i++)
        {
            const uint32_t load[2] = { 0x33000000u, 7u << 24 | (measured[i].bytes / 2 - 1) << 12 };
            const double count = 16 * .75 * (cycles(r, load) - 25.);
            assert(count > measured[i].least && count < measured[i].most);
        }
    }
    /* A tile has the same rate and pays for each line's transaction. */
    {
        const uint32_t same[2] = { 0x33000000u, 7u << 24 | 1023u << 12 };
        const uint32_t lines = cycles(r, tile) - cycles(r, same);
        assert(lines >= 31 * 3 && lines <= 31 * 4);
    }
    assert(cycles(r, palette) == 1 + 1 + 256);
}

static void run_to(int type)
{
    assert(get_next_event_type() == type);
    g_cp0_regs[CP0_COUNT_REG] = get_event(type);
    gen_interrupt();
}

#define DP_PENDING (g_dev.r4300.mi.regs[MI_INTR_REG] & MI_INTR_DP)
#define BUSY (g_dev.dp.dpc_regs[DPC_STATUS_REG] & DPC_STATUS_PIPE_BUSY)
#define SCREEN { 0x2f000000u, 0 }, { 0x2d000000u, (320u * 4) << 12 | (240u * 4) }, { 0x3f10013fu, 0x100000u }
#define FULL { 0x36000000u | (320u * 4) << 12 | (240u * 4), 0 }
#define SYNC_FULL { 0x29000000u, 0 }
/* One rectangle in Count ticks (three quarters of an RCP cycle). */
#define FRAME_TICKS (1288089u / 1000 * 46875 / 1000)

static const uint32_t frame[][2] = { SCREEN, FULL, SYNC_FULL };

static void sync_full_waits_for_the_work(void)
{
    uint32_t due;
    reset();
    submit(frame, 5);
    assert(!DP_PENDING && BUSY);
    due = get_event(DP_INT) - 100;
    assert(due > FRAME_TICKS * 99 / 100 && due < FRAME_TICKS * 101 / 100);
    run_to(DP_INT);
    assert(DP_PENDING && !BUSY && !has_interrupt_event(DP_INT));

    /* The RDP works through a list as it arrives: what was sent earlier is
     * under way or done when the Sync Full comes. */
    reset();
    submit(frame, 4);
    assert(BUSY && !has_interrupt_event(DP_INT));
    g_cp0_regs[CP0_COUNT_REG] += FRAME_TICKS / 2;
    submit(frame + 4, 1);
    assert(get_event(DP_INT) - 100 <= due + 1);
}

/* A triangle's own words are read over the bus that the drawing uses, unless
 * they come from DMEM. */
static void triangles_are_read_from_rdram(void)
{
    static const uint32_t modes[][2] = { SCREEN, { 0x2f000000u, 0x70 } }; /* depth and colour read */
    static const struct { uint32_t op, words; } kinds[] = { { 0x08, 4 }, { 0x0f, 22 } };
    unsigned i, xbus, k;

    for (k = 0; k < 2; k++) {
        /* 12 lines of up to 12 pixels */
        const uint32_t triangle[44] = { kinds[k].op << 24 | 1u << 23 | 48, 48u << 16, 12u << 16, 0, 0, 0, 12u << 16, (uint32_t)-65536 };
        mclock_t took[2];
        double bus;

        for (xbus = 0; xbus < 2; xbus++) {
            reset();
            g_dev.dp.dpc_regs[DPC_STATUS_REG] |= xbus ? DPC_STATUS_XBUS_DMEM_DMA : 0;
            for (i = 0; i < 4; i++)
                rdp_time_command(modes[i]);
            for (i = 0; i < 1000; i++)
                rdp_time_command(triangle);
            rdp_time_list_end();
            took[xbus] = g_dev.dp.time.busy_until;
        }
        /* a doubleword a cycle and 3 for each 128 bytes, times the 247/256 of this mode */
        bus = (kinds[k].words * 1.035 + kinds[k].words / 16.0 * 3.04) * 247 / 256;
        assert(fabs((double)(took[0] - took[1]) / MCLOCK_PER_RCP / 1000 - bus) < 0.1);
    }
}

static void two_frames_queued(void)
{
    uint32_t first;
    reset();
    submit(frame, 5);
    first = get_event(DP_INT);
    submit(frame, 5);
    run_to(DP_INT);
    assert(DP_PENDING && BUSY);
    g_dev.r4300.mi.regs[MI_INTR_REG] &= ~MI_INTR_DP;
    assert(get_event(DP_INT) - first > FRAME_TICKS * 99 / 100);
    run_to(DP_INT);
    assert(DP_PENDING && !BUSY && !has_interrupt_event(DP_INT));
    assert(!warnings);

    /* Work behind the Sync Full keeps the pipe busy past its interrupt. */
    reset();
    submit(frame, 5);
    submit(frame, 4);
    run_to(DP_INT);
    assert(DP_PENDING && BUSY);
}

static uint32_t dpc(uint32_t reg)
{
    uint32_t value;
    read_dpc_regs(&g_dev.dp, 0x04100000 + reg * 4, &value);
    return value;
}

/* The counters run while there is work, stop with it, and are cleared alone. */
static void busy_counters(void)
{
    static const uint32_t with_load[][2] = {
        SCREEN, { 0x3d100000u, 0 }, { 0x33000000u, 7u << 24 | 2047u << 12 }, FULL, SYNC_FULL };
    const uint32_t screen_cycles = 1288089u / 16, load = 1758;
    uint32_t end, pipe;
    reset();
    submit(with_load, 7);
    end = get_event(DP_INT);
    assert(!dpc(DPC_PIPEBUSY_REG));
    g_cp0_regs[CP0_COUNT_REG] = 100 + 3000; /* 4000 RCP cycles */
    assert(dpc(DPC_PIPEBUSY_REG) == 4000 && dpc(DPC_BUFBUSY_REG) == 4000);
    /* 3.2 to 3.4 a doubleword on a console: Accu64 tests 1100, 1128 and 1510. */
    assert(dpc(DPC_TMEM_REG) > 512 * 3.2 && dpc(DPC_TMEM_REG) < 512 * 3.4);
    write_dpc_regs(&g_dev.dp, 0x0410000c, DPC_STATUS_CLR_PIPE_CTR, 0xffffffffu);
    assert(!dpc(DPC_PIPEBUSY_REG) && dpc(DPC_BUFBUSY_REG) == 4000);
    run_to(DP_INT);
    pipe = dpc(DPC_PIPEBUSY_REG);
    assert(pipe + 4000 > screen_cycles * 99 / 100 + load && pipe + 4000 < screen_cycles * 101 / 100 + load);
    /* Idle, and then new work: the gap is not counted. */
    g_cp0_regs[CP0_COUNT_REG] = end + 50000;
    assert(dpc(DPC_PIPEBUSY_REG) == pipe);
    submit(frame, 1);
    g_cp0_regs[CP0_COUNT_REG] += 50000;
    assert(dpc(DPC_PIPEBUSY_REG) == pipe + 1);
}

static void state_round_trip(void)
{
    unsigned char payload[RDP_TIME_SAVE_SIZE], again[RDP_TIME_SAVE_SIZE];
    struct rdp_time restored;
    static const uint32_t depth_image[][2] = { { 0x3e000000u, 0x240000u } };
    reset();
    submit(depth_image, 1);
    submit(frame, 5);
    submit(frame, 5);
    submit(frame, 4);
    assert(g_dev.dp.time.next_sync && g_dev.dp.time.open);
    rdp_time_save(&g_dev.dp.time, payload);
    memset(&restored, 0xff, sizeof restored);
    rdp_time_load_state(&restored, master_clock_now(), payload);
    rdp_time_save(&restored, again);
    assert(!memcmp(payload, again, sizeof payload));
    assert(!memcmp(&restored.registers, &g_dev.dp.time.registers, sizeof restored.registers));
    assert(restored.registers.color_address == 0x100000u && restored.registers.depth_address == 0x240000u);
    assert(restored.busy_until == g_dev.dp.time.busy_until && restored.next_sync == g_dev.dp.time.next_sync);
    assert(restored.sync_until && restored.sync_until == g_dev.dp.time.sync_until);
    assert(restored.work && restored.work == g_dev.dp.time.work && restored.exposed == g_dev.dp.time.exposed);
    assert(restored.exposed_cpu && restored.exposed_cpu == g_dev.dp.time.exposed_cpu);
    rdp_time_load_state(&restored, master_clock_now(), NULL);
    assert(!restored.busy_until && !restored.next_sync && !restored.open);
}

/* A damaged state must not stop the machine: exposed work of no length would
 * divide by zero at the next access to the bus. */
static void damaged_state(void)
{
    static const struct { unsigned at, bytes; unsigned char value; } damage[] = {
        { 76, 8, 0 },                  /* work */
        { 76, 8, 0xff },
        { 84, 8, 0xff },               /* exposed */
        { 92, 4, 0xff },               /* cost_exposed */
        { 100, 8, 0xff },              /* exposed_cpu */
        { 108, 4, 0xff },              /* cost_exposed_cpu */
    };
    unsigned i, list;
    for (i = 0; i < sizeof damage / sizeof damage[0]; i++)
        for (list = 0; list < 2; list++) {
            unsigned char payload[RDP_TIME_SAVE_SIZE];
            mclock_t end;
            reset();
            submit(frame, 5);
            rdp_time_save(&g_dev.dp.time, payload);
            end = g_dev.dp.time.busy_until;
            memset(payload + damage[i].at, damage[i].value, damage[i].bytes);
            if (list) /* no work in progress but what the state still counts */
                memset(payload + 76, 0, 16);
            rdp_time_load_state(&g_dev.dp.time, master_clock_now(), payload);
            if (list)
                rdp_time_list_end();
            rdp_time_bus(&g_dev.dp, 128, 0);
            rdp_time_held(&g_dev.dp, master_clock_now(), RDRAM_BUS_HELD_ROW);
            assert(g_dev.dp.time.busy_until >= end && g_dev.dp.time.busy_until - end < 3 * 1000);
            assert(g_dev.dp.time.exposed <= 2 * g_dev.dp.time.work);
            assert(g_dev.dp.time.exposed_cpu <= g_dev.dp.time.exposed);
        }

    /* Nor may the next list bring the work round to nothing. */
    {
        unsigned char payload[RDP_TIME_SAVE_SIZE];
        uint64_t added;
        reset();
        submit(frame, 5);
        added = g_dev.dp.time.work;
        submit(frame, 4);
        added = g_dev.dp.time.work - added;
        rdp_time_save(&g_dev.dp.time, payload);
        rdp_time_put64(payload + 76, 0 - added);
        rdp_time_load_state(&g_dev.dp.time, master_clock_now(), payload);
        submit(frame, 4);
        rdp_time_bus(&g_dev.dp, 128, 0);
        assert(g_dev.dp.time.work);
    }
}

/* Nor may the interrupt of a drawing wait for hours: 2^40 is 98 minutes. */
static void damaged_end(void)
{
    static const unsigned times[] = { 32, 40, 48, 68 }; /* busy_until, next_sync, counted, sync_until */
    unsigned i, sign;
    for (i = 0; i < 16; i++)
        for (sign = 0; sign < 2; sign++) {
            unsigned char payload[RDP_TIME_SAVE_SIZE];
            const uint64_t wrong = sign ? UINT64_C(1) << 63 : UINT64_C(1) << 40;
            unsigned k, waits = 0;
            uint32_t start;
            reset();
            submit(frame, 5);
            submit(frame, 5);
            rdp_time_save(&g_dev.dp.time, payload);
            for (k = 0; k < 4; k++)
                if (i >> k & 1)
                    rdp_time_put64(payload + times[k], wrong);
            rdp_time_load_state(&g_dev.dp.time, master_clock_now(), payload);
            start = g_cp0_regs[CP0_COUNT_REG];
            while (has_interrupt_event(DP_INT)) {
                assert(++waits < 8);
                run_to(DP_INT);
            }
            assert(DP_PENDING && !BUSY);
            /* Count runs at a quarter of the master clock. */
            assert(g_cp0_regs[CP0_COUNT_REG] - start <= (RDP_TIME_SAVE_FAR >> 2) + 1);
        }
    /* The clock itself can be damaged: a drawing that ends soon after a time before zero. */
    {
        const mclock_t now = -((mclock_t)1 << 59);
        unsigned char payload[RDP_TIME_SAVE_SIZE] = { 0 };
        struct rdp_time loaded;
        rdp_time_put64(payload + 32, (uint64_t)(now + 300000));
        rdp_time_load_state(&loaded, now, payload);
        assert(loaded.busy_until <= now + RDP_TIME_SAVE_FAR && loaded.counted <= loaded.busy_until);
    }
}

/* The dearest mode there is, exposed to a VI that reads the same bank: a long
 * list takes as long as the same draws in a list each. */
static void a_long_list_takes_its_time(void)
{
    static const uint32_t setup[][2] = {
        { 0x3f000000u | 2u << 19 | 319, 0x100000u }, { 0x3e000000u, 0x140000u },
        { 0x2d000000u, (320u * 4) << 12 | 240 * 4 }, { 0x2f000000u, 7u << 4 } };
    static uint32_t draws[200][2];
    mclock_t took[2];
    unsigned i, single;
    for (i = 0; i < 200; i++)
        memcpy(draws[i], full_rectangle, sizeof draws[i]);
    for (single = 0; single < 2; single++) {
        reset();
        vi_share = 7462;
        g_dev.vi.regs[VI_ORIGIN_REG] = 0x100000u;
        submit(setup, 4);
        for (i = 0; i < 200; i += single ? 1 : 200)
            submit(draws + i, single ? 1 : 200);
        took[single] = g_dev.dp.time.busy_until - master_clock_now();
    }
    assert(took[0] > took[1] / 1000 * 999 && took[0] < took[1] / 1000 * 1001);
}

/* What 262 rows of 320 bytes that the RSP reads cost a drawing with colour read,
 * with and without the depth update: Accu64 test 1162, in Count. The other
 * modes are in proportion to the timing tests' slowdown from the VI off to the
 * VI on, every image in its own bank. */
static void the_bus_holds_drawing_up(void)
{
    static const struct { unsigned cycle_type, depth, read; double off, on; } measured[] = {
        { 0, 0, 0, 1.2879956, 1.2955808 }, { 0, 0, 1, 2.6168881, 2.7849509 },
        { 1, 0, 0, 2.5182880, 2.5317828 }, { 1, 0, 1, 2.5933406, 2.6821616 },
        { 0, 2, 0, 3.6108570, 3.9302227 }, { 0, 2, 1, 4.4941924, 4.9552894 },
        { 1, 2, 0, 3.4344351, 3.8356241 }, { 1, 2, 1, 4.4451813, 4.8550267 },
    };
    const double rows = 262 * (40 * RDP_BUS_WORD + 3 * RDP_BUS_READ) / 256. * .75 / 256;
    const double whole = rdp_bus_exposure[0][0][2][1], part = rdp_bus_exposure[0][0][1][1];
    unsigned i;
    assert(whole * rows > 9445 && whole * rows < 9736 && part * rows > 6445 && part * rows < 6708);
    for (i = 0; i < sizeof measured / sizeof measured[0]; i++) {
        const double slowdown = (1 - measured[i].off / measured[i].on) / (1 - 4.4941924 / 4.9552894);
        const uint16_t (*ours)[2] = rdp_bus_exposure[0][measured[i].cycle_type];
        const double wanted = whole * slowdown;
        assert(ours[measured[i].depth][measured[i].read] > wanted - 1.5 && ours[measured[i].depth][measured[i].read] < wanted + 1.5);
        if (measured[i].depth)
            assert(ours[1][measured[i].read] > wanted * part / whole - 1.5 && ours[1][measured[i].read] < wanted * part / whole + 1.5);
    }
}

/* DMA rows of the RSP while a frame is drawn put its Sync Full off, by their
 * bus time times what the frame's mode suffers from it. */
static uint32_t frame_end(unsigned z_and_read, unsigned rows, uint32_t at)
{
    const uint32_t commands[][2] = { SCREEN, { 0x2f000000u, z_and_read }, { 0x3e000000u, 0x240000u }, FULL, SYNC_FULL };
    unsigned i;
    reset();
    g_dev.vi.regs[VI_ORIGIN_REG] = 0x380000u;
    submit(commands, 7);
    g_cp0_regs[CP0_COUNT_REG] = at;
    for (i = 0; i < rows; i++)
        rdp_time_bus(&g_dev.dp, 128, 0);
    while (!DP_PENDING)
        run_to(DP_INT);
    assert(!BUSY && !has_interrupt_event(DP_INT));
    return g_cp0_regs[CP0_COUNT_REG];
}

static void rsp_dma_holds_drawing_up(void)
{
    static const struct { unsigned mode, exposure; } modes[] = { { 0, 15 }, { 1u << 6 | 3u << 4, 247 } };
    unsigned i;
    for (i = 0; i < 2; i++) {
        const uint32_t alone = frame_end(modes[i].mode, 0, 5000);
        const double row = (16 * RDP_BUS_WORD + RDP_BUS_READ) / 256.;
        const double wanted = 1000 * row * modes[i].exposure / 256 * 3 / 4; /* in Count */
        const double got = frame_end(modes[i].mode, 1000, 5000) - (double)alone;
        assert(got > wanted * .99 - 1 && got < wanted * 1.01 + 1);
        /* Nothing is being drawn any more: the next frame takes as long. */
        rdp_time_bus(&g_dev.dp, 128, 1);
        assert(frame_end(modes[i].mode, 0, 5000) == alone);
    }

    /* Two frames queued: both end later, and each has its interrupt. */
    {
        const double late = 1000 * (16 * RDP_BUS_WORD + RDP_BUS_READ) / 256. * 15 / 256 * 3 / 4;
        uint32_t first, second;
        reset();
        submit(frame, 5);
        first = get_event(DP_INT);
        submit(frame, 5);
        for (i = 0; i < 1000; i++)
            rdp_time_bus(&g_dev.dp, 128, 0);
        run_to(DP_INT);
        assert(!DP_PENDING && BUSY);
        run_to(DP_INT);
        assert(DP_PENDING && BUSY && g_cp0_regs[CP0_COUNT_REG] > first + late * .99 - 1);
        second = g_cp0_regs[CP0_COUNT_REG];
        g_dev.r4300.mi.regs[MI_INTR_REG] &= ~MI_INTR_DP;
        run_to(DP_INT);
        assert(DP_PENDING && !BUSY && !has_interrupt_event(DP_INT));
        assert(g_cp0_regs[CP0_COUNT_REG] - second > FRAME_TICKS * 99 / 100 && !warnings);
    }
}

/* A picture on the screen: its lines take 7,462/65,536 of the bus in test 1162
 * (emu_unit_vi_raster_test has that sum), which draws what takes 7,611 to 7,699
 * Count without it. With it, it is 8,500 to 8,653, and 13,513 to 15,556 more
 * with 320 to 345 rows of the RSP. Nothing here is fitted to those. */
static double tail(uint32_t share, unsigned rows)
{
    static const uint32_t draw[][2] = { SCREEN, { 0x2f000000u, 1u << 6 | 3u << 4 }, { 0x3e000000u, 0x240000u },
        { 0x36000000u | (320u * 4) << 12 | 7 * 4, 0 }, SYNC_FULL };
    unsigned i;
    reset();
    vi_share = share;
    g_dev.vi.regs[VI_ORIGIN_REG] = 0x380000u;
    submit(draw, 7);
    for (i = 0; i < rows; i++) {
        rdp_time_bus(&g_dev.dp, 128, 0);
        rdp_time_bus(&g_dev.dp, 128, 0);
        rdp_time_bus(&g_dev.dp, 64, 0);
    }
    while (!DP_PENDING)
        run_to(DP_INT);
    return g_cp0_regs[CP0_COUNT_REG] - 100.;
}

static void the_picture_takes_its_share(void)
{
    const double alone = tail(0, 0), beside = tail(7462, 0);
    const double few = tail(7462, 320) - beside, many = tail(7462, 345) - beside;
    assert(beside / alone > 8500. / 7699 && beside / alone < 8653. / 7611);
    assert(few > 13000 && many > 13513 && many < 15556);

    /* Only while its lines are read, here from the middle of the work on. */
    {
        uint32_t end, with;
        reset();
        submit(frame, 5);
        end = get_event(DP_INT) - 100;
        reset();
        vi_share = VI_BUS_ALL / 4 * 3;
        vi_from = mclock_from_count(100 + end / 2) + (master_clock_now() - mclock_from_count(100));
        submit(frame, 5);
        with = get_event(DP_INT) - 100;
        assert(with > end + 1000 && with < end * 11 / 10);
    }
}

/* The CPU misses a cache while the RDP draws, as in Accu64's CRP1 to CRP3
 * (rdp-raster.md there): sixteen draws of 96x224 pixels that read the colour and
 * have no depth, under a visible picture. The drawing without the misses took
 * 671,523 to 672,394 Count; here it is made as long as that with more lines, so
 * that as many misses fall into it. */
struct misses
{
    unsigned burst, period, step, count; /* `burst` in each `period` Count, `step` apart */
    enum cpu_bus_access kind;
    uint32_t bytes;
    int dirty;           /* the line of the miss before is written back */
    uint32_t line[2];    /* read in turns */
};

static uint32_t drawing_beside(const struct misses *m)
{
    static const uint32_t setup[][2] = { SCREEN, { 0x2f000000u, 1u << 6 }, { 0x3e000000u, 0x240000u } };
    static const uint32_t draw[][2] = { { 0x36000000u | (112u * 4) << 12 | 232 * 4, 16u * 4 << 12 | 8 * 4 } };
    static const uint32_t rest[][2] = { { 0x36000000u | (112u * 4) << 12 | 12 * 4, 16u * 4 << 12 | 8 * 4 }, SYNC_FULL };
    unsigned i, slot = 0;
    reset();
    vi_share = 7462 * 240 / 262;
    g_dev.vi.regs[VI_ORIGIN_REG] = 0x380000u;
    submit(setup, 5);
    for (i = 0; i < 17; i++)
        submit(draw, 1);
    submit(rest, 2);
    while (!DP_PENDING) {
        const uint32_t due = slot < m->count ? 100 + slot / m->burst * m->period + slot % m->burst * m->step : UINT32_MAX;
        if (due < get_event(DP_INT)) {
            g_cp0_regs[CP0_COUNT_REG] = due;
            cpu_time_bus_wait(m->kind, m->line[slot & 1], m->bytes, 0);
            if (m->dirty)
                cpu_time_bus_wait(CPU_BUS_LINE_WRITE, m->line[~slot & 1], m->bytes, 0);
            slot++;
        }
        else
            run_to(DP_INT);
    }
    assert(!BUSY && !has_interrupt_event(DP_INT) && !warnings);
    return g_cp0_regs[CP0_COUNT_REG] - 100;
}

#define CRP1(kind, bytes, dirty) { 26, 1536, 48, UINT32_MAX, kind, bytes, dirty, { 0x422800u, 0x424800u } }
#define CRP2(second)             { 1, 48, 0, 1024, CPU_BUS_DCACHE_FILL, 16, 0, { 0x422800u, second } }
#define CRP3(dirty, second)      { 1, 96, 0, 1024, CPU_BUS_DCACHE_FILL, 16, dirty, { 0x422800u, second } }
#define ONE_BANK  0x424800u /* another row of the first line's bank */
#define TWO_BANKS 0x624800u /* a row that stays open, as the first line's does */

/* One access in each `period` Count beside a list that draws the same shape over
 * and over, in the modes and at the addresses of three console tests:
 *  - Accu64 #1510 parameter 1 (graphics-scheduling.md there): shaded triangles
 *    of 160x32 with depth and colour read, everything in the second megabyte, a
 *    halfword read each 384 Count. It took 62,476 to 69,095 Count longer with
 *    the halfword in another megabyte and 104,431 to 110,607 with it in the
 *    colour image. How long it drew is inferred: 176 triangles against 32 were
 *    2,930,234 Count, and 64 more follow either, so 4.23 to 4.88 million.
 *  - NZC1 to NZC3 (rdp-texture.md there): textured triangles of 96x24, colour
 *    read and no depth, a word or a halfword each 384 Count. A read of another
 *    page in the colour's megabyte took 11,536 to 13,086 there, more than here.
 *  - sm64-lightning's lab ROM (its optimization-notes.md, "Per MB"): rectangles
 *    of 320x192 with depth and no colour read, no picture, line misses. It gives
 *    no ranges; 5% each way is ours.
 * The bounds are RCP cycles of drawing for each access. */
struct single
{
    const char *name;
    uint32_t modes, color, depth, scan, shape[2];
    unsigned shapes, period;
    enum cpu_bus_access kind;
    uint32_t line[2];
    double low, high;
};

static uint32_t drawing_beside_one(const struct single *t, int with, unsigned *accesses)
{
    const uint32_t setup[][2] = { { 0x3f10013fu, t->color }, { 0x3e000000u, t->depth },
        { 0x2d000000u, (320u * 4) << 12 | 240 * 4 }, { 0x2f000000u, t->modes } };
    const uint32_t draw[][2] = { { 0x36000000u | t->shape[0] * 4 << 12 | t->shape[1] * 4, 0 } }, end[][2] = { SYNC_FULL };
    unsigned i;
    reset();
    vi_share = t->scan ? 7462 * 240 / 262 : 0;
    g_dev.vi.regs[VI_ORIGIN_REG] = t->scan;
    submit(setup, 4);
    for (i = 0; i < t->shapes; i++)
        submit(draw, 1);
    submit(end, 1);
    *accesses = 0;
    while (!DP_PENDING) {
        const uint32_t due = with ? 100 + *accesses * t->period : UINT32_MAX;
        if (due < get_event(DP_INT)) {
            g_cp0_regs[CP0_COUNT_REG] = due;
            cpu_time_bus_wait(t->kind, t->line[*accesses & 1], t->kind == CPU_BUS_READ ? 4 : 16, 0);
            ++*accesses;
        }
        else
            run_to(DP_INT);
    }
    return g_cp0_regs[CP0_COUNT_REG] - 100;
}

static void single_accesses_hold_drawing_up(void)
{
#define LOBES    1u << 6 | 3u << 4, 0x1dd820u, 0x1ee020u, 0x1fe800u, { 160, 32 }, 240, 384, CPU_BUS_READ
#define PLAIN    1u << 6, 0x3c8020u, 0x4c0020u, 0x680000u, { 96, 24 }, 96, 384, CPU_BUS_READ
#define LAYERS   3u << 4, 0x300000u, 0x40000u, 0, { 320, 192 }, 8, 60, CPU_BUS_DCACHE_FILL
    static const struct single console[] = {
        { "#1510, another bank", LOBES, { 0x5ecfecu, 0x5ecfecu }, 6.5, 8.3 },
        { "#1510, the colour's bank", LOBES, { 0x1ecfecu, 0x1ecfecu }, 10.8, 13.0 },
        { "NZC1, another bank", PLAIN, { 0x5c99e0u, 0x5c99e0u }, 5.9, 7.3 },
        { "NZC1, the colour's bank", PLAIN, { 0x3c99e0u, 0x3c99e0u }, 12.1, 13.4 },
        { "sm64-lightning, another bank", LAYERS, { 0x110000u, 0x118000u }, 9.6 * .95, 9.6 * 1.05 },
        { "sm64-lightning, the depth's bank", LAYERS, { 0x60000u, 0x68000u }, 13.1 * .95, 13.1 * 1.05 },
        { "sm64-lightning, the colour's bank", LAYERS, { 0x360000u, 0x368000u }, 14.1 * .95, 14.1 * 1.05 },
    };
    unsigned i;
    for (i = 0; i < sizeof console / sizeof console[0]; i++) {
        unsigned accesses;
        const uint32_t alone = drawing_beside_one(&console[i], 0, &accesses);
        const uint32_t with = drawing_beside_one(&console[i], 1, &accesses);
        const double each = (with - alone) * 4. / 3 / accesses;
        printf("%s: %.2f cycles for each of %u (%.1f to %.1f)\n", console[i].name, each, accesses, console[i].low, console[i].high);
        fflush(stdout);
        assert(each >= console[i].low && each <= console[i].high);
    }
}

static void cpu_misses_hold_drawing_up(void)
{
    /* How much later the interrupt came than with the misses of `beside`, or
     * than without any. CRP3's ranges are what both of its places have. Some
     * figures are close to the edge: a change to how long drawing takes can
     * move one out without being wrong. */
    static const struct { const char *name; struct misses with, beside; uint32_t low, high; } console[] = {
        { "CRP1, instruction lines", CRP1(CPU_BUS_ICACHE_FILL, 32, 0), { 0 }, 125944, 130568 },
        { "CRP1, data lines", CRP1(CPU_BUS_DCACHE_FILL, 16, 0), { 0 }, 121336, 124424 },
        { "CRP1, data lines written back", CRP1(CPU_BUS_DCACHE_FILL, 16, 1), { 0 }, 145912, 150535 },
        { "CRP2, rows opened", CRP2(ONE_BANK), { 0 }, 8186, 10888 },
        { "CRP2, rows open", CRP2(TWO_BANKS), { 0 }, 6010, 7432 },
        { "CRP3, written back, rows opened", CRP3(1, ONE_BANK), CRP3(0, ONE_BANK), 1784, 2311 },
        { "CRP3, written back, rows open", CRP3(1, TWO_BANKS), CRP3(0, TWO_BANKS), 3320, 3719 },
        { "CRP2, rows opened against open", CRP2(ONE_BANK), CRP2(TWO_BANKS), 1393, 3983 },
        { "CRP3, written back, the same", CRP3(1, ONE_BANK), CRP3(1, TWO_BANKS), 1395, 4367 },
    };
    static const struct misses none = { 0 };
    uint32_t alone;
    unsigned i;

    reset();
    cpu_time_driving = 1;
    g_dev.sp.timeslice = g_dev.vi.device_time = 1;
    rdram_bus_attach();
    assert(cpu_time_bus_wait);
    alone = drawing_beside(&none);
    assert(alone > 671948 * .99 && alone < 671948 * 1.01);
    for (i = 0; i < sizeof console / sizeof console[0]; i++) {
        const uint32_t late = drawing_beside(&console[i].with) - drawing_beside(&console[i].beside);
        printf("%s: %u Count later (%u to %u)\n", console[i].name, late, console[i].low, console[i].high);
        fflush(stdout);
        assert(late >= console[i].low && late <= console[i].high);
    }

    /* A line beside the scanout costs what it does where it opens its row,
     * though the CPU's last access was to that row; beside the picture or the
     * depth more, since the drawing opens its own row again as well. */
    {
        static const uint32_t image[] = { 0x3a0000u, 0x140000u, 0x240000u };
        const struct misses opened = CRP2(ONE_BANK);
        const uint32_t beside_none = drawing_beside(&opened);
        for (i = 0; i < 3; i++) {
            const struct misses shared = { 1, 48, 0, 1024, CPU_BUS_DCACHE_FILL, 16, 0, { image[i], image[i] + 0x400 } };
            assert(i ? drawing_beside(&shared) > beside_none : drawing_beside(&shared) == beside_none);
        }
    }
    single_accesses_hold_drawing_up();

    /* An access that gets the bus when the drawing is over delays nothing,
     * though the one queued DP_INT is still to come. */
    reset();
    submit(frame, 5);
    {
        const mclock_t end = g_dev.dp.time.busy_until;
        cpu_time_bus_wait(CPU_BUS_READ, 0x420000u, 4, (uint32_t)((end - master_clock_now()) / MCLOCK_PER_PCLOCK) + 1);
        assert(g_dev.dp.time.busy_until == end && g_dev.dp.time.sync_until == end);
    }
    cpu_time_driving = 0;
    rdram_bus_attach();
    assert(!cpu_time_bus_wait);
}

/* A title whose graphics tasks take at least a field: the later of the two. */
static void title_floor(void)
{
    uint32_t due;
    reset();
    submit(frame, 5);
    due = get_event(DP_INT);
    reset();
    ROM_PARAMS.rdp_field_floor = 1;
    rdp_graphics_task_started(0);
    submit(frame, 5);
    assert(get_event(DP_INT) == 100 + FIELD && !has_interrupt_event(RDP_FLOOR_INT));
    run_to(DP_INT);
    assert(DP_PENDING && !BUSY);

    reset();
    rdp_graphics_task_started(0);
    g_cp0_regs[CP0_COUNT_REG] = FIELD;
    submit(frame, 5);
    assert(get_event(DP_INT) == due - 100 + FIELD);
    ROM_PARAMS.rdp_field_floor = 0;
}

/* Full speed follows no depth and holds no memory for it, also in the titles
 * whose drawing takes time there; N64 speed does from the first command on. */
static void depth_only_at_n64_speed(void)
{
    static const uint32_t command[2] = { 0x3e000000u, DEPTH(0) };
    for (unsigned n64 = 0; n64 < 2; n64++) {
        reset();
        g_dev.sp.timeslice = n64;
        rdp_time_command(command);
        assert(!g_dev.dp.time.registers.depth == !n64);
        assert(!rdp_depth_followed() == !n64);
    }
    rdp_depth_followed()->cell[3][3] = 5;
    poweron_rdp(&g_dev.dp);
    assert(rdp_depth_followed()->cell[3][3] == RDP_DEPTH_FAR);
    rdp_depth_free();
    g_dev.sp.timeslice = 0;
}

int main(void)
{
    depth_format();
    failing_pixels();
    what_the_depth_image_holds();
    triangle_depth();
    depth_only_at_n64_speed();
    rectangles_take_what_a_console_takes();
    geometry();
    narrow_lines();
    the_fixed_part_of_a_line();
    loads();
    the_bus_holds_drawing_up();
    rsp_dma_holds_drawing_up();
    the_picture_takes_its_share();
    cpu_misses_hold_drawing_up();
    sync_full_waits_for_the_work();
    triangles_are_read_from_rdram();
    two_frames_queued();
    busy_counters();
    state_round_trip();
    damaged_state();
    damaged_end();
    a_long_list_takes_its_time();
    title_floor();
    return 0;
}

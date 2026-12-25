/* Completed plugin tasks run inside a CPU register store. Their break IRQ
 * must wait for SP_INT, while software-raised and older IRQs stay pending. */
#undef NDEBUG
#include <assert.h>
#include <stdarg.h>
#include <stdio.h>
#include <boolean.h>
#include <stdint.h>
#include <string.h>
#include "api/m64p_types.h"
#include "main/device.h"
#include "main/rom.h"
#include "plugin/plugin.h"
#include "rdp/rdp_core.h"
#include "rsp/rsp_state.h"
#include "r4300/cp0_private.h"
#include "r4300/exception.h"
#include "r4300/interrupt.h"
#include "r4300/r4300.h"
#include "r4300/tlb.h"

struct device g_dev;
rom_params ROM_PARAMS;
rsp_plugin_functions rsp;
gfx_plugin_functions gfx;
void poweron_fb(struct fb *fb) { (void)fb; }
uint32_t g_cp0_regs[CP0_REGS_COUNT];
unsigned int tlb_extended_entries;
void tlb_change_addressing(uint32_t status) { g_cp0_regs[CP0_STATUS_REG] = status; }
uint32_t g_cp0_regs_hi[CP0_REGS_COUNT];
uint32_t cp0_upper_half_of(unsigned reg, uint32_t low) { (void)reg; (void)low; return 0; }
struct precomp_instr *PC;
uint32_t skip_jump, next_interrupt, last_addr;
unsigned int count_per_op = 2, r4300emu = CORE_INTERPRETER;
int stop, reset_hard_job, g_gs_vi_counter;
tlb tlb_e[32];
uint32_t tlb_LUT_r[0x100000];

static struct precomp_instr current;
static unsigned exceptions, runs;
static enum { COMPLETE, SOFTWARE_IRQ, HALT_ONLY, SELF_HALT_IRQ, INCOMPLETE, YIELD_ONCE, ENDLESS, WAITS_FOR_RDP, HOLDS_LIST } task;

static int full_sync; /* The task's drawing ends in this run. */
static unsigned warnings;
static char last_warning[256];
void DebugMessage(int level, const char *message, ...)
{
    va_list args;
    if (level != M64MSG_WARNING)
        return;
    ++warnings;
    va_start(args, message);
    vsnprintf(last_warning, sizeof last_warning, message, args);
    va_end(args);
}
void cp0_update_count(void) {}
uint32_t *r4300_cp0_regs(void) { return g_cp0_regs; }
uint32_t *r4300_pc(void) { return &current.addr; }
/* The real one raises the refill exception for a page without a TLB entry. Here every use counts as one. */
uint32_t virtual_to_physical_address(struct r4300_core *r4300, uint32_t address, int w) { (void)r4300; (void)address; (void)w; ++exceptions; return 0; }
void interrupt_exception(void) { ++exceptions; g_cp0_regs[CP0_STATUS_REG] |= CP0_STATUS_EXL; }
void generic_jump_to(uint32_t address) { current.addr = address; }
void invalidate_r4300_cached_code(uint32_t address, size_t size) { (void)address; (void)size; }
void init_blocks(void) {}
void free_blocks(void) {}
void reset_hard(void) {}
int retro_return(bool flipping) { (void)flipping; return 0; }
void pifbootrom_hle_execute(struct device *dev) { (void)dev; }
int vi_vertical_interrupt_event(struct vi_controller *vi) { (void)vi; return 1; }
void vi_restart(struct vi_controller *vi) { (void)vi; }
#define FIELD 700000u
unsigned int vi_field_count(const struct vi_controller *vi) { (void)vi; return FIELD; }
uint32_t vi_bus_share(const struct vi_controller *vi, mclock_t when, mclock_t *until) { (void)vi; *until = when + 1000000000; return 0; }
void si_end_of_dma_event(struct si_controller *si) { (void)si; }
void si_drop_transfer(struct si_controller *si) { (void)si; }
void pi_end_of_dma_event(struct pi_controller *pi) { (void)pi; }
void ai_end_of_dma_event(struct ai_controller *ai) { (void)ai; }
void protect_framebuffers(struct rdp_core *dp) { (void)dp; }
void unprotect_framebuffers(struct rdp_core *dp) { (void)dp; }
void new_frame(void) {}
void mi_repeat_mode_changed(struct r4300_core *r4300) { (void)r4300; }

static unsigned last_budget;

static unsigned int CALL run_task(unsigned int cycles)
{
    struct rsp_core *sp = &g_dev.sp;
    ++runs;
    last_budget = cycles;
    if (task == ENDLESS)
        return RSP_TASK_SPENT;
    if (task == WAITS_FOR_RDP && (g_dev.dp.dpc_regs[DPC_STATUS_REG] & DPC_STATUS_FREEZE))
        return RSP_TASK_NEEDS_RDP;
    /* Microcode may reuse the task descriptor in DMEM before returning. */
    sp->mem[0xfc0 / 4] = 0xdeadbeef;
    if (task == HOLDS_LIST)
    {
        rsp_write_dpc(DPC_START_REG, 0x100);
        rsp_write_dpc(DPC_END_REG, 0x200);
    }
    else if (full_sync && g_dev.dp.device_time)
        rdp_time_sync_full();
    else if (full_sync)
        g_dev.r4300.mi.regs[MI_INTR_REG] |= MI_INTR_DP;
    if (task == HALT_ONLY || task == SELF_HALT_IRQ)
        sp->regs[SP_STATUS_REG] |= SP_STATUS_HALT;
    else if (task != INCOMPLETE && !(task == YIELD_ONCE && runs == 1))
        sp->regs[SP_STATUS_REG] |= SP_STATUS_HALT | SP_STATUS_BROKE | SP_STATUS_TASKDONE;
    if (task == SOFTWARE_IRQ || task == SELF_HALT_IRQ ||
        ((task == COMPLETE || task == WAITS_FOR_RDP) && (sp->regs[SP_STATUS_REG] & SP_STATUS_INTR_BREAK)))
        g_dev.r4300.mi.regs[MI_INTR_REG] |= MI_INTR_SP;
    return 0;
}

/* The renderer reads a list that ends in a Sync Full. */
static void read_list(void)
{
    g_dev.dp.dpc_regs[DPC_CURRENT_REG] = g_dev.dp.dpc_regs[DPC_END_REG];
    if (g_dev.dp.device_time)
        rdp_time_sync_full();
    else
        g_dev.r4300.mi.regs[MI_INTR_REG] |= MI_INTR_DP;
}

static void run_slice(unsigned budget) { run_task(budget); }

/* The plugin's register file, as the savestate and power-on hooks see it. */
static struct rsp_arch_state plugin_state;
static unsigned plugin_resets;
static int get_plugin_state(struct rsp_arch_state *state) { *state = plugin_state; return 1; }
static void set_plugin_state(const struct rsp_arch_state *state) { plugin_state = *state; ++plugin_resets; }

static void reset(void)
{
    memset(&g_dev, 0, sizeof g_dev);
    memset(g_cp0_regs, 0, sizeof g_cp0_regs);
    g_cp0_regs[CP0_COUNT_REG] = 100;
    g_cp0_regs[CP0_STATUS_REG] = UINT32_C(0x0400); /* IM2 set, interrupts disabled. */
    current.addr = 0x80001000;
    PC = &current;
    exceptions = runs = 0;
    stop = reset_hard_job = skip_jump = 0;
    init_interrupt();
    remove_event(SPECIAL_INT);
    rsp.getState = get_plugin_state;
    rsp.setState = set_plugin_state;
    init_rsp(&g_dev.sp, &g_dev.r4300, &g_dev.dp, &g_dev.ri, 0);
    g_dev.dp.r4300 = &g_dev.r4300;
    poweron_rsp(&g_dev.sp);
    g_dev.sp.mem[0xfc0 / 4] = 2;
    g_dev.r4300.mi.regs[MI_INTR_MASK_REG] = MI_INTR_SP;
    rsp.doRspCycles = run_task;
    rsp.runSlice = run_slice;
    task = COMPLETE;
    full_sync = 0;
    ROM_PARAMS.rdp_field_floor = 0;
}

/* Boot code whose console test has failed, as a state from default play holds
 * it: the task enters the DPC_CLOCK trap, which sets the register a resumed
 * task writes to SP_STATUS. */
static uint32_t rdram[0x100];
static void load_failed_boot_code(void)
{
    static const uint32_t choice_and_trap[] = {
        0x08000440, 0x8c11ffc4, 0x08000443, 0x8c11ffc4, 0x40102000, 0x32104000,
        0x16000008, 0x40106000, 0x32011fff, 0x14200003, 0x3201007f, 0x40904800,
        0x340200c0, 0x1020ffeb, 0x00100882, 0x00118f80, 0x06310005
    };
    uint32_t *imem = &g_dev.sp.mem[0x1000 / 4];
    memset(rdram, 0, sizeof rdram);
    g_dev.ri.rdram.dram = rdram;
    memcpy(imem, &choice_and_trap[2], 8);
    memcpy(&imem[0xf0 / 4], choice_and_trap, sizeof choice_and_trap);
    g_dev.sp.mem[0xfc8 / 4] = 0x200;
    memcpy(&rdram[0x200 / 4], imem, 0x180);
}

static void test_task_on_the_clock_skips_the_failed_console_trap(void)
{
    const uint32_t passed = 0x08000440, failed = 0x08000443;

    for (int slice = 0; slice < 2; ++slice) {
        reset();
        g_dev.sp.timeslice = slice;
        load_failed_boot_code();
        write_rsp_regs(&g_dev.sp, 0x10, 0x125, UINT32_MAX);
        assert(g_dev.sp.mem[0x1000 / 4] == (slice ? passed : failed));
        assert(rdram[0x200 / 4] == (slice ? passed : failed));
        assert(!(g_dev.sp.regs[SP_STATUS_REG] & SP_STATUS_SIG7) == !slice);
    }

    /* Any other boot code runs as it is. */
    for (uint32_t word = 0xf0 / 4; word < 0x134 / 4; ++word) {
        reset();
        g_dev.sp.timeslice = 1;
        load_failed_boot_code();
        g_dev.sp.mem[0x1000 / 4 + word] ^= 1;
        write_rsp_regs(&g_dev.sp, 0x10, 0x125, UINT32_MAX);
        assert(g_dev.sp.mem[0x1000 / 4] == failed && rdram[0x200 / 4] == failed);
        assert(!(g_dev.sp.regs[SP_STATUS_REG] & SP_STATUS_SIG7));
    }
}

/* A task that switched microcode, yielded and is resumed without
 * OS_TASK_LOADABLE goes on with the microcode it was saved with. */
static void test_resumed_task_keeps_the_microcode_it_switched_to(void)
{
    enum { FIRST = 0x1000, SECOND = 0x3000, AREA = 0x5000 };
    static uint32_t ram[0x6000 / 4];
    static const uint32_t switch_code[] = {
        0xac180fd0, 0x035bd020, 0x035cd022, 0xac1a0ff0, 0x20141080
    };
    enum { RESUMED, CLOCK_OFF, NEW_TASK, SAVED_FIRST, OTHER_FIRST, OTHER_SECOND, SHORT_AREA, OUTSIDE, CASES };

    for (int c = RESUMED; c < CASES; ++c) {
        reset();
        g_dev.sp.timeslice = c != CLOCK_OFF;
        memset(ram, 0, sizeof ram);
        g_dev.ri.rdram.dram = ram;
        memcpy(&ram[(FIRST + 0xf10) / 4], switch_code, sizeof switch_code);
        memcpy(&ram[(SECOND + 0xf10) / 4], switch_code, sizeof switch_code);
        ram[(AREA + 0xbfc) / 4] = c == SAVED_FIRST ? FIRST : c == OUTSIDE ? 0x10000000 : SECOND;
        ram[(FIRST + 0xf20) / 4] ^= c == OTHER_FIRST;
        ram[(SECOND + 0xf10) / 4] ^= c == OTHER_SECOND;
        g_dev.sp.mem[0xfc0 / 4] = 1;
        g_dev.sp.mem[0xfc4 / 4] = c != NEW_TASK;
        g_dev.sp.mem[0xfd0 / 4] = FIRST;
        g_dev.sp.mem[0xfd8 / 4] = g_dev.sp.mem[0xff8 / 4] = AREA;
        g_dev.sp.mem[0xffc / 4] = c == SHORT_AREA ? 0x900 : 0xc00;
        write_rsp_regs(&g_dev.sp, 0x10, 0x125, UINT32_MAX);
        assert(g_dev.sp.mem[0xfd0 / 4] == (c == RESUMED ? SECOND : FIRST));
    }
}

/* The 6105 IPL3's RSP wait ends with the count a console has when the first
 * megabyte is loaded. Games accept 0x4c000 to 0x4ffff. */
static void test_boot_wait_ends_with_a_console_count(void)
{
    static const uint32_t wait_loop[] = { 0x04a0001b, 0x40033800, 0x1460fffd, 0x20a5ffff };

    for (int other_code = 0; other_code < 2; ++other_code) {
        reset();
        task = INCOMPLETE;
        memcpy(&g_dev.sp.mem[0x11e8 / 4], wait_loop, sizeof wait_loop);
        g_dev.sp.mem[0x11f4 / 4] ^= other_code;
        write_rsp_regs(&g_dev.sp, 0x10, 0x125, UINT32_MAX);
        assert(g_dev.sp.rsp_task_locked);
        plugin_state.sr[5] = 0x180000;
        plugin_state.sr[4] = 0x1234;
        write_rsp_regs(&g_dev.sp, 0x1c, 0, UINT32_MAX);
        assert(plugin_state.sr[5] == (other_code ? 0x180000u : 0x4dc93u));
        assert(plugin_state.sr[4] == 0x1234);
    }

    /* On the clock the RSP counts for itself. */
    reset();
    g_dev.sp.timeslice = 1;
    memcpy(&g_dev.sp.mem[0x11e8 / 4], wait_loop, sizeof wait_loop);
    write_rsp_regs(&g_dev.sp, 0x10, 0x125, UINT32_MAX);
    plugin_state.sr[5] = 0x180000;
    write_rsp_regs(&g_dev.sp, 0x1c, 0, UINT32_MAX);
    assert(plugin_state.sr[5] == 0x180000);
}

static void fire_overrun(void)
{
    assert(get_next_event_type() == SP_INT);
    g_cp0_regs[CP0_COUNT_REG] = get_event(SP_INT);
    gen_interrupt();
}

static void fire_completion(void)
{
    assert(get_next_event_type() == SP_INT);
    g_cp0_regs[CP0_COUNT_REG] = get_event(SP_INT);
    gen_interrupt();
    assert(get_event(SP_INT) == 0);
}

/* A task that does not end within its budget keeps running beside the CPU: no
 * interrupt, HALT clear, a smaller turn at each SP_INT, and none for the CPU's
 * other writes. */
static void test_endless_task_leaves_the_cpu_running(void)
{
    unsigned type, first;

    for (type = 0; type <= 2; ++type)
    {
        reset();
        g_dev.sp.mem[0xfc0 / 4] = type;
        task = ENDLESS;
        write_rsp_regs(&g_dev.sp, 0x10, 0x125, UINT32_MAX);
        first = last_budget;
        assert(runs == 1 && g_dev.sp.rsp_task_locked == RSP_TASK_OVERRUN);
        assert(!(g_dev.sp.regs[SP_STATUS_REG] & SP_STATUS_HALT));
        write_rsp_regs(&g_dev.sp, 0x10, 0x400, UINT32_MAX); /* SIG0: asks it to yield */
        do_SP_Task(&g_dev.sp);                              /* as when the RDP unfreezes */
        assert(runs == 1);
        g_dev.dp.dpc_regs[DPC_STATUS_REG] = DPC_STATUS_FREEZE;
        fire_overrun();
        assert(runs == 2 && last_budget < first);
        assert(g_dev.r4300.mi.regs[MI_INTR_REG] == 0 && has_interrupt_event(SP_INT));

        /* It may still end, like any other task. */
        task = COMPLETE;
        g_dev.sp.mem[0xfc0 / 4] = type;
        fire_overrun();
        assert(runs == 3 && g_dev.sp.rsp_task_locked == RSP_TASK_NONE);
        fire_completion();
        assert(g_dev.r4300.mi.regs[MI_INTR_REG] == MI_INTR_SP);
    }

    /* The CPU stops it, and the next task is an ordinary one: it does not
     * take the branch the endless one stopped in. */
    reset();
    task = ENDLESS;
    write_rsp_regs(&g_dev.sp, 0x10, 0x125, UINT32_MAX);
    first = last_budget;
    write_rsp_regs(&g_dev.sp, 0x10, 0x2, UINT32_MAX);
    plugin_state.pending_branch = 1;
    plugin_state.branch_target = 0x40;
    write_rsp_regs2(&g_dev.sp, 0x0, 0x0, UINT32_MAX);
    assert(!plugin_state.pending_branch && !plugin_state.branch_target);
    assert(g_dev.sp.rsp_task_locked == RSP_TASK_NONE && !has_interrupt_event(SP_INT));
    task = COMPLETE;
    write_rsp_regs(&g_dev.sp, 0x10, 0x125, UINT32_MAX);
    assert(runs == 2 && last_budget == first);
    fire_completion();
    assert(g_dev.r4300.mi.regs[MI_INTR_REG] == MI_INTR_SP);
}

/* The RSP may only be ahead of its grants while the CPU can't be fetching code
 * from SP memory: not from there, and not with the dynarec, which reads it
 * without a sync. To ask must not raise an exception when the PC is on a page
 * without a TLB entry. */
static unsigned ahead_runs;
static void run_slice_ahead(unsigned budget) { ++ahead_runs; (void)budget; }
static void test_rsp_is_not_ahead_of_code_in_sp_memory(void)
{
    static const struct { uint32_t pc; unsigned emu, ahead; } cases[] = {
        { 0x80001000, CORE_INTERPRETER, 1 },
        { 0x80001000, CORE_PURE_INTERPRETER, 1 },
        { 0x80001000, CORE_DYNAREC, 0 },
        { 0xa4000040, CORE_INTERPRETER, 0 },
        { 0x84001ffc, CORE_INTERPRETER, 0 },
        { 0xa4040010, CORE_INTERPRETER, 1 },
        { 0x00002008, CORE_INTERPRETER, 1 }, /* no entry */
        { 0x7f000008, CORE_INTERPRETER, 1 }, /* RDRAM */
        { 0xc0001008, CORE_INTERPRETER, 0 }, /* SP memory */
    };
    const unsigned emu = r4300emu;

    tlb_LUT_r[0x7f000] = 0x80200fff;
    tlb_LUT_r[0xc0001] = 0x84001fff;
    for (unsigned i = 0; i < sizeof cases / sizeof *cases; ++i)
    {
        reset();
        task = INCOMPLETE;
        g_dev.sp.timeslice = 1;
        rsp.runSliceAhead = run_slice_ahead;
        write_rsp_regs(&g_dev.sp, 0x10, 0x125, UINT32_MAX);
        ahead_runs = 0;
        current.addr = cases[i].pc;
        r4300emu = cases[i].emu;
        g_cp0_regs[CP0_COUNT_REG] = get_event(RSP_SLICE_INT);
        gen_interrupt();
        assert(ahead_runs == cases[i].ahead && runs == !cases[i].ahead && !exceptions);
    }
    tlb_LUT_r[0x7f000] = tlb_LUT_r[0xc0001] = 0;
    r4300emu = emu;
    rsp.runSliceAhead = NULL;
}

static int dp_raised(void) { return (g_dev.r4300.mi.regs[MI_INTR_REG] & MI_INTR_DP) != 0; }

static void fire(int type)
{
    assert(get_next_event_type() == type);
    g_cp0_regs[CP0_COUNT_REG] = get_event(type);
    gen_interrupt();
}

static void start_graphics(int timeslice, uint32_t flags)
{
    g_dev.sp.timeslice = timeslice;
    g_dev.sp.mem[0xfc0 / 4] = 1;
    g_dev.sp.mem[0xfc4 / 4] = flags;
    write_rsp_regs(&g_dev.sp, 0x10, 0x125, UINT32_MAX);
}

/* With RDP time and no slice, a graphics task starts while the last picture's
 * DP interrupt still waits for the CPU. That interrupt stays up, and a Sync
 * Full in the new task gets one of its own. */
static void check_unacknowledged_dp_interrupt(void)
{
    for (int floor = 0; floor < 2; ++floor)
        for (int sync = 0; sync < 2; ++sync) {
            reset();
            ROM_PARAMS.rdp_field_floor = floor;
            g_dev.dp.device_time = 1;
            full_sync = sync;
            g_dev.r4300.mi.regs[MI_INTR_REG] |= MI_INTR_DP;
            start_graphics(0, 0);
            assert(runs == 1 && dp_raised());
            assert(has_interrupt_event(DP_INT) == sync);
            assert(has_interrupt_event(RDP_FLOOR_INT) == (floor && !sync));
            if (!sync)
                continue;
            assert(get_event(DP_INT) == 100 + (floor ? FIELD : 0));
            g_dev.r4300.mi.regs[MI_INTR_REG] &= ~MI_INTR_DP; /* the CPU takes the first */
            while (get_next_event_type() != DP_INT)
                remove_event(get_next_event_type());
            fire(DP_INT);
            assert(dp_raised() && !has_interrupt_event(DP_INT));
        }

    /* The same for a list that waited behind a freeze: the write that ends the
     * freeze has it read. */
    for (int older = 0; older < 2; ++older) {
        const int floor = !older;

        reset();
        ROM_PARAMS.rdp_field_floor = floor;
        init_rdp(&g_dev.dp, &g_dev.r4300, &g_dev.sp, &g_dev.ri);
        gfx.processRDPList = read_list;
        g_dev.dp.device_time = 1;
        g_dev.dp.dpc_regs[DPC_STATUS_REG] = DPC_STATUS_FREEZE;
        task = HOLDS_LIST;
        start_graphics(0, 0);
        assert(runs == 1 && !dp_raised() && !has_interrupt_event(DP_INT));
        if (older)
            g_dev.r4300.mi.regs[MI_INTR_REG] |= MI_INTR_DP;
        g_cp0_regs[CP0_COUNT_REG] = 1100;
        write_dpc_regs(&g_dev.dp, 0xc, DPC_STATUS_CLR_FREEZE, UINT32_MAX);
        assert(dp_raised() == older && get_event(DP_INT) == 1100 + (floor ? FIELD : 0));
        assert(!has_interrupt_event(RDP_FLOOR_INT));
    }
}

/* The renderer reads a list without a Sync Full. */
static void read_list_no_sync(void)
{
    g_dev.dp.dpc_regs[DPC_CURRENT_REG] = g_dev.dp.dpc_regs[DPC_END_REG];
}

/* With RDP time and slices, a list the CPU starts leaves an older picture's DP
 * interrupt up, and the running task's deadline where it is. */
static void check_older_dp_interrupt_in_slices(void)
{
    reset();
    init_rdp(&g_dev.dp, &g_dev.r4300, &g_dev.sp, &g_dev.ri);
    gfx.processRDPList = read_list_no_sync;
    ROM_PARAMS.rdp_field_floor = 1;
    g_dev.dp.device_time = 1;
    task = INCOMPLETE;
    start_graphics(1, 0);
    assert(get_event(RDP_FLOOR_INT) == 100 + FIELD);
    g_dev.r4300.mi.regs[MI_INTR_REG] |= MI_INTR_DP;
    write_dpc_regs(&g_dev.dp, 0x0, 0x100, UINT32_MAX);
    write_dpc_regs(&g_dev.dp, 0x4, 0x200, UINT32_MAX);
    assert(g_dev.dp.dpc_regs[DPC_CURRENT_REG] == 0x200);
    assert(dp_raised() && !has_interrupt_event(DP_INT));
    assert(get_event(RDP_FLOOR_INT) == 100 + FIELD);
}

/* When a graphics task's DP interrupt comes, with and without the title-wide
 * minimum of one video field (ROM_PARAMS.rdp_field_floor). */
static void check_field_floor(void)
{
    /* Without it, 4000 after a synchronous task and at once in a slice. */
    reset();
    full_sync = 1;
    start_graphics(0, 0);
    assert(get_event(DP_INT) == 100 + 4000 && !dp_raised() && !has_interrupt_event(RDP_FLOOR_INT));
    reset();
    full_sync = 1;
    start_graphics(1, 0);
    fire(RSP_SLICE_INT);
    assert(dp_raised() && !has_interrupt_event(DP_INT));

    /* A synchronous task: a field after its start. The RSP's own completion
     * keeps its time. */
    reset();
    ROM_PARAMS.rdp_field_floor = full_sync = 1;
    start_graphics(0, 0);
    assert(get_event(DP_INT) == 100 + FIELD && !dp_raised() && !has_interrupt_event(RDP_FLOOR_INT));
    assert(get_event(SP_INT) == 1100);
    fire(SP_INT);
    assert(!dp_raised());
    /* The pending interrupt survives a savestate. */
    {
        char queue[EVENT_QUEUE_SAVE_SIZE];
        save_eventqueue_infos(queue);
        init_interrupt();
        assert(!has_interrupt_event(DP_INT));
        load_eventqueue_infos(queue, -1, NULL);
        assert(get_event(DP_INT) == 100 + FIELD);
    }
    while (get_next_event_type() != DP_INT)
        remove_event(get_next_event_type());
    fire(DP_INT);
    assert(dp_raised() && !has_interrupt_event(DP_INT));

    /* In slices: counted from the start of the task, not from the sync. */
    reset();
    ROM_PARAMS.rdp_field_floor = 1;
    task = INCOMPLETE;
    start_graphics(1, 0);
    assert(get_event(RDP_FLOOR_INT) == 100 + FIELD);
    fire(RSP_SLICE_INT);
    fire(RSP_SLICE_INT);
    full_sync = 1;
    fire(RSP_SLICE_INT);
    assert(g_cp0_regs[CP0_COUNT_REG] > 100 && !dp_raised());
    assert(get_event(DP_INT) == 100 + FIELD && !has_interrupt_event(RDP_FLOOR_INT));

    /* A task that already took a field is not delayed further. */
    reset();
    ROM_PARAMS.rdp_field_floor = 1;
    task = INCOMPLETE;
    start_graphics(1, 0);
    while (has_interrupt_event(RDP_FLOOR_INT))
        fire(get_next_event_type());
    assert(g_cp0_regs[CP0_COUNT_REG] == 100 + FIELD && !dp_raised() && !has_interrupt_event(DP_INT));
    full_sync = 1;
    fire(RSP_SLICE_INT);
    assert(dp_raised() && !has_interrupt_event(DP_INT));

    /* A task resumed after a yield keeps the deadline of its first start. */
    reset();
    ROM_PARAMS.rdp_field_floor = 1;
    start_graphics(1, 0);
    fire(RSP_SLICE_INT);
    assert(get_event(RDP_FLOOR_INT) == 100 + FIELD && g_dev.sp.active == 0);
    start_graphics(1, 1);
    assert(g_cp0_regs[CP0_COUNT_REG] > 100 && get_event(RDP_FLOOR_INT) == 100 + FIELD);

    /* Behind a freeze the drawing, and so the field, starts when it ends. */
    reset();
    ROM_PARAMS.rdp_field_floor = full_sync = 1;
    init_rdp(&g_dev.dp, &g_dev.r4300, &g_dev.sp, &g_dev.ri);
    gfx.processRDPList = read_list;
    g_dev.dp.dpc_regs[DPC_STATUS_REG] = DPC_STATUS_FREEZE;
    task = HOLDS_LIST;
    start_graphics(0, 0);
    assert(runs == 1 && !dp_raised() && !has_interrupt_event(DP_INT) && !has_interrupt_event(RDP_FLOOR_INT));
    g_cp0_regs[CP0_COUNT_REG] = 1100;
    write_dpc_regs(&g_dev.dp, 0xc, DPC_STATUS_CLR_FREEZE, UINT32_MAX);
    assert(runs == 1 && !dp_raised() && get_event(DP_INT) == 1100 + FIELD);
}

int main(void)
{
    check_field_floor();
    check_unacknowledged_dp_interrupt();
    check_older_dp_interrupt_in_slices();

    reset();
    assert(!has_interrupt_event(PI_INT));
    add_interrupt_event_count(PI_INT, 0);
    assert(get_event(PI_INT) == 0 && has_interrupt_event(PI_INT));
    add_interrupt_event_count(PI_INT, 42);
    while (has_interrupt_event(PI_INT))
        remove_event(PI_INT);
    assert(!has_interrupt_event(PI_INT));

    reset();
    write_rsp_regs(&g_dev.sp, 0x10, 0x125, UINT32_MAX);
    assert(g_dev.r4300.mi.regs[MI_INTR_REG] == 0);
    assert((g_cp0_regs[CP0_CAUSE_REG] & CP0_CAUSE_IP2) == 0);
    assert(get_event(CHECK_INT) == 0 && get_event(SP_INT) == 4100);
    fire_completion();
    assert(g_dev.r4300.mi.regs[MI_INTR_REG] == MI_INTR_SP);
    assert(g_cp0_regs[CP0_CAUSE_REG] & CP0_CAUSE_IP2);
    assert(exceptions == 0);
    g_cp0_regs[CP0_STATUS_REG] |= CP0_STATUS_IE;
    check_interrupt();
    assert(get_next_event_type() == CHECK_INT);
    gen_interrupt();
    assert(exceptions == 1);

    /* Graphics keeps 1000 counts; audio latency must not apply to all types. */
    reset();
    g_dev.sp.mem[0xfc0 / 4] = 1;
    write_rsp_regs(&g_dev.sp, 0x10, 0x125, UINT32_MAX);
    assert(g_dev.sp.mem[0xfc0 / 4] == 0xdeadbeef);
    assert(get_event(SP_INT) == 1100);
    fire_completion();
    assert(g_dev.r4300.mi.regs[MI_INTR_REG] == MI_INTR_SP);

    /* Other task types queue completion at the current Count, as upstream does. */
    reset();
    g_dev.sp.mem[0xfc0 / 4] = 4;
    write_rsp_regs(&g_dev.sp, 0x10, 0x125, UINT32_MAX);
    assert(g_dev.sp.mem[0xfc0 / 4] == 0xdeadbeef);
    assert(has_interrupt_event(SP_INT) && get_event(SP_INT) == 100);
    fire_completion();
    assert(g_dev.r4300.mi.regs[MI_INTR_REG] == MI_INTR_SP);

    /* A microcode SET_INTR with INTR_BREAK clear is not replayed by SP_INT. */
    reset();
    task = SOFTWARE_IRQ;
    write_rsp_regs(&g_dev.sp, 0x10, 0x25, UINT32_MAX);
    assert(g_dev.r4300.mi.regs[MI_INTR_REG] == MI_INTR_SP);
    assert(get_event(SP_INT) == 0);

    reset();
    g_dev.r4300.mi.regs[MI_INTR_REG] = MI_INTR_SP | MI_INTR_VI;
    g_cp0_regs[CP0_CAUSE_REG] |= CP0_CAUSE_IP2;
    write_rsp_regs(&g_dev.sp, 0x10, 0x125, UINT32_MAX);
    assert(g_dev.r4300.mi.regs[MI_INTR_REG] == (MI_INTR_SP | MI_INTR_VI));
    write_rsp_regs(&g_dev.sp, 0x10, 0x8, UINT32_MAX);
    assert(g_dev.r4300.mi.regs[MI_INTR_REG] == MI_INTR_VI);
    assert((g_cp0_regs[CP0_CAUSE_REG] & CP0_CAUSE_IP2) == 0);
    g_cp0_regs[CP0_STATUS_REG] |= CP0_STATUS_IE;
    fire_completion();
    assert(g_dev.r4300.mi.regs[MI_INTR_REG] == (MI_INTR_SP | MI_INTR_VI));
    assert(exceptions == 1);

    /* osSpTaskLoad for the next task clears the signals before it looks at
     * HALT. Written while this task's interrupt waits, that is before the task
     * ends on a console, so the handler still finds "done". */
    reset();
    write_rsp_regs(&g_dev.sp, 0x10, 0x125, UINT32_MAX);
    assert(has_interrupt_event(SP_INT));
    write_rsp_regs(&g_dev.sp, 0x10, 0x2b00, UINT32_MAX);
    {
        uint32_t status;
        read_rsp_regs(&g_dev.sp, 0x10, &status); /* The wait for HALT. */
        assert((status & (SP_STATUS_HALT | SP_STATUS_TASKDONE)) == (SP_STATUS_HALT | SP_STATUS_TASKDONE));
        assert(g_dev.r4300.mi.regs[MI_INTR_REG] == MI_INTR_SP && !has_interrupt_event(SP_INT));
        /* Once the CPU has seen the end, the same write clears it. */
        write_rsp_regs(&g_dev.sp, 0x10, 0x2b00, UINT32_MAX);
        read_rsp_regs(&g_dev.sp, 0x10, &status);
        assert(!(status & SP_STATUS_TASKDONE));
    }

    /* Halting without BREAK must not replay an older acknowledged IRQ. */
    reset();
    task = HALT_ONLY;
    g_dev.r4300.mi.regs[MI_INTR_REG] = MI_INTR_SP;
    write_rsp_regs(&g_dev.sp, 0x10, 0x125, UINT32_MAX);
    assert(g_dev.r4300.mi.regs[MI_INTR_REG] == MI_INTR_SP);
    assert(get_event(SP_INT) == 0);
    write_rsp_regs(&g_dev.sp, 0x10, 0x8, UINT32_MAX);
    assert(g_dev.r4300.mi.regs[MI_INTR_REG] == 0);

    /* Only HALT stops the RSP: clearing HALT without clearing a BROKE left by
     * an earlier task still starts it (n64-systemtest "RSP BREAK"). */
    reset();
    g_dev.sp.regs[SP_STATUS_REG] = SP_STATUS_HALT | SP_STATUS_BROKE;
    write_rsp_regs(&g_dev.sp, 0x10, 0x1, UINT32_MAX);
    assert(runs == 1);
    write_rsp_regs(&g_dev.sp, 0x10, 0x4, UINT32_MAX); /* clear BROKE while halted */
    assert(runs == 1);

    /* A yielded task is still running even with that old BROKE set. */
    reset();
    task = INCOMPLETE;
    g_dev.sp.regs[SP_STATUS_REG] = SP_STATUS_HALT | SP_STATUS_BROKE;
    write_rsp_regs(&g_dev.sp, 0x10, 0x1, UINT32_MAX);
    assert(runs == 1 && g_dev.sp.rsp_task_locked == 1);

    /* A yielded task with INTR_BREAK clear raises no interrupt, so no CPU
     * handler writes SP_STATUS to resume it (n64-systemtest's run_and_wait
     * only polls for HALT). The SP_INT event runs it again until it ends. */
    reset();
    task = YIELD_ONCE;
    write_rsp_regs(&g_dev.sp, 0x10, 0x5, UINT32_MAX); /* clear HALT and BROKE only */
    assert(runs == 1 && g_dev.sp.rsp_task_locked == 1);
    fire_completion();
    assert(runs == 2 && g_dev.sp.rsp_task_locked == 0);
    assert(g_dev.sp.regs[SP_STATUS_REG] & SP_STATUS_HALT);
    assert(g_dev.r4300.mi.regs[MI_INTR_REG] == 0);

    /* With INTR_BREAK set the yield still raises the interrupt and waits for
     * the CPU's SP_STATUS write, as before. */
    reset();
    task = YIELD_ONCE;
    write_rsp_regs(&g_dev.sp, 0x10, 0x105, UINT32_MAX);
    assert(runs == 1 && g_dev.sp.rsp_task_locked == 1);
    fire_completion();
    assert(runs == 1 && g_dev.r4300.mi.regs[MI_INTR_REG] == MI_INTR_SP);
    write_rsp_regs(&g_dev.sp, 0x10, 0x8, UINT32_MAX);
    assert(runs == 2 && g_dev.sp.rsp_task_locked == 0);

    /* MTC0 SET_INTR then SET_HALT, no BREAK: the interrupt reaches Cause at
     * the task's completion time, as a BREAK with INTR_BREAK does, whether
     * or not INTR_BREAK is set. */
    for (unsigned status_write = 0x25; status_write <= 0x125; status_write += 0x100)
    {
        reset();
        task = SELF_HALT_IRQ;
        write_rsp_regs(&g_dev.sp, 0x10, status_write, UINT32_MAX);
        assert(g_dev.sp.regs[SP_STATUS_REG] & SP_STATUS_HALT);
        assert(g_dev.r4300.mi.regs[MI_INTR_REG] == 0);
        assert((g_cp0_regs[CP0_CAUSE_REG] & CP0_CAUSE_IP2) == 0);
        assert(get_event(SP_INT) == 4100);
        fire_completion();
        assert(g_dev.r4300.mi.regs[MI_INTR_REG] == MI_INTR_SP);
        assert(g_cp0_regs[CP0_CAUSE_REG] & CP0_CAUSE_IP2);
    }

    /* A self-halt is reported once per run, with the task type and RSP PC. */
    reset();
    warnings = 0;
    task = HALT_ONLY;
    g_dev.sp.regs2[SP_PC_REG] = 0x04001ab8;
    write_rsp_regs(&g_dev.sp, 0x10, 0x125, UINT32_MAX);
    assert(warnings == 1);
    assert(strstr(last_warning, "halted itself without BREAK") != NULL);
    assert(strstr(last_warning, "task type 2") != NULL && strstr(last_warning, "RSP PC 0xab8") != NULL);
    write_rsp_regs(&g_dev.sp, 0x10, 0x125, UINT32_MAX);
    assert(warnings == 1);
    task = COMPLETE; /* BREAK exits are not reported */
    write_rsp_regs(&g_dev.sp, 0x10, 0x125, UINT32_MAX);
    assert(warnings == 1);
    reset(); /* power-on starts a new run */
    task = HALT_ONLY;
    write_rsp_regs(&g_dev.sp, 0x10, 0x125, UINT32_MAX);
    assert(warnings == 2);

    /* A frozen DP does not stop the RSP: a graphics task runs to its end and
     * interrupts, and the unfreeze does not run it again. */
    reset();
    init_rdp(&g_dev.dp, &g_dev.r4300, &g_dev.sp, &g_dev.ri);
    g_dev.sp.mem[0xfc0 / 4] = 1;
    g_dev.dp.dpc_regs[DPC_STATUS_REG] = DPC_STATUS_FREEZE;
    g_dev.sp.regs[SP_STATUS_REG] = SP_STATUS_HALT | SP_STATUS_BROKE;
    write_rsp_regs(&g_dev.sp, 0x10, 0x105, UINT32_MAX);
    assert(runs == 1 && (g_dev.sp.regs[SP_STATUS_REG] & SP_STATUS_HALT));
    fire_completion();
    assert(g_dev.r4300.mi.regs[MI_INTR_REG] == MI_INTR_SP);
    write_dpc_regs(&g_dev.dp, 0xc, DPC_STATUS_CLR_FREEZE, UINT32_MAX);
    assert(runs == 1);

    /* One whose command buffer is full waits, without an interrupt or an
     * event, and goes on at the unfreeze. */
    reset();
    init_rdp(&g_dev.dp, &g_dev.r4300, &g_dev.sp, &g_dev.ri);
    task = WAITS_FOR_RDP;
    g_dev.sp.mem[0xfc0 / 4] = 1;
    g_dev.dp.dpc_regs[DPC_STATUS_REG] = DPC_STATUS_FREEZE;
    write_rsp_regs(&g_dev.sp, 0x10, 0x125, UINT32_MAX);
    assert(runs == 1 && g_dev.sp.rsp_task_locked == 1 && !has_interrupt_event(SP_INT));
    assert(!(g_dev.sp.regs[SP_STATUS_REG] & SP_STATUS_HALT));
    write_dpc_regs(&g_dev.dp, 0xc, DPC_STATUS_CLR_FREEZE, UINT32_MAX);
    assert(runs == 2 && g_dev.sp.rsp_task_locked == 0 && has_interrupt_event(SP_INT));

    /* A state saved while a task is yielded keeps the lock through the PRSP
     * trailer, so the CPU's next SP_STATUS write after SP_INT resumes the
     * task as in the saving run; without the trailer it never resumes. */
    {
        unsigned char trailer[RSP_TRAILER_SIZE];
        for (int with_trailer = 0; with_trailer <= 1; ++with_trailer)
        {
            reset();
            task = INCOMPLETE;
            write_rsp_regs(&g_dev.sp, 0x10, 0x125, UINT32_MAX);
            assert(runs == 1 && g_dev.sp.rsp_task_locked == 1);
            assert(rsp_trailer_write(&g_dev.sp, trailer));
            g_dev.sp.rsp_task_locked = 0; /* what a load used to leave */
            if (with_trailer)
                assert(rsp_trailer_apply(&g_dev.sp, trailer, sizeof trailer));
            fire_completion();
            write_rsp_regs(&g_dev.sp, 0x10, 0x8, UINT32_MAX); /* the handler clears the interrupt */
            assert(runs == (with_trailer ? 2u : 1u));
        }

        /* Up to 0.3 a graphics task did not start while the DP was frozen.
         * Banjo-Kazooie and Banjo-Tooie states hold one: HALT is clear but
         * nothing is locked, and the unfreeze still starts it. */
        reset();
        init_rdp(&g_dev.dp, &g_dev.r4300, &g_dev.sp, &g_dev.ri);
        g_dev.sp.mem[0xfc0 / 4] = 1;
        g_dev.dp.dpc_regs[DPC_STATUS_REG] = DPC_STATUS_FREEZE;
        g_dev.sp.regs[SP_STATUS_REG] = SP_STATUS_INTR_BREAK;
        assert(rsp_trailer_write(&g_dev.sp, trailer));
        g_dev.sp.rsp_task_locked = 1;
        assert(rsp_trailer_apply(&g_dev.sp, trailer, sizeof trailer));
        assert(runs == 0 && g_dev.sp.rsp_task_locked == 0);
        write_dpc_regs(&g_dev.dp, 0xc, DPC_STATUS_CLR_FREEZE, UINT32_MAX);
        assert(runs == 1);
    }

    /* Power-on returns the plugin's register file and SP_STATUS timeout to
     * a fresh process's values, so a reset or a second game starts alike. */
    memset(&plugin_state, 0xa5, sizeof plugin_state);
    plugin_resets = 0;
    g_dev.dp.r4300 = &g_dev.r4300;
    poweron_rsp(&g_dev.sp);
    assert(plugin_resets == 1 && plugin_state.status_timeout == RSP_STATE_STATUS_TIMEOUT);
    assert(plugin_state.sr[31] == 0 && plugin_state.vr[31][7] == 0 && plugin_state.acc[2][7] == 0);
    assert(plugin_state.vco == 0 && plugin_state.dp == 0 && plugin_state.div_out == 0);

    reset();
    task = INCOMPLETE;
    g_dev.r4300.mi.regs[MI_INTR_REG] = MI_INTR_VI;
    write_rsp_regs(&g_dev.sp, 0x10, 0x125, UINT32_MAX);
    assert(g_dev.sp.rsp_task_locked == 1);
    assert(g_dev.r4300.mi.regs[MI_INTR_REG] == MI_INTR_VI);
    assert(get_event(SP_INT) == 1100);

    /* Reading SP_STATUS while a finished task's SP_INT is queued: the CPU sees
     * HALT and BROKE, so the BREAK has raised the line (on hardware in the
     * same cycle). The queued completion is delivered on the spot. */
    {
        uint32_t status;
        reset();
        write_rsp_regs(&g_dev.sp, 0x10, 0x125, UINT32_MAX);
        assert(get_event(SP_INT) == 4100 && g_dev.r4300.mi.regs[MI_INTR_REG] == 0);
        read_rsp_regs(&g_dev.sp, 0x10, &status);
        assert(status & SP_STATUS_HALT);
        assert(g_dev.r4300.mi.regs[MI_INTR_REG] == MI_INTR_SP);
        assert(g_cp0_regs[CP0_CAUSE_REG] & CP0_CAUSE_IP2);
        assert(!has_interrupt_event(SP_INT));
        assert(exceptions == 0); /* taken after the load, at the next check */
    }

    /* Top Gear Rally 2 / War Gods: an audio task finishes (SP_INT 4000 counts
     * later), the game polls HALT and starts a graphics task at once. The
     * audio completion is raised before the graphics task runs, and the
     * graphics task's completion is the only SP_INT queued: no "two events"
     * warning, no graphics completion ahead of the audio one. */
    reset();
    warnings = 0;
    write_rsp_regs(&g_dev.sp, 0x10, 0x125, UINT32_MAX);   /* audio, type 2 */
    assert(get_event(SP_INT) == 4100);
    g_cp0_regs[CP0_COUNT_REG] = 2844;
    g_dev.sp.mem[0xfc0 / 4] = 1;                           /* graphics */
    write_rsp_regs(&g_dev.sp, 0x10, 0x125, UINT32_MAX);
    assert(warnings == 0);
    assert(runs == 2);
    assert(g_dev.r4300.mi.regs[MI_INTR_REG] == MI_INTR_SP);
    assert(get_event(SP_INT) == 3844);
    remove_event(SP_INT);
    assert(!has_interrupt_event(SP_INT));

    /* A write that does not start a task (here CLR_INTR) is no observation:
     * a completion acknowledged early still arrives later, as before. */
    reset();
    write_rsp_regs(&g_dev.sp, 0x10, 0x125, UINT32_MAX);
    write_rsp_regs(&g_dev.sp, 0x10, 0x8, UINT32_MAX);
    assert(get_event(SP_INT) == 4100 && g_dev.r4300.mi.regs[MI_INTR_REG] == 0);

    /* A yielded task's SP_INT is a resume, not a completion: a status read
     * leaves it queued. */
    {
        uint32_t status;
        reset();
        task = INCOMPLETE;
        write_rsp_regs(&g_dev.sp, 0x10, 0x125, UINT32_MAX);
        assert(g_dev.sp.rsp_task_locked == 1 && get_event(SP_INT) == 1100);
        read_rsp_regs(&g_dev.sp, 0x10, &status);
        assert(get_event(SP_INT) == 1100);
    }

    /* Run two consecutive tasks on independent slice events. Both BREAKs
     * are observed and acknowledged before the next task is issued. */
    reset();
    g_dev.sp.timeslice = 1;
    for (unsigned i = 0; i < 2; ++i) {
        uint32_t status;
        write_rsp_regs(&g_dev.sp, 0x10, 0x125, UINT32_MAX);
        read_rsp_regs(&g_dev.sp, 0x10, &status);
        assert(!(status & SP_STATUS_HALT) && runs == i);
        g_cp0_regs[CP0_COUNT_REG] = get_event(RSP_SLICE_INT);
        gen_interrupt();
        assert(runs == i + 1 && (g_dev.sp.regs[SP_STATUS_REG] & SP_STATUS_BROKE));
        assert(g_dev.r4300.mi.regs[MI_INTR_REG] & MI_INTR_SP);
        write_rsp_regs(&g_dev.sp, 0x10, 8, UINT32_MAX);
        assert(!(g_dev.r4300.mi.regs[MI_INTR_REG] & MI_INTR_SP));
        assert(!has_interrupt_event(SP_INT) && !has_interrupt_event(RSP_SLICE_INT));
    }
    test_endless_task_leaves_the_cpu_running();
    test_task_on_the_clock_skips_the_failed_console_trap();
    test_boot_wait_ends_with_a_console_count();
    test_resumed_task_keeps_the_microcode_it_switched_to();
    test_rsp_is_not_ahead_of_code_in_sp_memory();
    return 0;
}

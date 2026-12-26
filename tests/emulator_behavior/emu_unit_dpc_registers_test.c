/* DPC_START/DPC_END as the CPU writes them: addresses keep bits 23:3, START
 * is held with START_VALID until the next END write moves it to CURRENT, and
 * a second START while one is held is ignored (n64-systemtest rdp "RDP START &
 * END REG (masking)" and "RSP STATUS: start-valid"; ares rdp/io.cpp). The RSP
 * writes the same registers (rsp_write_dpc).
 *
 * While the RDP is frozen both only move the registers; the commands are read
 * when the freeze ends, at full speed (no time slice) as at N64 speed. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "rdp/rdp_core.c"

gfx_plugin_functions gfx;

struct device g_dev;
#define dp g_dev.dp
static uint32_t seen_current, seen_end, lists, tasks, dp_signals;
static int sync_full, sp_int_queued;
static struct { int type; unsigned delay; } queued;
static uint32_t cp0[CP0_REGS_COUNT];

void cp0_update_count(void) {}
uint32_t *r4300_cp0_regs(void) { return cp0; }

void signal_rcp_interrupt(struct r4300_core *r4300, uint32_t mi_intr) { (void)r4300; (void)mi_intr; ++dp_signals; }
void raise_rcp_interrupt(struct r4300_core *r4300, uint32_t mi_intr) { (void)r4300; (void)mi_intr; }
void rsp_sync(struct rsp_core *sp) { (void)sp; }
void rsp_sync_registers(struct rsp_core *sp) { (void)sp; }
void do_SP_Task(struct rsp_core *sp) { (void)sp; ++tasks; }
void poweron_fb(struct fb *fb) { (void)fb; }
void rdp_time_count(struct rdp_core *core) { (void)core; }
int rdp_time_finished(struct rdp_core *core) { (void)core; return 1; }
struct rdp_depth *rdp_depth_followed(void) { return 0; }

/* The graphics task's minimum time (emu_unit_rsp_completion_irq_test.c) stays off. */
rom_params ROM_PARAMS;
unsigned int vi_field_count(const struct vi_controller *vi) { (void)vi; return 0; }
void add_interrupt_event(int type, unsigned int delay) { queued.type = type; queued.delay = delay; }
void add_interrupt_event_count(int type, unsigned int count) { (void)type; (void)count; }
void remove_event(int type) { (void)type; }
unsigned int get_event(int type) { (void)type; return 0; }
int has_interrupt_event(int type) { return type == SP_INT && sp_int_queued; }

static void process_list(void)
{
    seen_current = dp.dpc_regs[DPC_CURRENT_REG];
    seen_end = dp.dpc_regs[DPC_END_REG];
    dp.dpc_regs[DPC_CURRENT_REG] = seen_end;
    ++lists;
    if (sync_full)
        dp.r4300->mi.regs[MI_INTR_REG] |= MI_INTR_DP;
}

static void expect(const char *what, uint32_t actual, uint32_t expected)
{
    if (actual != expected) {
        fprintf(stderr, "%s: got %08x, expected %08x\n", what, (unsigned)actual, (unsigned)expected);
        exit(1);
    }
}

static void cpu_write(uint32_t reg, uint32_t value)
{
    write_dpc_regs(&dp, 0x04100000u + reg * 4, value, 0xffffffffu);
}

static void reset(void)
{
    memset(&dp, 0, sizeof dp);
    memset(&g_dev.sp, 0, sizeof g_dev.sp);
    memset(&g_dev.r4300, 0, sizeof g_dev.r4300);
    dp.sp = &g_dev.sp;
    dp.r4300 = &g_dev.r4300;
    dp.sp->regs[SP_STATUS_REG] = SP_STATUS_HALT;
    gfx.processRDPList = process_list;
    seen_current = seen_end = lists = tasks = dp_signals = 0;
    sync_full = sp_int_queued = 0;
    memset(&queued, 0, sizeof queued);
}

static uint32_t valid_bits(void)
{
    return dp.dpc_regs[DPC_STATUS_REG] & (DPC_STATUS_START_VALID | DPC_STATUS_END_VALID);
}

static const uint32_t masking_values[] = { 0xfff, 0xffffff, 0x12ffffff, 0x12800000, 0xffffffff, 0 };

static void cpu_masking(void)
{
    unsigned i;
    reset();
    for (i = 0; i < sizeof masking_values / sizeof masking_values[0]; ++i) {
        uint32_t value = masking_values[i];
        cpu_write(DPC_START_REG, value);
        cpu_write(DPC_END_REG, value);
        expect("CPU START masked", dp.dpc_regs[DPC_START_REG], value & 0xfffff8);
        expect("CPU CURRENT = START", dp.dpc_regs[DPC_CURRENT_REG], value & 0xfffff8);
        expect("CPU END masked", dp.dpc_regs[DPC_END_REG], value & 0xfffff8);
    }
}

static void cpu_start_valid(void)
{
    reset();
    dp.dpc_regs[DPC_CURRENT_REG] = 0x500;
    cpu_write(DPC_START_REG, 0x1238);
    expect("START_VALID after START", dp.dpc_regs[DPC_STATUS_REG] & (DPC_STATUS_START_VALID | DPC_STATUS_END_VALID), DPC_STATUS_START_VALID);
    expect("START latched", dp.dpc_regs[DPC_START_REG], 0x1238);
    cpu_write(DPC_START_REG, 0x123450);
    expect("second START ignored", dp.dpc_regs[DPC_START_REG], 0x1238);
    expect("START leaves CURRENT", dp.dpc_regs[DPC_CURRENT_REG], 0x500);
    cpu_write(DPC_END_REG, 0x1300);
    expect("END clears START_VALID", dp.dpc_regs[DPC_STATUS_REG] & (DPC_STATUS_START_VALID | DPC_STATUS_END_VALID), 0);
    expect("list starts at START", seen_current, 0x1238);
    /* Appending: END without a new START continues from CURRENT. */
    dp.dpc_regs[DPC_CURRENT_REG] = 0x1300;
    cpu_write(DPC_END_REG, 0x1340);
    expect("append continues from CURRENT", seen_current, 0x1300);
    expect("one list per END", lists, 2);
}

/* `write` is either processor's. */
static void frozen(void (*write)(uint32_t, uint32_t), int timeslice)
{
    reset();
    dp.sp->timeslice = timeslice;
    write(DPC_STATUS_REG, DPC_STATUS_SET_FREEZE);
    write(DPC_START_REG, 0x100);
    write(DPC_END_REG, 0x100);
    expect("nothing to read", dp.dpc_regs[DPC_STATUS_REG], DPC_STATUS_FREEZE);
    write(DPC_END_REG, 0x180);
    write(DPC_END_REG, 0x200);
    expect("frozen list held", lists, 0);
    expect("CURRENT is its start", dp.dpc_regs[DPC_CURRENT_REG], 0x100);
    expect("its transfer is not over", dp.dpc_regs[DPC_STATUS_REG], DPC_STATUS_FREEZE | DPC_STATUS_DMA_BUSY);

    /* A second list waits behind the first, and grows. */
    write(DPC_START_REG, 0x1000);
    write(DPC_END_REG, 0x1080);
    expect("second list pending", valid_bits(), DPC_STATUS_START_VALID | DPC_STATUS_END_VALID);
    expect("CURRENT stays with the first", dp.dpc_regs[DPC_CURRENT_REG], 0x100);
    write(DPC_START_REG, 0x3000);
    write(DPC_END_REG, 0x1100);
    expect("START of the second kept", dp.dpc_regs[DPC_START_REG], 0x1000);
    expect("END of the second", dp.dpc_regs[DPC_END_REG], 0x1100);
    expect("both lists held", lists, 0);

    write(DPC_STATUS_REG, DPC_STATUS_CLR_FREEZE);
    expect("both lists read", lists, 2);
    expect("second list start", seen_current, 0x1000);
    expect("second list end", seen_end, 0x1100);
    expect("nothing pending", dp.dpc_regs[DPC_STATUS_REG], 0);
    write(DPC_STATUS_REG, DPC_STATUS_CLR_FREEZE);
    expect("no second submission", lists, 2);

    /* One list alone, and the first of two, are read to their own end. */
    write(DPC_STATUS_REG, DPC_STATUS_SET_FREEZE);
    write(DPC_START_REG, 0x100);
    write(DPC_END_REG, 0x200);
    write(DPC_STATUS_REG, DPC_STATUS_CLR_FREEZE);
    expect("one list read", lists, 3);
    expect("from its start", seen_current, 0x100);
    expect("to its end", seen_end, 0x200);

    /* END taken back to where the list begins: there is no transfer left. */
    write(DPC_STATUS_REG, DPC_STATUS_SET_FREEZE);
    write(DPC_START_REG, 0x100);
    write(DPC_END_REG, 0x200);
    write(DPC_END_REG, 0x100);
    write(DPC_STATUS_REG, DPC_STATUS_CLR_FREEZE);
    expect("no list read", lists, 3);
    expect("no transfer after the freeze", dp.dpc_regs[DPC_STATUS_REG], 0);
}

static uint32_t first_end;
static void note_first_end(void)
{
    if (!lists)
        first_end = dp.dpc_regs[DPC_END_REG];
    process_list();
}

static void first_of_two(void)
{
    reset();
    gfx.processRDPList = note_first_end;
    cpu_write(DPC_STATUS_REG, DPC_STATUS_SET_FREEZE);
    cpu_write(DPC_START_REG, 0x100);
    cpu_write(DPC_END_REG, 0x200);
    cpu_write(DPC_START_REG, 0x1000);
    cpu_write(DPC_END_REG, 0x1100);
    cpu_write(DPC_STATUS_REG, DPC_STATUS_CLR_FREEZE);
    expect("first list end", first_end, 0x200);
}

/* While FLUSH is set commands are dropped, not drawn later. */
static void flush(void)
{
    reset();
    cpu_write(DPC_STATUS_REG, DPC_STATUS_SET_FLUSH);
    cpu_write(DPC_START_REG, 0x100);
    cpu_write(DPC_END_REG, 0x200);
    cpu_write(DPC_STATUS_REG, DPC_STATUS_CLR_FLUSH);
    expect("flushed list not read", lists, 0);
    expect("flushed list is over", dp.dpc_regs[DPC_CURRENT_REG], 0x200);

    /* A pulse ends both lists that wait behind a freeze and one started during it. */
    reset();
    cpu_write(DPC_STATUS_REG, DPC_STATUS_SET_FREEZE);
    cpu_write(DPC_START_REG, 0x100);
    cpu_write(DPC_END_REG, 0x200);
    cpu_write(DPC_START_REG, 0x1000);
    cpu_write(DPC_END_REG, 0x1100);
    cpu_write(DPC_STATUS_REG, DPC_STATUS_SET_FLUSH);
    expect("status while flushed", dp.dpc_regs[DPC_STATUS_REG] & 0x7ff, DPC_STATUS_FREEZE | DPC_STATUS_FLUSH);
    cpu_write(DPC_START_REG, 0x2000);
    cpu_write(DPC_END_REG, 0x2100);
    cpu_write(DPC_STATUS_REG, DPC_STATUS_CLR_FLUSH);
    cpu_write(DPC_STATUS_REG, DPC_STATUS_CLR_FREEZE);
    expect("lists flushed behind a freeze not read", lists, 0);
    expect("all are over", dp.dpc_regs[DPC_CURRENT_REG], 0x2100);
}

/* At full speed the DP interrupt comes as long after the unfreeze as after
 * an ordinary task, and the unfreeze goes on with a task that gave up the
 * RSP. With a time slice the RSP has its own events. */
static void unfreeze_at_full_speed(void)
{
    reset();
    sync_full = 1;
    dp.sp->regs[SP_STATUS_REG] = 0;
    cpu_write(DPC_STATUS_REG, DPC_STATUS_SET_FREEZE);
    cpu_write(DPC_START_REG, 0x100);
    cpu_write(DPC_END_REG, 0x200);
    expect("no DP interrupt while frozen", dp_signals, 0);
    cpu_write(DPC_STATUS_REG, DPC_STATUS_CLR_FREEZE);
    expect("DP interrupt queued", queued.type, DP_INT);
    expect("after", queued.delay, 4000);
    expect("not raised yet", dp.r4300->mi.regs[MI_INTR_REG], 0);
    expect("the waiting task goes on", tasks, 1);

    sp_int_queued = 1;
    cpu_write(DPC_STATUS_REG, DPC_STATUS_CLR_FREEZE);
    expect("a task whose interrupt is due does not", tasks, 1);
    sp_int_queued = 0;
    dp.sp->regs[SP_STATUS_REG] = SP_STATUS_HALT;
    cpu_write(DPC_STATUS_REG, DPC_STATUS_CLR_FREEZE);
    expect("nor does a halted RSP", tasks, 1);

    /* FLUSH makes the room it waits for, too. */
    reset();
    dp.sp->regs[SP_STATUS_REG] = 0;
    cpu_write(DPC_STATUS_REG, DPC_STATUS_SET_FREEZE);
    cpu_write(DPC_START_REG, 0x100);
    cpu_write(DPC_END_REG, 0x200);
    expect("the task waits behind the freeze", tasks, 0);
    cpu_write(DPC_STATUS_REG, DPC_STATUS_SET_FLUSH);
    expect("a flush lets it go on", tasks, 1);

    reset();
    sync_full = dp.sp->timeslice = 1;
    dp.sp->regs[SP_STATUS_REG] = 0;
    cpu_write(DPC_STATUS_REG, DPC_STATUS_SET_FREEZE);
    cpu_write(DPC_START_REG, 0x100);
    cpu_write(DPC_END_REG, 0x200);
    cpu_write(DPC_STATUS_REG, DPC_STATUS_CLR_FREEZE);
    expect("N64 speed signals at the Sync Full", dp_signals, 1);
    expect("and starts no task", tasks, 0);
}

/* Only a Sync Full raises the DP interrupt; the end of a list does not. */
static void end_without_sync(int timeslice)
{
    reset();
    dp.sp->timeslice = timeslice;
    cpu_write(DPC_START_REG, 0x1000);
    cpu_write(DPC_END_REG, 0x1010);
    expect("the list is read", lists, 1);
    expect("no Sync Full, no DP interrupt", dp_signals, 0);
    sync_full = 1;
    cpu_write(DPC_END_REG, 0x1018);
    expect("the list goes on", lists, 2);
    expect("Sync Full, DP interrupt", dp_signals, 1);
}

int main(void)
{
    cpu_masking();
    cpu_start_valid();
    frozen(cpu_write, 0);
    frozen(cpu_write, 1);
    frozen(rsp_write_dpc, 0);
    frozen(rsp_write_dpc, 1);
    first_of_two();
    flush();
    unfreeze_at_full_speed();
    end_without_sync(0);
    end_without_sync(1);
    return 0;
}

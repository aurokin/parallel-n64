/* DPC_START/DPC_END as the CPU writes them: addresses keep bits 23:3, START
 * is held with START_VALID until the next END write moves it to CURRENT, and
 * a second START while one is held is ignored (n64-systemtest rdp "RDP START &
 * END REG (masking)" and "RSP STATUS: start-valid"; ares rdp/io.cpp). The RSP
 * side is emu_unit_cxd4_dpc_registers_test.c. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "rdp/rdp_core.c"

gfx_plugin_functions gfx;

static struct rdp_core dp;
static uint32_t seen_current, lists;
static uint32_t cp0[CP0_REGS_COUNT];

void cp0_update_count(void) {}
uint32_t *r4300_cp0_regs(void) { return cp0; }

void signal_rcp_interrupt(struct r4300_core *r4300, uint32_t mi_intr) { (void)r4300; (void)mi_intr; }
void raise_rcp_interrupt(struct r4300_core *r4300, uint32_t mi_intr) { (void)r4300; (void)mi_intr; }
void rsp_sync(struct rsp_core *sp) { (void)sp; }
void rsp_sync_registers(struct rsp_core *sp) { (void)sp; }
void do_SP_Task(struct rsp_core *sp) { (void)sp; }
void poweron_fb(struct fb *fb) { (void)fb; }
void rdp_time_count(struct rdp_core *core) { (void)core; }
int rdp_time_finished(struct rdp_core *core) { (void)core; return 1; }

/* The graphics task's minimum time (emu_unit_rsp_completion_irq_test.c) stays off. */
struct device g_dev;
rom_params ROM_PARAMS;
unsigned int vi_field_count(const struct vi_controller *vi) { (void)vi; return 0; }
void add_interrupt_event(int type, unsigned int delay) { (void)type; (void)delay; }
void add_interrupt_event_count(int type, unsigned int count) { (void)type; (void)count; }
void remove_event(int type) { (void)type; }
unsigned int get_event(int type) { (void)type; return 0; }
int has_interrupt_event(int type) { (void)type; return 0; }

static void process_list(void)
{
    seen_current = dp.dpc_regs[DPC_CURRENT_REG];
    ++lists;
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
    static struct rsp_core sp;
    static struct r4300_core cpu;
    dp.sp = &sp;
    dp.r4300 = &cpu;
    gfx.processRDPList = process_list;
    seen_current = lists = 0;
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

int main(void)
{
    cpu_masking();
    cpu_start_valid();
    reset();
    dp.sp->timeslice = 1;
    cpu_write(DPC_STATUS_REG, DPC_STATUS_SET_FREEZE);
    cpu_write(DPC_START_REG, 0x100);
    cpu_write(DPC_END_REG, 0x180);
    cpu_write(DPC_END_REG, 0x200);
    expect("frozen list held", lists, 0);
    cpu_write(DPC_STATUS_REG, DPC_STATUS_CLR_FREEZE);
    expect("unfreeze submits pending list", lists, 1);
    expect("unfreeze starts at held CURRENT", seen_current, 0x100);
    cpu_write(DPC_STATUS_REG, DPC_STATUS_CLR_FREEZE);
    expect("no second submission", lists, 1);
    return 0;
}

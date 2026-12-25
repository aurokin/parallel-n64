/* The "PRSP" savestate trailer carries the RSP task lock and the plugin's
 * register file, so a state saved while a task is yielded continues as the
 * saving run did (ADR-0019). States without it drop the lock and load with the
 * registers of a powered-on RSP, whatever ran before the load. */
#include "main/device.h"
#include "main/machine_time.h"
#include "main/rom.h"
#include "main/savestates.h"
#include "main/scheduler.h"
#include "plugin/plugin.h"
#include "r4300/cp0.h"
#include "r4300/cp1.h"
#include "r4300/tlb.h"
#include "rsp/rsp_state.h"
#undef NDEBUG
#include <assert.h>
#include <stdlib.h>
#include <string.h>

struct device g_dev;
/* savestates.c finishes a CPU write in flight when loading a state without PRPI. */
int pi_finish_io_write(struct pi_controller* pi, uint32_t* latch) { (void)pi; (void)latch; return 0; }
void mi_repeat_mode_changed(struct r4300_core* r4300) { (void)r4300; }
void ai_format_after_load(struct ai_controller* ai) { (void)ai; }
void signal_rcp_interrupt(struct r4300_core* r4300, uint32_t intr) { (void)r4300; (void)intr; }
void flashram_after_load(struct pi_controller* pi) { (void)pi; }
m64p_rom_settings ROM_SETTINGS;
gfx_plugin_functions gfx;
rsp_plugin_functions rsp;
uint32_t tlb_LUT_r[0x100000], tlb_LUT_w[0x100000];
tlb tlb_e[32];
static uint32_t ram[0x800000 / 4];
static uint32_t cp0[32], fcr0, fcr31, pc, last_pc;
static unsigned int link_bit, next_event;
static int64_t regs[32], fprs[32], hi, lo;
static unsigned int load_callbacks;
uint32_t* r4300_cp0_regs(void) { return cp0; }
int64_t* r4300_regs(void) { return regs; }
int64_t* r4300_mult_hi(void) { return &hi; }
int64_t* r4300_mult_lo(void) { return &lo; }
unsigned int* r4300_llbit(void) { return &link_bit; }
uint32_t* r4300_pc(void) { return &pc; }
uint32_t* r4300_last_addr(void) { return &last_pc; }
unsigned int* r4300_next_interrupt(void) { return &next_event; }
int64_t* r4300_cp1_regs(void) { return fprs; }
uint32_t* r4300_cp1_fcr0(void) { return &fcr0; }
uint32_t* r4300_cp1_fcr31(void) { return &fcr31; }
void set_fpr_pointers(uint32_t status) { (void)status; }
void cp0_savestate_write(unsigned char *payload) { memset(payload, 0, CP0_SAVESTATE_PAYLOAD); }
void cp0_savestate_load(const unsigned char *payload) { (void)payload; }
uint32_t cp0_random_save(void) { return 31; }
void cp0_random_load(uint32_t word) { (void)word; }
void tlb_complete_loaded_entries(int entries_complete) { (void)entries_complete; }
void shuffle_fpr_data(uint32_t old_status, uint32_t new_status)
{ (void)old_status; (void)new_status; }
void savestates_load_set_pc(uint32_t value) { pc = value; }
void cp0_update_count(void) { }
mclock_t master_clock_now(void) { return 0; }
static uint32_t slice_due;
int save_eventqueue_infos(char* data) {
    uint32_t queue[] = {RSP_SLICE_INT, slice_due, UINT32_MAX};
    if (slice_due) { memcpy(data, queue, sizeof(queue)); return sizeof(queue); }
    memset(data, 0xff, 4); return 4;
}
void save_master_clock(unsigned char* payload) { memset(payload, 0, SCHEDULER_SAVE_SIZE); }
int interrupt_wrap_marker_serviced(void) { return 1; }
void requeue_eventqueue(void) { }
static unsigned tasks_started;
static int sp_int_queued;
void do_SP_Task(struct rsp_core *sp) { (void)sp; ++tasks_started; }
void remove_event(int type) { if (type == SP_INT) sp_int_queued = 0; }
int has_interrupt_event(int type) { return (type == RSP_SLICE_INT && slice_due) || (type == SP_INT && sp_int_queued); }
unsigned int get_event(int type) { (void)type; return 0; }
unsigned int vi_field_count(const struct vi_controller* vi) { (void)vi; return 0; }
void load_eventqueue_infos(char* data, int serviced, const unsigned char* saved_clock) { uint32_t type; memcpy(&type, data, 4);
    slice_due = 0;
    if (type == RSP_SLICE_INT) memcpy(&slice_due, data + 4, 4); }
int scheduled_event_time(int type, mclock_t *time) { (void)type; (void)time; return 0; }
void vi_ensure_frame_end(struct vi_controller *vi) { (void)vi; }
void StateChanged(m64p_core_param param, int value)
{
    if (param == M64CORE_STATE_LOADCOMPLETE)
    {
        assert(value == 1);
        ++load_callbacks;
    }
}
static void vi_changed(void) {}

/* A fake plugin register file. */
static struct rsp_arch_state plugin, loaded;
static int plugin_clean = 1;
static unsigned set_calls;
static int get_state(struct rsp_arch_state* state) { *state = plugin; return plugin_clean; }
static void set_state(const struct rsp_arch_state* state) { loaded = *state; ++set_calls; }

/* Lines the core reports for a load under the other accurate-timing setting. */
static unsigned warnings;
static char last_warning[256];
static const char *last_player_text;
static void record_warning(const char *log, const char *player)
{
    ++warnings;
    strncpy(last_warning, log, sizeof(last_warning) - 1);
    last_player_text = player;
    assert(player == NULL || strlen(player) <= 62);  /* one line on screen */
}

/* Whether a "PRAT" chunk header appears anywhere in a state. */
static int has_accurate_chunk(const unsigned char *data, size_t size)
{
    size_t i;
    for (i = 0; i + 4 <= size; i++)
        if (memcmp(data + i, "PRAT\1\0\0\0\4\0\0\0", 12) == 0)
            return 1;
    return 0;
}

/* Loads a state and returns how many warning lines the load reported. */
static unsigned load_warnings(const unsigned char *data, size_t size, int expect_loaded)
{
    unsigned before = warnings;
    last_warning[0] = '\0';
    assert(savestates_load_m64p(data, size) == expect_loaded);
    return warnings - before;
}

/* Whether the last load gave the plugin a powered-on RSP's registers, once. */
static int loaded_power_on(void)
{
    struct rsp_arch_state fresh;
    rsp_state_power_on(&fresh);
    return set_calls == 1 && memcmp(&loaded, &fresh, sizeof(fresh)) == 0;
}

static unsigned char* save(size_t* size)
{
    unsigned char* data;
    *size = savestates_get_m64p_size();
    assert(*size != 0);
    data = malloc(*size);
    assert(data != NULL && savestates_save_m64p(data, *size));
    return data;
}

/* Loads a state made at full speed at N64 speed and returns how many tasks the
 * load started. `queued` is the state's SP_INT. */
static unsigned started_at_n64_speed(const unsigned char *data, size_t size, int queued)
{
    const unsigned before = tasks_started;
    g_dev.sp.timeslice = 1;
    sp_int_queued = queued;
    assert(savestates_load_m64p(data, size));
    g_dev.sp.timeslice = 0;
    assert(g_dev.sp.rsp_task_locked == RSP_TASK_NONE);
    return tasks_started - before;
}

/* The game runs on only if the task it has started ends. At N64 speed a task
 * runs in slices, which a state made at full speed does not have, so the load
 * starts them. */
static void tasks_from_full_speed(void)
{
    const size_t tail = SAVESTATE_IRQ_CHUNK_SIZE + RSP_TRAILER_SIZE;
    size_t size;
    unsigned char *data;

    /* 0.4.0 did not begin a graphics task while the RDP was frozen (Banjo-Kazooie
     * starts them then): the RSP runs, no lock, no interrupt queued. */
    g_dev.sp.rsp_task_locked = RSP_TASK_NONE;
    g_dev.sp.regs[SP_STATUS_REG] = 0;
    g_dev.dp.dpc_regs[DPC_STATUS_REG] = DPC_STATUS_FREEZE;
    g_dev.sp.mem[0xfc0/4] = 1;
    data = save(&size);
    assert(started_at_n64_speed(data, size, 0) == 1);
    assert(g_dev.dp.dpc_regs[DPC_STATUS_REG] & DPC_STATUS_FREEZE);
    /* The interrupt of the task before it may still wait, and stays. */
    assert(started_at_n64_speed(data, size, 1) == 1 && sp_int_queued);
    /* From before the trailer: the interrupt tells it from a yielded task, whose
     * registers are lost. */
    assert(started_at_n64_speed(data, size - tail, 0) == 1);
    assert(started_at_n64_speed(data, size - tail, 1) == 0);
    /* Full speed starts it when the freeze ends (emu_unit_dpc_registers_test.c). */
    tasks_started = 0;
    assert(savestates_load_m64p(data, size) && tasks_started == 0);
    free(data);

    /* Only a graphics task waited, and only for a freeze. */
    g_dev.sp.mem[0xfc0/4] = 2;
    data = save(&size);
    assert(started_at_n64_speed(data, size, 0) == 0);
    free(data);
    g_dev.sp.mem[0xfc0/4] = 1;
    g_dev.dp.dpc_regs[DPC_STATUS_REG] = 0;
    data = save(&size);
    assert(started_at_n64_speed(data, size, 0) == 0);
    free(data);

    /* A yielded task goes on, and its own interrupt goes. */
    g_dev.sp.rsp_task_locked = RSP_TASK_YIELDED;
    data = save(&size);
    assert(started_at_n64_speed(data, size, 1) == 1 && !sp_int_queued);
    free(data);

    /* A halted RSP has nothing to do. */
    g_dev.sp.rsp_task_locked = RSP_TASK_NONE;
    g_dev.dp.dpc_regs[DPC_STATUS_REG] = DPC_STATUS_FREEZE;
    g_dev.sp.regs[SP_STATUS_REG] = SP_STATUS_HALT;
    data = save(&size);
    assert(started_at_n64_speed(data, size, 0) == 0);
    free(data);

    g_dev.sp.regs[SP_STATUS_REG] = 0;
    g_dev.dp.dpc_regs[DPC_STATUS_REG] = 0;
    g_dev.sp.mem[0xfc0/4] = 0;
    sp_int_queued = 0;
    set_calls = 0;
}

int main(void)
{
    size_t size, size2, i;
    unsigned char *data, *again, *old;

    g_dev.ri.rdram.dram = ram;
    g_dev.ri.rdram.dram_size = sizeof(ram);
    gfx.viStatusChanged = vi_changed;
    gfx.viWidthChanged = vi_changed;
    rsp.getState = get_state;
    rsp.setState = set_state;
    cp0[CP0_STATUS_REG] = CP0_STATUS_FR;
    pc = 0x80000400;

    /* A task yielded mid-program: the lock and every register round-trip. */
    for (i = 0; i < 32; i++)
        plugin.sr[i] = i ? 0x01010101u * (uint32_t)i : 0;
    for (i = 0; i < 32 * 8; i++)
        plugin.vr[i / 8][i % 8] = (uint16_t)(0x9000 + i);
    for (i = 0; i < 24; i++)
        plugin.acc[i / 8][i % 8] = (uint16_t)(0x4000 + i);
    plugin.vco = 0x81ff; plugin.vcc = 0x1234; plugin.vce = 0x5a;
    plugin.div_in = 0xfedc; plugin.div_out = 0x7fff; plugin.dp = 1;
    plugin.status_timeout = 16;
    tasks_from_full_speed();
    g_dev.sp.rsp_task_locked = 1;
    data = save(&size);
    assert(memcmp(data + size - SAVESTATE_IRQ_CHUNK_SIZE - RSP_TRAILER_SIZE, "PRSP", 4) == 0);

    /* Saving changes nothing, and identical moments give identical bytes. */
    assert(g_dev.sp.rsp_task_locked == 1 && set_calls == 0);
    again = save(&size2);
    assert(size2 == size && memcmp(again, data, size) == 0);
    free(again);

    g_dev.sp.rsp_task_locked = 0;
    assert(savestates_load_m64p(data, size));
    assert(g_dev.sp.rsp_task_locked == 1 && set_calls == 1);
    assert(memcmp(&loaded, &plugin, sizeof(plugin)) == 0);
    assert(pc == 0x80000400 && last_pc == pc);

    /* A task that used up its budget is told apart from a yielded one. */
    g_dev.sp.rsp_task_locked = RSP_TASK_OVERRUN;
    again = save(&size2);
    g_dev.sp.rsp_task_locked = RSP_TASK_NONE;
    assert(savestates_load_m64p(again, size2));
    assert(g_dev.sp.rsp_task_locked == RSP_TASK_OVERRUN);
    free(again);

    /* A state from before the trailer: the lock is dropped and the registers
     * are those of a powered-on RSP, not the ones left from before the load. */
    old = malloc(size - SAVESTATE_IRQ_CHUNK_SIZE - RSP_TRAILER_SIZE);
    memcpy(old, data, size - SAVESTATE_IRQ_CHUNK_SIZE - RSP_TRAILER_SIZE);
    g_dev.sp.rsp_task_locked = 1;
    set_calls = 0;
    assert(savestates_load_m64p(old, size - SAVESTATE_IRQ_CHUNK_SIZE - RSP_TRAILER_SIZE));
    assert(g_dev.sp.rsp_task_locked == 0 && loaded_power_on());
    free(old);

    /* An unknown chunk before PRSP is skipped by its length. */
    old = malloc(size + 20);
    memcpy(old, data, size - SAVESTATE_IRQ_CHUNK_SIZE - RSP_TRAILER_SIZE);
    memcpy(old + size - SAVESTATE_IRQ_CHUNK_SIZE - RSP_TRAILER_SIZE, "ZZZZ\1\0\0\0\x08\0\0\0abcdefgh", 20);
    memcpy(old + size - SAVESTATE_IRQ_CHUNK_SIZE - RSP_TRAILER_SIZE + 20, data + size - SAVESTATE_IRQ_CHUNK_SIZE - RSP_TRAILER_SIZE, RSP_TRAILER_SIZE + SAVESTATE_IRQ_CHUNK_SIZE);
    g_dev.sp.rsp_task_locked = 0;
    set_calls = 0;
    assert(savestates_load_m64p(old, size + 20));
    assert(g_dev.sp.rsp_task_locked == 1 && set_calls == 1);

    /* A PRSP version this core does not know is ignored like a missing one. */
    old[size - SAVESTATE_IRQ_CHUNK_SIZE - RSP_TRAILER_SIZE + 20 + 4] = 2;
    set_calls = 0;
    assert(savestates_load_m64p(old, size + 20));
    assert(g_dev.sp.rsp_task_locked == 0 && loaded_power_on());
    free(old);

    /* A plugin not at an exact point refuses; the save fails rather than
     * store something that would not continue the same way. */
    plugin_clean = 0;
    again = malloc(size);
    assert(!savestates_save_m64p(again, size));
    plugin_clean = 1;
    free(again);

    /* No writer stores a pending branch (the plugins resolve it into SP_PC);
     * a chunk with one is not understood, so it loads like a missing one.
     * Byte 12 of the payload. */
    again = malloc(size);
    memcpy(again, data, size);
    again[size - SAVESTATE_IRQ_CHUNK_SIZE - RSP_TRAILER_SIZE + 12 + 12] = 1;
    g_dev.sp.rsp_task_locked = 1;
    set_calls = 0;
    assert(savestates_load_m64p(again, size));
    assert(g_dev.sp.rsp_task_locked == 0 && loaded_power_on());
    free(again);

    /* Truncated and foreign inputs are still rejected without side effects. */
    g_dev.sp.rsp_task_locked = 1;
    assert(!savestates_load_m64p(data, 0));
    data[0] ^= 1;
    assert(!savestates_load_m64p(data, size));
    assert(g_dev.sp.rsp_task_locked == 1);
    free(data);
    plugin_clean = 1;
    g_dev.sp.timeslice = g_dev.sp.active = 1;
    cp0[CP0_COUNT_REG] = 0x123456;
    g_dev.sp.last_count = cp0[CP0_COUNT_REG] - 7;
    g_dev.sp.phase = 2;
    slice_due = cp0[CP0_COUNT_REG] + 41;
    plugin.pending_branch = 1;
    plugin.branch_target = 0x228;
    data = save(&size);
    g_dev.sp.active = g_dev.sp.phase = g_dev.sp.last_count = slice_due = 0;
    assert(savestates_load_m64p(data, size));
    assert(g_dev.sp.active && g_dev.sp.last_count == 0x12344f && g_dev.sp.phase == 2);
    assert(slice_due == 0x12347f && loaded.pending_branch && loaded.branch_target == 0x228);
    again = save(&size2);
    assert(size == size2 && memcmp(again,data,size) == 0);
    free(again);

    /* With stall timing the state also carries the RSP's pipeline history,
     * which decides how many clocks the next instructions wait. */
    g_dev.sp.stalls = 1;
    plugin.pipeline.gpr_write[0] = 1u << 8;
    plugin.pipeline.gpr_write[1] = 1u << 31;
    plugin.pipeline.vr_write[0] = 1u << 0;
    plugin.pipeline.vr_write[1] = 0x80000001u;
    plugin.pipeline.vr_write[2] = 1u << 17;
    plugin.pipeline.load[1] = 1;
    plugin.pipeline.single_issue = plugin.pipeline.bubble = 1;
    old = save(&size2);
    assert(size2 == size + RSP_PIPELINE_PAYLOAD);
    memset(&loaded, 0, sizeof(loaded));
    g_dev.sp.active = g_dev.sp.phase = g_dev.sp.last_count = slice_due = 0;
    assert(savestates_load_m64p(old, size2));
    assert(g_dev.sp.active && g_dev.sp.last_count == 0x12344f && g_dev.sp.phase == 2);
    assert(memcmp(&loaded.pipeline, &plugin.pipeline, sizeof(plugin.pipeline)) == 0);
    assert(loaded.pending_branch && loaded.sr[5] == plugin.sr[5]);
    again = save(&size);
    assert(size == size2 && memcmp(again, old, size) == 0);
    free(again);
    /* A state saved without it resumes with an idle pipeline. */
    assert(savestates_load_m64p(data, size2 - RSP_PIPELINE_PAYLOAD));
    assert(g_dev.sp.active && g_dev.sp.phase == 2 && loaded.pending_branch);
    for (i = 0; i < sizeof(loaded.pipeline); i++)
        assert(((const unsigned char*)&loaded.pipeline)[i] == 0);
    /* One clock per instruction has no use for the history and resumes the
     * same task without it. */
    g_dev.sp.stalls = 0;
    g_dev.sp.active = g_dev.sp.phase = 0;
    assert(savestates_load_m64p(old, size2));
    assert(g_dev.sp.active && g_dev.sp.last_count == 0x12344f && g_dev.sp.phase == 2);
    free(old);

    g_dev.sp.timeslice = 0;
    assert(!savestates_load_m64p(data, size - RSP_PIPELINE_PAYLOAD));
    free(data);

    /* The accurate-timing core option, resolved and applied as content load
     * does it. A state belongs to the setting it was made under: one made
     * with the option carries the slice position and the stall history and
     * continues exactly; a core with the option off refuses it while a slice
     * is due, before touching machine state; a state made with the option off
     * loads under it, and the RSP resumes with an idle pipeline. States made
     * with the option record it ("PRAT"); a load under the other setting
     * reports one line and keeps the running setting. */
    {
        const struct device_time_switches accurate = accurate_timing_switches(1, NULL, NULL, NULL);
        const struct device_time_switches plain = accurate_timing_switches(0, NULL, NULL, NULL);
        unsigned char *before_option, *idle_on;
        size_t before_size, idle_size;

        savestate_warning = record_warning;
        pc = 0x80000400;
        slice_due = 0;
        g_dev.sp.active = 0;

        /* Off is the default: the same moment gives the same bytes before the
         * option was ever applied, with it applied off, and after it was on. */
        assert(savestate_accurate_timing == 0 && !g_dev.sp.timeslice && !g_dev.sp.stalls);
        before_option = save(&before_size);
        assert(!has_accurate_chunk(before_option, before_size));
        machine_time_apply(&g_dev, &plain);
        assert(savestate_accurate_timing == 0);
        old = save(&size2);
        assert(size2 == before_size && memcmp(old, before_option, size2) == 0);
        free(old);

        machine_time_apply(&g_dev, &accurate);
        assert(savestate_accurate_timing == ACCURATE_TIMING_MEMBERS);
        idle_on = save(&idle_size);
        assert(has_accurate_chunk(idle_on, idle_size));
        machine_time_apply(&g_dev, &plain);
        old = save(&size2);
        assert(size2 == before_size && memcmp(old, before_option, size2) == 0);
        free(old);
        assert(load_warnings(before_option, before_size, 1) == 0);

        /* A title whose drawing takes time at full speed: only the RDP's time
         * goes on, states made without it load, and one made with it loads
         * where it is off. At N64 speed it is on already. */
        assert(!machine_time_full_speed(&g_dev, 0) && !g_dev.dp.device_time);
        assert(machine_time_full_speed(&g_dev, 1) && g_dev.dp.device_time);
        assert(!g_dev.sp.timeslice && !g_dev.sp.stalls && !g_dev.pi.device_time && !g_dev.vi.device_time);
        assert(savestate_accurate_timing == 0);
        assert(load_warnings(before_option, before_size, 1) == 0);
        old = save(&size2);
        assert(size2 > before_size && !has_accurate_chunk(old, size2));
        assert(load_warnings(old, size2, 1) == 0);
        machine_time_apply(&g_dev, &plain);
        assert(!g_dev.dp.device_time);
        assert(load_warnings(old, size2, 1) == 0);
        free(old);
        machine_time_apply(&g_dev, &accurate);
        assert(!machine_time_full_speed(&g_dev, 1) && g_dev.dp.device_time);
        machine_time_apply(&g_dev, &plain);

        /* Made with the option, no slice due, loaded with it off: it loads,
         * reports one line, and the option stays off. */
        assert(load_warnings(idle_on, idle_size, 1) == 1);
        assert(strstr(last_warning, "made with accurate timing enabled, loaded with it disabled") != NULL);
        assert(strstr(last_warning, "option stays disabled") != NULL && strchr(last_warning, '\n') == NULL);
        assert(strstr(last_player_text, "saved at N64 speed may misbehave") != NULL);
        assert(savestate_accurate_timing == 0 && !g_dev.sp.timeslice && !g_dev.sp.stalls && !g_dev.pi.device_time);

        /* Made with it off, loaded with it on: the same, the other way round. */
        machine_time_apply(&g_dev, &accurate);
        assert(load_warnings(before_option, before_size, 1) == 1);
        assert(strstr(last_warning, "made with accurate timing disabled, loaded with it enabled") != NULL);
        assert(strstr(last_warning, "option stays enabled") != NULL);
        assert(strstr(last_player_text, "saved at Full speed may misbehave") != NULL);
        assert(savestate_accurate_timing == ACCURATE_TIMING_MEMBERS && g_dev.sp.timeslice && g_dev.sp.stalls);
        assert(g_dev.pi.device_time);
        /* A matching load reports nothing. */
        assert(load_warnings(idle_on, idle_size, 1) == 0);
        /* A state from an option with other members is named by its members. */
        {
            unsigned char *other = malloc(idle_size);
            size_t at;
            memcpy(other, idle_on, idle_size);
            for (at = 0; memcmp(other + at, "PRAT", 4) != 0; at++)
                ;
            other[at + 12] = (unsigned char)(DEVICE_TIME_PI | DEVICE_TIME_DP);
            assert(load_warnings(other, idle_size, 1) == 1);
            assert(strstr(last_warning, "members 0x11, loaded with members 0x1b") != NULL);
            assert(last_player_text == NULL);
            free(other);
        }
        free(idle_on);
        free(before_option);

        assert(g_dev.sp.timeslice && g_dev.sp.stalls && g_dev.pi.device_time);
        assert(g_dev.si.device_time && !g_dev.ai.device_time && g_dev.vi.device_time);
        g_dev.sp.active = 1;
        g_dev.sp.phase = 3;
        g_dev.sp.last_count = cp0[CP0_COUNT_REG] - 11;
        slice_due = cp0[CP0_COUNT_REG] + 37;
        pc = 0x80001234;
        data = save(&size);
        g_dev.sp.active = g_dev.sp.phase = g_dev.sp.last_count = slice_due = 0;
        memset(&loaded, 0, sizeof(loaded));
        assert(savestates_load_m64p(data, size));
        assert(g_dev.sp.active && g_dev.sp.phase == 3 && g_dev.sp.last_count == cp0[CP0_COUNT_REG] - 11);
        assert(slice_due == cp0[CP0_COUNT_REG] + 37);
        assert(memcmp(&loaded.pipeline, &plugin.pipeline, sizeof(plugin.pipeline)) == 0);
        again = save(&size2);
        assert(size2 == size && memcmp(again, data, size) == 0);
        free(again);

        /* The RSP is a slice behind the machine, for which an SP DMA and the
         * one behind it are over. It still finds both busy after loading. */
        {
            const mclock_t behind = mclock_from_count(48) + 2, end = master_clock_now() - 3;
            struct rdram_bus *bus = &g_dev.ri.bus, saved;
            mclock_t at;

            g_dev.sp.phase = 2;
            g_dev.sp.last_count = cp0[CP0_COUNT_REG] - 48;
            rdram_bus_reset(bus);
            bus->sp_from = end - 900;
            bus->sp_until = end - mclock_from_rcp(RDRAM_BUS_SP_SETUP);
            bus->sp_queued = bus->sp_until - 90;
            saved = *bus;
            free(data);
            data = save(&size);
            rdram_bus_reset(bus);
            g_dev.sp.active = g_dev.sp.phase = g_dev.sp.last_count = 0;
            assert(savestates_load_m64p(data, size));
            assert(rdram_bus_sp_busy(bus, end - 1) && rdram_bus_sp_full(bus, end - 91));
            for (at = master_clock_now() - behind; at <= master_clock_now(); at++)
                assert(rdram_bus_sp_busy(bus, at) == rdram_bus_sp_busy(&saved, at) &&
                       rdram_bus_sp_full(bus, at) == rdram_bus_sp_full(&saved, at));
            assert(bus->sp_from == saved.sp_from);
        }

        machine_time_apply(&g_dev, &plain);
        assert(!g_dev.sp.timeslice && !g_dev.sp.stalls && !g_dev.pi.device_time);
        pc = 0x80000400;
        assert(load_warnings(data, size, 0) == 1);
        assert(strstr(last_warning, "cannot load with the option disabled") != NULL);
        assert(strstr(last_player_text, "needs N64 speed") != NULL);
        assert(pc == 0x80000400 && savestate_accurate_timing == 0);

        slice_due = 0;
        old = save(&size2);
        assert(size2 < size);
        machine_time_apply(&g_dev, &accurate);
        g_dev.sp.active = 1;
        memset(&loaded.pipeline, 0xff, sizeof(loaded.pipeline));
        assert(load_warnings(old, size2, 1) == 1);
        assert(!g_dev.sp.active && pc == 0x80000400);
        for (i = 0; i < sizeof(loaded.pipeline); i++)
            assert(((const unsigned char*)&loaded.pipeline)[i] == 0);
        free(old);
        free(data);
    }
    return 0;
}

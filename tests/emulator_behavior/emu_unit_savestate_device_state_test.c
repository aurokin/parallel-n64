/* Device registers and timing state survive a save and a load (ADR-0019):
 * what a state does not carry, a loaded run computes differently from the
 * run that saved it.
 *
 * The PI's domain 2 timing registers (save memory and the 64DD) had their
 * slots filled with domain 1's values, so a loaded run timed domain 2
 * transfers with the cartridge's timing.
 *
 * With device time the VI raster and the AI keep machine times, which are
 * 64 bits wide, and a state made without device time has neither: loaded
 * with device time, its VI and AI events say where the raster and the
 * buffer in flight are. */
#include "main/device.h"
#include "main/rom.h"
#include "main/savestates.h"
#include "plugin/plugin.h"
#include "r4300/cp0.h"
#include "r4300/cp1.h"
#include "r4300/interrupt.h"
#include "r4300/tlb.h"
#include "rsp/rsp_state.h"
#undef NDEBUG
#include <assert.h>
#include <stdlib.h>
#include <string.h>

struct device g_dev;
int pi_finish_io_write(struct pi_controller* pi, uint32_t* latch) { (void)pi; (void)latch; return 0; }
void mi_repeat_mode_changed(struct r4300_core* r4300) { (void)r4300; }
void ai_format_after_load(struct ai_controller* ai) { (void)ai; }
static uint32_t signalled;
void signal_rcp_interrupt(struct r4300_core* r4300, uint32_t intr) { (void)r4300; signalled |= intr; }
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
void cp0_update_count(void) { }
static mclock_t now;
mclock_t master_clock_now(void) { return now; }
void savestates_load_set_pc(uint32_t value) { pc = value; }
void StateChanged(m64p_core_param param, int value) { (void)param; (void)value; }
static void vi_changed(void) {}
static struct rsp_arch_state rsp_regs;
static int get_rsp(struct rsp_arch_state* state) { *state = rsp_regs; return 1; }
static void set_rsp(const struct rsp_arch_state* state) { (void)state; }
int save_eventqueue_infos(char* data) { memset(data, 0xff, 4); return 4; }
void save_master_clock(unsigned char* payload) { memset(payload, 0, SCHEDULER_SAVE_SIZE); }
int interrupt_wrap_marker_serviced(void) { return 1; }
void requeue_eventqueue(void) { }
void do_SP_Task(struct rsp_core *sp) { (void)sp; }
void remove_event(int type) { (void)type; }
int has_interrupt_event(int type) { (void)type; return 0; }
unsigned int get_event(int type) { (void)type; return 0; }
unsigned int vi_field_count(const struct vi_controller* vi) { (void)vi; return 0; }
/* The queue's pending VI and AI events; 0 for none. */
static mclock_t vi_event, ai_event;
int scheduled_event_time(int type, mclock_t *time)
{
    const mclock_t pending = type == VI_INT ? vi_event : type == AI_INT ? ai_event : 0;
    if (pending)
        *time = pending;
    return pending != 0;
}
void load_eventqueue_infos(char* data, int serviced, const unsigned char* saved_clock) { (void)data; (void)serviced; (void)saved_clock; }
void vi_ensure_frame_end(struct vi_controller *vi) { (void)vi; }

static unsigned char* save(size_t* size)
{
    unsigned char* data;
    *size = savestates_get_m64p_size();
    assert(*size != 0);
    data = malloc(*size);
    assert(savestates_save_m64p(data, *size));
    return data;
}

static void pi_domain_registers(void)
{
    /* The timing libultra gives each domain: cartridge, then SRAM. */
    static const uint32_t dom1[4] = { 0x40, 0x12, 0x07, 0x03 };
    static const uint32_t dom2[4] = { 0x05, 0x0c, 0x0d, 0x02 };
    unsigned char* data;
    size_t size;

    memcpy(&g_dev.pi.regs[PI_BSD_DOM1_LAT_REG], dom1, sizeof(dom1));
    memcpy(&g_dev.pi.regs[PI_BSD_DOM2_LAT_REG], dom2, sizeof(dom2));
    data = save(&size);
    memset(g_dev.pi.regs, 0, sizeof(g_dev.pi.regs));
    assert(savestates_load_m64p(data, size));
    assert(memcmp(&g_dev.pi.regs[PI_BSD_DOM1_LAT_REG], dom1, sizeof(dom1)) == 0);
    assert(memcmp(&g_dev.pi.regs[PI_BSD_DOM2_LAT_REG], dom2, sizeof(dom2)) == 0);
    free(data);
}

/* The pak the game knew in each port, and the news it has not been told. */
static void paks(void)
{
    struct game_controller* pads = g_dev.si.pif.controllers;
    unsigned char* data;
    size_t size;
    unsigned i;

    pads[0].slot = PAK_TRANSFER;
    pads[1].slot = PAK_MEM;
    pads[1].new_pak = 1;
    pads[3].slot = PAK_RUMBLE;
    pads[2].rumblepak.motor = 1;
    pads[3].new_pak = 1;
    g_dev.ai.carry = 1;
    g_dev.si.read_pending = 1;
    g_dev.si.frame_parsed = now + 0x1ffff;
    data = save(&size);
    for (i = 0; i < GAME_CONTROLLERS_COUNT; ++i)
    {
        pads[i].slot = PAK_NONE;
        pads[i].new_pak = 0;
        pads[i].rumblepak.motor = i != 2;
    }
    g_dev.ai.carry = 0;
    g_dev.si.read_pending = 0;
    g_dev.si.frame_parsed = 0;
    assert(savestates_load_m64p(data, size));
    assert(pads[0].pak == PAK_TRANSFER && !pads[0].new_pak && pads[0].pak_known);
    assert(pads[1].pak == PAK_MEM && pads[1].new_pak);
    assert(pads[2].pak == PAK_NONE && pads[2].pak_known);
    assert(pads[3].pak == PAK_RUMBLE && pads[3].new_pak);
    for (i = 0; i < GAME_CONTROLLERS_COUNT; ++i)
        assert(pads[i].rumblepak.motor == (i == 2));
    assert(g_dev.ai.carry == 1);
    g_dev.ai.carry = 0;
    assert(g_dev.si.read_pending && g_dev.si.frame_parsed == now + 0x1ffff);
    free(data);
    memset(&g_dev.si, 0, sizeof(g_dev.si));

    /* Four empty slots, and then a state of a core that did not save them. */
    data = save(&size);
    assert(savestates_load_m64p(data, size));
    for (i = 0; i < GAME_CONTROLLERS_COUNT; ++i)
        assert(pads[i].pak == PAK_NONE && !pads[i].new_pak && pads[i].pak_known);
    for (i = 0; memcmp(data + i, "PRSI", 4) != 0; ++i)
        assert(i + 16 < size);
    data[i + 12] &= 0x01;
    data[i + 15] &= 0x07;
    assert(savestates_load_m64p(data, size));
    for (i = 0; i < GAME_CONTROLLERS_COUNT; ++i)
        assert(pads[i].pak == PAK_NONE && !pads[i].pak_known);
    free(data);
    memset(&g_dev.si, 0, sizeof(g_dev.si));
}

/* Which buffer the CPU may have in its data cache (cached_load) is in the
 * unused bits of the PI_STATUS word, whose register keeps its own. */
static void cached_load(void)
{
    unsigned char* data;
    size_t size;

    g_dev.pi.regs[PI_STATUS_REG] = PI_STATUS_DMA_BUSY | PI_STATUS_IO_BUSY;
    g_dev.r4300.cached_load = 0xfffff8;
    data = save(&size);
    g_dev.pi.regs[PI_STATUS_REG] = 0;
    g_dev.r4300.cached_load = 0;
    assert(savestates_load_m64p(data, size));
    assert(g_dev.pi.regs[PI_STATUS_REG] == (PI_STATUS_DMA_BUSY | PI_STATUS_IO_BUSY));
    assert(g_dev.r4300.cached_load == 0xfffff8);
    free(data);
    g_dev.pi.regs[PI_STATUS_REG] = 0;
    g_dev.r4300.cached_load = 0;
}

/* A state made while the RDP draws has its busy bits set. They stay for a
 * session where drawing takes time, which ends the work in progress, and go
 * where it takes none: nothing there would clear them. */
static void drawing_in_progress(void)
{
    const uint32_t busy = DPC_STATUS_PIPE_BUSY | DPC_STATUS_CMD_BUSY;
    uint32_t* status = &g_dev.dp.dpc_regs[DPC_STATUS_REG];
    unsigned char* data;
    size_t size;

    g_dev.dp.device_time = 1;
    *status = busy | DPC_STATUS_START_GCLK | DPC_STATUS_XBUS_DMEM_DMA;
    data = save(&size);
    *status = 0;
    assert(savestates_load_m64p(data, size));
    assert(*status == (busy | DPC_STATUS_START_GCLK | DPC_STATUS_XBUS_DMEM_DMA));

    g_dev.dp.device_time = 0;
    assert(savestates_load_m64p(data, size));
    assert(*status == (DPC_STATUS_START_GCLK | DPC_STATUS_XBUS_DMEM_DMA));
    free(data);
    *status = 0;
}

static uint32_t le32(const unsigned char* p)
{
    return p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

/* Versions 1 and 2 of "PRDT" are the start of version 3. What they lack loads
 * as zero, never as what the session had. */
static void earlier_drawing_time_versions(void)
{
    static const struct { uint32_t version, length; } made[] = { { 1, 68 }, { 2, 100 }, { 3, 112 } };
    struct rdp_time* time = &g_dev.dp.time;
    struct rdp_time was;

    g_dev.dp.device_time = 1;
    memset(&was, 0, sizeof(was));
    was.registers.other_modes[0] = 0x2f102000u;
    was.registers.depth_address = 0x240000u;
    was.cost = 5000;
    was.open = 1;
    was.busy_until = now + 90000;
    was.counted = now + 10;
    was.sync_until = now + 80000;
    was.work = 700000;
    was.exposed = 400000;
    was.cost_exposed = 3000;
    was.late = 77;
    was.exposed_cpu = 200000;
    was.cost_exposed_cpu = 1000;
    for (unsigned i = 0; i < sizeof(made) / sizeof(made[0]); ++i)
    {
        const uint32_t cut = 112 - made[i].length;
        unsigned char *data, *chunk;
        size_t size;

        *time = was;
        g_dev.dp.unread_end = 0;
        data = save(&size);
        for (chunk = data; memcmp(chunk, "PRDT", 4); ++chunk)
            assert(chunk < data + size - 124);
        assert(le32(chunk + 4) == 3 && le32(chunk + 8) == 112);
        chunk[4] = (unsigned char)made[i].version;
        chunk[8] = (unsigned char)made[i].length;
        memmove(chunk + 12 + made[i].length, chunk + 124, (size_t)(data + size - (chunk + 124)));
        memset(time, 0x11, sizeof(*time));
        assert(savestates_load_m64p(data, size - cut));
        free(data);

        assert(time->registers.other_modes[0] == was.registers.other_modes[0]);
        assert(time->registers.depth_address == was.registers.depth_address);
        assert(time->cost == was.cost && time->open == was.open);
        assert(time->busy_until == was.busy_until && time->counted == was.counted);
        assert(time->sync_until == (made[i].version >= 2 ? was.sync_until : 0));
        assert(time->work == (made[i].version >= 2 ? was.work : 0));
        assert(time->exposed == (made[i].version >= 2 ? was.exposed : 0));
        assert(time->cost_exposed == (made[i].version >= 2 ? was.cost_exposed : 0));
        assert(time->late == (made[i].version >= 2 ? was.late : 0));
        assert(time->exposed_cpu == (made[i].version >= 3 ? was.exposed_cpu : 0));
        assert(time->cost_exposed_cpu == (made[i].version >= 3 ? was.cost_exposed_cpu : 0));
    }
    memset(time, 0, sizeof(*time));
    g_dev.dp.device_time = 0;
}

/* What the depth image holds goes with a state made at N64 speed. A state
 * without it, which cores up to 0.4.0 and full speed make, loads as an image of
 * which nothing is known, never as what the session had. */
static void followed_depth(void)
{
    struct rdp_depth *depth, was;
    unsigned char *data, *chunk;
    size_t size;

    g_dev.dp.device_time = 1;
    g_dev.sp.timeslice = 1;
    depth = rdp_depth_followed();
    rdp_depth_reset(depth);
    depth->image = 0x240000;
    depth->fill = 0xfffcfffcu;
    depth->primitive[0] = 0x1234;
    depth->primitive[1] = 0x56;
    for (unsigned row = 0; row < RDP_DEPTH_ROWS; ++row)
        for (unsigned column = 0; column < RDP_DEPTH_COLUMNS; ++column)
            depth->cell[row][column] = (uint16_t)((row * 977 + column * 31) & RDP_DEPTH_FAR);
    was = *depth;
    data = save(&size);
    memset(depth, 0x11, sizeof(*depth));
    assert(savestates_load_m64p(data, size));
    assert(memcmp(depth, &was, sizeof(was)) == 0);

    for (chunk = data; memcmp(chunk, "PRDZ", 4); ++chunk)
        assert(chunk < data + size - 12 - RDP_DEPTH_SAVE_SIZE);
    /* A damaged one holds no depth that the image could not. */
    memset(chunk + 12, 0xff, RDP_DEPTH_SAVE_SIZE);
    assert(savestates_load_m64p(data, size));
    assert(depth->image == 0xffffff && depth->primitive[0] == 0x7fff && depth->primitive[1] == 0xffff);
    assert(depth->cell[0][0] == RDP_DEPTH_FAR);

    memmove(chunk, chunk + 12 + RDP_DEPTH_SAVE_SIZE, (size_t)(data + size - (chunk + 12 + RDP_DEPTH_SAVE_SIZE)));
    *depth = was;
    assert(savestates_load_m64p(data, size - 12 - RDP_DEPTH_SAVE_SIZE));
    rdp_depth_reset(&was);
    assert(memcmp(depth, &was, sizeof(was)) == 0);
    free(data);
    rdp_depth_free();
    g_dev.sp.timeslice = 0;

    /* Full speed writes none, with drawing that takes time or without. */
    data = save(&size);
    for (chunk = data; chunk + 4 <= data + size; ++chunk)
        assert(memcmp(chunk, "PRDZ", 4) != 0);
    free(data);
    g_dev.dp.device_time = 0;
}

/* Two command lists held back by a frozen RDP: START and END are the second
 * one's, and the first one's end has no register of its own. */
static void held_command_lists(void)
{
    static const uint32_t held[4] = { 0x1000, 0x1100, 0x100,
        DPC_STATUS_FREEZE | DPC_STATUS_DMA_BUSY | DPC_STATUS_END_VALID | DPC_STATUS_START_VALID };
    static const struct { uint32_t saved, loaded; } stale[] = {
        { DPC_STATUS_DMA_BUSY | DPC_STATUS_END_VALID, 0 },
        { DPC_STATUS_DMA_BUSY | DPC_STATUS_END_VALID | DPC_STATUS_START_VALID, DPC_STATUS_START_VALID },
        { DPC_STATUS_FREEZE | DPC_STATUS_DMA_BUSY | DPC_STATUS_END_VALID, DPC_STATUS_FREEZE | DPC_STATUS_DMA_BUSY },
    };
    unsigned char* data;
    size_t size;

    memcpy(g_dev.dp.dpc_regs, held, sizeof(held));
    g_dev.dp.unread_end = 0xfffff8;
    data = save(&size);
    memset(g_dev.dp.dpc_regs, 0, sizeof(held));
    g_dev.dp.unread_end = 0;
    assert(savestates_load_m64p(data, size));
    assert(memcmp(g_dev.dp.dpc_regs, held, sizeof(held)) == 0);
    assert(g_dev.dp.unread_end == 0xfffff8);
    free(data);

    /* 0.4.0 keeps the marks of the waiting lists when it loads such a state and
     * saves again, although it has gone on: the freeze is over, or a new one
     * has begun, with or without a list. They must not hold back the next one. */
    for (unsigned i = 0; i < sizeof(stale) / sizeof(stale[0]); ++i)
    {
        g_dev.dp.dpc_regs[DPC_STATUS_REG] = stale[i].saved;
        g_dev.dp.unread_end = 0x200;
        data = save(&size);
        assert(savestates_load_m64p(data, size));
        assert(g_dev.dp.dpc_regs[DPC_STATUS_REG] == stale[i].loaded && g_dev.dp.unread_end == 0);
        free(data);
    }
    memset(g_dev.dp.dpc_regs, 0, sizeof(held));
    g_dev.dp.unread_end = 0;
}

static void clear_device_time_state(void)
{
    memset(&g_dev.vi.raster, 0, sizeof(g_dev.vi.raster));
    g_dev.vi.next_event = 0;
    g_dev.vi.field_ended = 0;
    g_dev.vi.frame_due = 0;
    g_dev.ai.dma_end = 0;
    g_dev.ai.remainder = g_dev.ai.carry = 0;
    memset(g_dev.ai.fifo, 0, sizeof(g_dev.ai.fifo));
}

/* Times past where 32 bits (and Count) wrap come back whole, and a state
 * that has them keeps them whatever events are pending. */
static void device_times(void)
{
    const struct vi_raster raster = { .line = 37, .leap = 3, .line_start = INT64_C(0x123456789a), .remainder = 12345 };
    const mclock_t next = raster.line_start + 11605, end = INT64_C(0x2345678901);
    unsigned char* data;
    size_t size;

    g_dev.vi.device_time = g_dev.ai.device_time = 1;
    clear_device_time_state();
    g_dev.vi.raster = raster;
    g_dev.vi.next_event = next;
    g_dev.vi.field_ended = 1;
    g_dev.vi.frame_due = 1;
    g_dev.ai.dma_end = end;
    g_dev.ai.remainder = 54321;
    g_dev.ai.carry = 1;
    g_dev.ai.fifo[0].address = 0x1000;
    g_dev.ai.fifo[1].address = 0x3000;
    data = save(&size);

    clear_device_time_state();
    /* vi_line_start answers from here until line_until; it is the old raster's. */
    g_dev.vi.line_until = INT64_MAX;
    vi_event = raster.line_start + 5;
    ai_event = end + 5;
    assert(savestates_load_m64p(data, size));
    vi_event = ai_event = 0;
    assert(!signalled);
    assert(g_dev.vi.raster.line == 37 && g_dev.vi.raster.leap == 3 && g_dev.vi.raster.remainder == 12345);
    assert(g_dev.vi.raster.line_start == raster.line_start && g_dev.vi.next_event == next && g_dev.vi.field_ended == 1);
    assert(g_dev.vi.line_until == 0);
    assert(g_dev.vi.frame_due == 1);
    assert(g_dev.ai.dma_end == end && g_dev.ai.remainder == 54321 && g_dev.ai.carry == 1);
    assert(g_dev.ai.fifo[0].address == 0x1000 && g_dev.ai.fifo[1].address == 0x3000);
    free(data);

    /* A frame the session still owes is not the state's. */
    g_dev.vi.frame_due = 0;
    data = save(&size);
    g_dev.vi.frame_due = 1;
    assert(savestates_load_m64p(data, size));
    assert(g_dev.vi.frame_due == 0);
    free(data);
}

/* Makes a saved state one of an earlier core, which writes the AI chunk
 * without the bit that says its times are current. */
static void saved_by_earlier_core(unsigned char* data, size_t size)
{
    size_t at;
    for (at = 0; at + 36 <= size; at++)
        if (memcmp(data + at, "PRAI\1\0\0\0\30\0\0\0", 12) == 0)
        {
            assert(data[at + 32] & 2);
            data[at + 32] &= 1;
            return;
        }
    assert(!"no AI chunk");
}

/* An earlier core loads the end time and the carry, leaves them alone while it
 * plays other buffers, and saves them again. Going back a version and forward
 * again must neither lose the interrupt that core owed nor time the next
 * buffer from an end long past. */
static void state_that_went_through_an_earlier_core(void)
{
    static const struct { mclock_t end; uint32_t status, duration, signal; } cases[] = {
        { 0x100, 0x40000000u, 1000 * MCLOCK_PER_COUNT, MI_INTR_AI },     /* played on, nothing waiting */
        { 0x100, 0xc0000000u, 1000 * MCLOCK_PER_COUNT, 0 },              /* played on, one waiting */
        { INT64_C(0x500000100), 0x40000000u, 1000, 0 },                  /* still this core's buffer */
    };
    size_t i, size;

    for (i = 0; i < sizeof(cases) / sizeof(cases[0]); i++)
    {
        unsigned char* data;

        clear_device_time_state();
        g_dev.ai.fifo[0].duration = 1000;
        g_dev.ai.dma_end = cases[i].end;
        g_dev.ai.carry = 1;
        g_dev.ai.regs[AI_STATUS_REG] = cases[i].status;
        data = save(&size);
        saved_by_earlier_core(data, size);
        ai_event = INT64_C(0x500000100);
        signalled = 0;
        assert(savestates_load_m64p(data, size));
        assert(g_dev.ai.dma_end == ai_event && g_dev.ai.fifo[0].duration == cases[i].duration);
        assert(signalled == cases[i].signal && !g_dev.ai.carry);
        free(data);
    }
    ai_event = 0;
    signalled = 0;
    g_dev.ai.regs[AI_STATUS_REG] = 0;
    clear_device_time_state();
}

/* The buffers' addresses in an earlier core's state. A buffer that ends on an
 * 8 KiB boundary moves the next one 8 KiB on, so games write that one 8 KiB
 * lower, and with 8 KiB buffers in a row that is the address of the one
 * playing. Earlier cores gave all of Twisted Edge's buffers one address: the
 * waiting one has to go back to what the game wrote, or it plays what lies
 * behind the game's sound. With the AI idle the next buffer still gets the
 * carry. */
static void earlier_core_buffers(void)
{
    static const struct { int rom; uint32_t status, playing, length, waiting; int saved; uint32_t loaded, carry; } cases[] = {
        { TWISTED_EDGE, 0xc0000000u, 0x3f4000, 0x2000, 0x3f4000, 0, 0x3f2000, 0 },
        { TWISTED_EDGE, 0xc0000000u, 0x3f4000, 0x1000, 0x3f4000, 0, 0x3f4000, 0 },  /* no carry */
        { TWISTED_EDGE, 0xc0000000u, 0x3f4000, 0x2000, 0x3f2000, 0, 0x3f2000, 0 },  /* as the game wrote it */
        { TWISTED_EDGE, 0x40000000u, 0x3f4000, 0x2000, 0x3f4000, 0, 0x3f4000, 0 },  /* nothing waits */
        { NORMAL_ROM,   0xc0000000u, 0x3f4000, 0x2000, 0x3f4000, 0, 0x3f4000, 0 },  /* 8 KiB buffers in a row */
        { NORMAL_ROM,   0,           0x101800, 0x0800, 0x100000, 0, 0x100000, 1 },  /* idle: 0.3.0 saved no carry */
        { NORMAL_ROM,   0,           0x101800, 0x0800, 0x100000, 1, 0x100000, 1 },
        { NORMAL_ROM,   0,           0x101800, 0x0700, 0x100000, 1, 0x100000, 0 },  /* a carry long past */
        { NORMAL_ROM,   0,           0,        0,      0,        1, 0,        1 },  /* no samples: it waits */
    };
    size_t i, size;

    for (i = 0; i < sizeof(cases) / sizeof(cases[0]); i++)
    {
        unsigned char* data;

        clear_device_time_state();
        g_dev.ai.fifo[0].address = cases[i].playing;
        g_dev.ai.fifo[0].length = cases[i].length;
        g_dev.ai.fifo[1].address = cases[i].waiting;
        g_dev.ai.carry = cases[i].saved;
        g_dev.ai.regs[AI_STATUS_REG] = cases[i].status;
        g_dev.r4300.special_rom = cases[i].rom;
        data = save(&size);

        /* This core's own state keeps what it has. */
        assert(savestates_load_m64p(data, size));
        assert(g_dev.ai.fifo[1].address == cases[i].waiting && g_dev.ai.carry == (unsigned)cases[i].saved);

        saved_by_earlier_core(data, size);
        assert(savestates_load_m64p(data, size));
        assert(g_dev.ai.fifo[0].address == cases[i].playing);
        assert(g_dev.ai.fifo[1].address == cases[i].loaded && g_dev.ai.carry == cases[i].carry);
        free(data);
    }
    signalled = 0;
    g_dev.r4300.special_rom = NORMAL_ROM;
    g_dev.ai.regs[AI_STATUS_REG] = 0;
    clear_device_time_state();
}

/* An earlier core's state: no raster, and a buffer in flight with no end time,
 * whose duration is in Count. That core owed the game an interrupt at the
 * buffer's end, which this one gives at a start: with a buffer waiting the
 * start of that one gives it, without one the load does, or a game that queues
 * its next buffer from the interrupt would never play again. */
static void main_line_state_with_device_time(void)
{
    unsigned char* data;
    size_t size;

    g_dev.vi.device_time = g_dev.ai.device_time = 0;
    clear_device_time_state();
    g_dev.ai.fifo[0].duration = 1000;
    g_dev.ai.regs[AI_STATUS_REG] = 0xc0000000u;
    data = save(&size);
    saved_by_earlier_core(data, size);
    vi_event = INT64_C(0x500000004);
    ai_event = INT64_C(0x500000100);

    /* The buffer ends at the AI event with its duration in master units.
     * Without device time the VI loads as it was saved. */
    assert(savestates_load_m64p(data, size));
    assert(g_dev.vi.raster.line_start == 0 && g_dev.vi.next_event == 0);
    assert(g_dev.ai.dma_end == ai_event && g_dev.ai.fifo[0].duration == 1000 * MCLOCK_PER_COUNT);
    assert(!signalled);

    /* The same with nothing waiting. */
    free(data);
    clear_device_time_state();
    g_dev.ai.fifo[0].duration = 1000;
    g_dev.ai.regs[AI_STATUS_REG] = 0x40000000u;
    data = save(&size);
    saved_by_earlier_core(data, size);
    assert(savestates_load_m64p(data, size));
    assert(g_dev.ai.dma_end == ai_event && signalled == MI_INTR_AI);
    signalled = 0;

    /* With device time a field starts at the VI event. */
    g_dev.vi.device_time = g_dev.ai.device_time = 1;
    assert(savestates_load_m64p(data, size));
    assert(g_dev.vi.raster.line == 0 && g_dev.vi.raster.remainder == 0 && g_dev.vi.field_ended == 0);
    assert(g_dev.vi.raster.line_start == vi_event && g_dev.vi.next_event == vi_event);
    assert(g_dev.ai.dma_end == ai_event && g_dev.ai.fifo[0].duration == 1000 * MCLOCK_PER_COUNT);

    free(data);
    g_dev.vi.device_time = g_dev.ai.device_time = 0;
    vi_event = ai_event = 0;
    signalled = 0;
    g_dev.ai.regs[AI_STATUS_REG] = 0;
    clear_device_time_state();
}

/* The field bit such a state carries is the field its VI event ends: the old
 * timer turns it over there, for an interlaced picture only. The field that
 * device time starts at that event is the other one. Starting the same field
 * again showed every later field on the other field's lines. */
static void main_line_state_starts_the_next_field(void)
{
    static const uint32_t status[2] = { 0x3216, 0x3256 };
    unsigned int i;

    for (i = 0; i < 4; i++)
    {
        const unsigned int field = i & 1, interlaced = i >> 1;
        unsigned char* data;
        size_t size;

        clear_device_time_state();
        g_dev.vi.regs[VI_STATUS_REG] = status[interlaced];
        g_dev.vi.raster.field = field;
        data = save(&size);
        vi_event = INT64_C(0x500000004);

        assert(savestates_load_m64p(data, size));
        assert(g_dev.vi.raster.field == field);
        g_dev.vi.device_time = 1;
        assert(savestates_load_m64p(data, size));
        assert(g_dev.vi.raster.field == (field ^ interlaced));

        /* A state that has a raster has the raster's own field. */
        free(data);
        data = save(&size);
        assert(savestates_load_m64p(data, size));
        assert(g_dev.vi.raster.field == (field ^ interlaced));

        free(data);
        g_dev.vi.device_time = 0;
        vi_event = 0;
    }
    g_dev.vi.regs[VI_STATUS_REG] = 0;
    clear_device_time_state();
}

/* The time left of the PIF's parse of a joybus frame, whatever the clock says
 * when the state is loaded, beside the flag it shares a byte with. */
static void pif_parse(void)
{
    static const mclock_t left[] = { 0, 1, 196607 };
    size_t i, size;

    for (i = 0; i < 6; i++)
    {
        unsigned char* data;
        now = INT64_C(0x123456789a);
        /* A parse that is over leaves nothing to save. */
        g_dev.si.frame_parsed = left[i / 2] ? now + left[i / 2] : now - 5000;
        g_dev.si.pif.cic_challenge = i & 1;
        data = save(&size);
        now += 777;
        g_dev.si.frame_parsed = 0;
        g_dev.si.pif.cic_challenge = !(i & 1);
        assert(savestates_load_m64p(data, size));
        assert(g_dev.si.frame_parsed == now + left[i / 2] && g_dev.si.pif.cic_challenge == (i & 1));
        free(data);
    }
    now = g_dev.si.frame_parsed = 0;
    g_dev.si.pif.cic_challenge = 0;
}

/* The Transfer Pak's switches and its cartridge's banks. A state from a
 * session without the pak, which is smaller, loads with the pak off. */
static void transfer_pak(void)
{
    static const uint8_t rom[1];
    struct transferpak* pak = &g_dev.si.pif.controllers[0].transferpak;
    struct transferpak saved;
    unsigned char *without, *with;
    size_t without_size, with_size;

    without = save(&without_size);
    pak->gb_cart.rom = rom;
    pak->enabled = pak->cart_enabled = 1;
    pak->bank = 2;
    pak->reset_state = 2;
    pak->gb_cart.rom_bank = 0x145;
    pak->gb_cart.ram_bank = 9;
    pak->gb_cart.ram_enabled = pak->gb_cart.mode = 1;
    saved = *pak;
    with = save(&with_size);
    assert(with_size > without_size);

    assert(savestates_load_m64p(without, without_size));
    assert(!pak->enabled && !pak->cart_enabled && pak->gb_cart.rom_bank == 1);
    assert(!pak->gb_cart.ram_enabled && pak->gb_cart.rom == rom);

    assert(savestates_load_m64p(with, with_size));
    assert(memcmp(pak, &saved, sizeof(saved)) == 0);
    free(with);

    /* A bank an MBC3 cannot select would read past the clock's registers. */
    pak->gb_cart.mapper = GB_MBC3;
    pak->gb_cart.ram_bank = 0x0f;
    with = save(&with_size);
    assert(savestates_load_m64p(with, with_size));
    assert(pak->gb_cart.ram_bank <= 0x0c);

    memset(pak, 0, sizeof(*pak));
    assert(savestates_get_m64p_size() == without_size);
    free(without);
    free(with);
}

/* A state holds none of the save chips: loading one leaves the save as it is,
 * zeros included. */
static void sram_is_not_in_a_state(void)
{
    static uint8_t chip[SRAM_SIZE], before[SRAM_SIZE];
    unsigned char* data;
    size_t size;

    g_dev.pi.sram.data = chip;
    memset(chip, 0x5a, sizeof(chip));
    data = save(&size);
    memset(chip, 0, sizeof(chip));
    chip[0x2180] = 1;
    memcpy(before, chip, sizeof(chip));
    assert(savestates_load_m64p(data, size));
    assert(g_dev.pi.sram.data == chip && memcmp(chip, before, sizeof(chip)) == 0);
    g_dev.pi.sram.data = NULL;
    free(data);
}

int main(void)
{
    g_dev.ri.rdram.dram = ram;
    g_dev.ri.rdram.dram_size = sizeof(ram);
    gfx.viStatusChanged = vi_changed;
    gfx.viWidthChanged = vi_changed;
    rsp.getState = get_rsp;
    rsp.setState = set_rsp;
    cp0[CP0_STATUS_REG] = CP0_STATUS_FR;
    pc = 0x80000400;

    pi_domain_registers();
    sram_is_not_in_a_state();
    drawing_in_progress();
    earlier_drawing_time_versions();
    followed_depth();
    paks();
    cached_load();
    held_command_lists();
    transfer_pak();
    pif_parse();
    device_times();
    main_line_state_with_device_time();
    state_that_went_through_an_earlier_core();
    earlier_core_buffers();
    main_line_state_starts_the_next_field();
    return 0;
}

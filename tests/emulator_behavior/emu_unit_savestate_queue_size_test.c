/* A state's size must not depend on how many events are pending: RetroArch
 * sizes rewind and netplay buffers with one retro_serialize_size call, and
 * retro_serialize refuses a buffer smaller than the state. The event queue is
 * therefore written as a fixed EVENT_QUEUE_SAVE_SIZE section (16 entries, the
 * queue's capacity, and the terminator), zero after the terminator, so equal
 * machine states give equal bytes.
 *
 * Here the queue is a stub holding 0, 3 or 16 events: the measured size must
 * be the same for all and equal to the bytes written; a save over a dirty
 * buffer must give the same bytes as over a clean one; a state with a full
 * queue loads (all 16 events, then its trailers); and states in the older
 * layouts (trailers, or nothing, right after the terminator; no master clock
 * chunk) still load. */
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
/* The PRCP payload the load found (it reads the chunk before setting PC). */
static const unsigned char *cpu_loaded;
static int cpu_complete;
void cp0_savestate_load(const unsigned char *payload) { cpu_loaded = payload; }
uint32_t cp0_random_save(void) { return 31; }
void cp0_random_load(uint32_t word) { (void)word; }
void tlb_complete_loaded_entries(int entries_complete) { cpu_complete = entries_complete; }
void shuffle_fpr_data(uint32_t old_status, uint32_t new_status)
{ (void)old_status; (void)new_status; }
void cp0_update_count(void) { }
mclock_t master_clock_now(void) { return 0; }
void savestates_load_set_pc(uint32_t value) { pc = value; }
void StateChanged(m64p_core_param param, int value) { (void)param; (void)value; }
static void vi_changed(void) {}
static struct rsp_arch_state rsp_regs;
static int get_rsp(struct rsp_arch_state* state) { *state = rsp_regs; return 1; }
static void set_rsp(const struct rsp_arch_state* state) { (void)state; }

#define CLOCK_CHUNK (12 + SCHEDULER_SAVE_SIZE)

/* The stub queue: `pending` events of distinct types, in the core's layout. */
static unsigned pending;
static unsigned loaded_events;
static uint32_t loaded[EVENT_QUEUE_CAPACITY][2];
int save_eventqueue_infos(char* data)
{
    unsigned i;
    uint32_t end = 0xFFFFFFFFu;
    for (i = 0; i < pending; i++)
    {
        uint32_t entry[2] = { 1u << (i % 12), 0x1000u + 17 * i };
        memcpy(data + 8 * i, entry, 8);
    }
    memcpy(data + 8 * pending, &end, 4);
    return (int)(8 * pending + 4);
}
void save_master_clock(unsigned char* payload) { memset(payload, 0, SCHEDULER_SAVE_SIZE); }
int interrupt_wrap_marker_serviced(void) { return 1; }
void requeue_eventqueue(void) { }
void do_SP_Task(struct rsp_core *sp) { (void)sp; }
void remove_event(int type) { (void)type; }
int has_interrupt_event(int type) { (void)type; return 0; }
unsigned int get_event(int type) { (void)type; return 0; }
unsigned int vi_field_count(const struct vi_controller* vi) { (void)vi; return 0; }
/* The PRMC payload the load handed to the queue, or NULL for none. */
static const unsigned char *clock_loaded;
int scheduled_event_time(int type, mclock_t *time) { (void)type; (void)time; return 0; }
void vi_ensure_frame_end(struct vi_controller *vi) { (void)vi; }
void load_eventqueue_infos(char* data, int serviced, const unsigned char* saved_clock)
{
    (void)serviced;
    clock_loaded = saved_clock;
    loaded_events = 0;
    while (*(uint32_t*)(data + 8 * loaded_events) != 0xFFFFFFFFu && loaded_events < EVENT_QUEUE_CAPACITY)
    {
        memcpy(loaded[loaded_events], data + 8 * loaded_events, 8);
        loaded_events++;
    }
}

static unsigned char* save_exact(size_t* size, int dirty)
{
    unsigned char* data;
    size_t i;
    *size = savestates_get_m64p_size();
    assert(*size != 0);
    data = malloc(*size + 64);
    memset(data, dirty ? 0xAB : 0x5A, *size + 64);
    assert(savestates_save_m64p(data, *size + 64));
    for (i = *size; i < *size + 64; i++)
        assert(data[i] == (dirty ? 0xAB : 0x5A));
    assert(!savestates_save_m64p(data, *size - 1));
    assert(savestates_save_m64p(data, *size));
    return data;
}

/* The same state in the layout of cores before the fixed section: the queue
 * ends at its terminator and the trailers follow at once. */
static unsigned char* old_layout(const unsigned char* data, size_t size, size_t queue_at, unsigned events,
                                 int with_trailers, size_t* old_size)
{
    const size_t used = 8 * events + 4, trailers = size - queue_at - EVENT_QUEUE_SAVE_SIZE;
    unsigned char* old;
    *old_size = queue_at + used + (with_trailers ? trailers : 0);
    old = malloc(*old_size);
    memcpy(old, data, queue_at + used);
    if (with_trailers)
        memcpy(old + queue_at + used, data + queue_at + EVENT_QUEUE_SAVE_SIZE, trailers);
    return old;
}

int main(void)
{
    static const unsigned lengths[3] = { 0, 3, EVENT_QUEUE_CAPACITY };
    size_t sizes[3], size, queue_at, clock_at, old_size, i;
    unsigned char *data, *again, *old;
    unsigned k;

    g_dev.ri.rdram.dram = ram;
    g_dev.ri.rdram.dram_size = sizeof(ram);
    gfx.viStatusChanged = vi_changed;
    gfx.viWidthChanged = vi_changed;
    rsp.getState = get_rsp;
    rsp.setState = set_rsp;
    cp0[CP0_STATUS_REG] = CP0_STATUS_FR;
    pc = 0x80000400;
    assert(EVENT_QUEUE_SAVE_SIZE == 132);

    /* One size for every queue length, and it is the bytes written. */
    for (k = 0; k < 3; k++)
    {
        pending = lengths[k];
        data = save_exact(&sizes[k], 0);
        free(data);
    }
    assert(sizes[0] == sizes[1] && sizes[1] == sizes[2]);
    size = sizes[0];
    /* no renderer: PRCP, PRMC, PRPI, the device chunks, PRSP and PRIQ */
    queue_at = size - SAVESTATE_IRQ_CHUNK_SIZE - RSP_TRAILER_SIZE - SAVESTATE_DEVICE_CHUNKS_SIZE - SAVESTATE_PI_CHUNK_SIZE - CLOCK_CHUNK - (12 + CP0_SAVESTATE_PAYLOAD) - EVENT_QUEUE_SAVE_SIZE;

    /* Equal machine states give equal bytes, whatever was in the buffer; the
     * section is zero after the terminator. */
    pending = 3;
    data = save_exact(&size, 0);
    again = save_exact(&size, 1);
    assert(memcmp(data, again, size) == 0);
    clock_at = queue_at + EVENT_QUEUE_SAVE_SIZE + 12 + CP0_SAVESTATE_PAYLOAD;
    for (i = queue_at + 8 * 3 + 4; i < queue_at + EVENT_QUEUE_SAVE_SIZE; i++)
        assert(data[i] == 0);
    assert(memcmp(data + queue_at + EVENT_QUEUE_SAVE_SIZE, "PRCP", 4) == 0);
    assert(memcmp(data + clock_at, "PRMC\1\0\0\0", 8) == 0);
    assert(memcmp(data + clock_at + CLOCK_CHUNK, "PRPI", 4) == 0);
    assert(memcmp(data + clock_at + CLOCK_CHUNK + SAVESTATE_PI_CHUNK_SIZE, "PRSI", 4) == 0);
    assert(memcmp(data + clock_at + CLOCK_CHUNK + SAVESTATE_PI_CHUNK_SIZE + SAVESTATE_DEVICE_CHUNKS_SIZE, "PRSP", 4) == 0);
    assert(clock_at + CLOCK_CHUNK + SAVESTATE_PI_CHUNK_SIZE + SAVESTATE_DEVICE_CHUNKS_SIZE == size - SAVESTATE_IRQ_CHUNK_SIZE - RSP_TRAILER_SIZE);
    assert(memcmp(data + size - SAVESTATE_IRQ_CHUNK_SIZE, "PRIQ\1\0\0\0\1\0\0\0", 12) == 0);
    free(again);

    /* It loads: three events, then the chunks after the padding (the lock comes back). */
    free(data);
    g_dev.sp.rsp_task_locked = 1;
    data = save_exact(&size, 0);
    g_dev.sp.rsp_task_locked = 0;
    assert(savestates_load_m64p(data, size));
    assert(loaded_events == 3 && g_dev.sp.rsp_task_locked == 1);
    assert(cpu_loaded == data + queue_at + EVENT_QUEUE_SAVE_SIZE + 12 && cpu_complete);
    assert(clock_loaded == data + clock_at + 12);

    /* A state saved before the master clock has no PRMC: it loads, and the
     * queue is told to derive its clock. */
    old = malloc(size - CLOCK_CHUNK);
    memcpy(old, data, clock_at);
    memcpy(old + clock_at, data + clock_at + CLOCK_CHUNK, size - clock_at - CLOCK_CHUNK);
    g_dev.sp.rsp_task_locked = 0;
    loaded_events = 0;
    assert(savestates_load_m64p(old, size - CLOCK_CHUNK));
    assert(loaded_events == 3 && g_dev.sp.rsp_task_locked == 1 && clock_loaded == NULL);
    free(old);

    /* The same state in the older layout loads the same way, with and without
     * trailers. */
    old = old_layout(data, size, queue_at, 3, 1, &old_size);
    g_dev.sp.rsp_task_locked = 0;
    loaded_events = 0;
    assert(savestates_load_m64p(old, old_size));
    assert(loaded_events == 3 && g_dev.sp.rsp_task_locked == 1);
    assert(cpu_loaded == old + queue_at + 8 * 3 + 4 + 12 && cpu_complete);
    assert(clock_loaded == old + queue_at + 8 * 3 + 4 + 12 + CP0_SAVESTATE_PAYLOAD + 12);
    free(old);
    old = old_layout(data, size, queue_at, 3, 0, &old_size);
    g_dev.sp.rsp_task_locked = 1;
    loaded_events = 0;
    assert(savestates_load_m64p(old, old_size));
    assert(loaded_events == 3 && g_dev.sp.rsp_task_locked == 0);   /* no PRSP: lock dropped */
    assert(cpu_loaded == NULL && !cpu_complete);                     /* no PRCP: derived */
    assert(clock_loaded == NULL);
    free(old);
    free(data);

    /* A full queue: no padding, all 16 events, the chunks right after. */
    pending = EVENT_QUEUE_CAPACITY;
    g_dev.sp.rsp_task_locked = 1;
    data = save_exact(&size, 0);
    assert(size == sizes[0]);
    assert(memcmp(data + queue_at + EVENT_QUEUE_SAVE_SIZE - 4, "\xff\xff\xff\xff", 4) == 0);
    g_dev.sp.rsp_task_locked = 0;
    assert(savestates_load_m64p(data, size));
    assert(loaded_events == EVENT_QUEUE_CAPACITY && g_dev.sp.rsp_task_locked == 1);
    assert(loaded[15][0] == 1u << (15 % 12) && loaded[15][1] == 0x1000u + 17 * 15);
    free(data);
    return 0;
}

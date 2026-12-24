/* RetroArch sizes its rewind buffer once, at content load, before the first
 * frame; run-ahead and netplay size theirs once too. retro_serialize_size is
 * therefore answered from content load on, and must then already be the size
 * every later state has: savestates_get_m64p_size may read no machine state
 * (before the first frame the device is not created, the CPU has no PC and
 * the RSP plugin is not connected), and the PRHR size comes from the
 * configured RDRAM size (savestate_rdram_size) until the device exists.
 *
 * Here the "early" measurement runs with no RDRAM, a NULL PC and no RSP plugin
 * (reading any of them would crash), and must equal the size of a state
 * written once they exist, for the renderer hooks attached or not and for 4
 * and 8 MiB of RDRAM, and for a title whose drawing takes time at full speed
 * (machine_time_full_speed), which adds a chunk. */
#include "main/device.h"
#include "main/machine_time.h"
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
static int started;   /* the first frame has run: PC and the RSP plugin exist */
uint32_t* r4300_cp0_regs(void) { return cp0; }
int64_t* r4300_regs(void) { return regs; }
int64_t* r4300_mult_hi(void) { return &hi; }
int64_t* r4300_mult_lo(void) { return &lo; }
unsigned int* r4300_llbit(void) { return &link_bit; }
uint32_t* r4300_pc(void) { return started ? &pc : NULL; }
uint32_t* r4300_last_addr(void) { return &last_pc; }
unsigned int* r4300_next_interrupt(void) { return &next_event; }
int64_t* r4300_cp1_regs(void) { return fprs; }
uint32_t* r4300_cp1_fcr0(void) { return &fcr0; }
uint32_t* r4300_cp1_fcr31(void) { return &fcr31; }
void set_fpr_pointers(uint32_t status) { (void)status; }
void shuffle_fpr_data(uint32_t old_status, uint32_t new_status)
{ assert(started); (void)old_status; (void)new_status; }
void cp0_update_count(void) { }
mclock_t master_clock_now(void) { return 0; }
/* The PRCP chunk's CPU-side hooks (cp0.c, tlb.c), not linked here. */
void cp0_savestate_write(unsigned char *payload) { memset(payload, 0, CP0_SAVESTATE_PAYLOAD); }
void cp0_savestate_load(const unsigned char *payload) { (void)payload; }
uint32_t cp0_random_save(void) { return 31; }
void cp0_random_load(uint32_t word) { (void)word; }
void tlb_complete_loaded_entries(int entries_complete) { (void)entries_complete; }
void savestates_load_set_pc(uint32_t value) { pc = value; }
void StateChanged(m64p_core_param param, int value) { (void)param; (void)value; }
int save_eventqueue_infos(char* data) { memset(data, 0xff, 4); return 4; }
void save_master_clock(unsigned char* payload) { memset(payload, 0, SCHEDULER_SAVE_SIZE); }
int interrupt_wrap_marker_serviced(void) { return 1; }
void requeue_eventqueue(void) { }
void do_SP_Task(struct rsp_core *sp) { (void)sp; }
void remove_event(int type) { (void)type; }
int has_interrupt_event(int type) { (void)type; return 0; }
unsigned int get_event(int type) { (void)type; return 0; }
unsigned int vi_field_count(const struct vi_controller* vi) { (void)vi; return 0; }
int scheduled_event_time(int type, mclock_t *time) { (void)type; (void)time; return 0; }
void load_eventqueue_infos(char* data, int serviced, const unsigned char* saved_clock) { (void)data; }
void vi_ensure_frame_end(struct vi_controller *vi) { (void)vi; }
static void vi_changed(void) {}
static struct rsp_arch_state rsp_regs;
static int get_rsp(struct rsp_arch_state* state) { *state = rsp_regs; return 1; }
static void set_rsp(const struct rsp_arch_state* state) { (void)state; }

/* Renderer hooks that refuse to be asked before the first frame. */
static uint32_t noise_get(void) { assert(started); return 5; }
static void noise_set(uint32_t value) { (void)value; }
static void vi_get(unsigned char* payload) { assert(started); memset(payload, 0, SAVESTATE_VI_PAYLOAD); }
static void vi_set(const unsigned char* payload) { (void)payload; }
static int dp_get(unsigned char* payload) { assert(started); memset(payload, 0, SAVESTATE_DP_INGEST_PAYLOAD); return 1; }
static void dp_set(const unsigned char* payload) { (void)payload; }
static void hidden_get(unsigned char* packed, size_t size) { assert(started); memset(packed, 0xff, size); }
static void hidden_set(const unsigned char* packed, size_t size) { (void)packed; (void)size; }
static void live_get(unsigned char* payload) { assert(started); memset(payload, 0, SAVESTATE_LIVE_RDP_PAYLOAD); }
static void live_set(const unsigned char* payload, const unsigned char* loads) { (void)payload; (void)loads; }
static void loads_get(unsigned char* payload) { assert(started); memset(payload, 0, SAVESTATE_TEXTURE_LOADS_PAYLOAD); }
static void sync(void) { assert(started); }

static void attach(int on)
{
    savestate_renderer_sync = on ? sync : NULL;
    savestate_rdp_noise_get = on ? noise_get : NULL;
    savestate_rdp_noise_set = on ? noise_set : NULL;
    savestate_live_rdp_get = on ? live_get : NULL;
    savestate_live_rdp_set = on ? live_set : NULL;
    savestate_texture_loads_get = on ? loads_get : NULL;
    savestate_vi_state_get = on ? vi_get : NULL;
    savestate_vi_state_set = on ? vi_set : NULL;
    savestate_dp_ingest_get = on ? dp_get : NULL;
    savestate_dp_ingest_set = on ? dp_set : NULL;
    savestate_hidden_rdram_get = on ? hidden_get : NULL;
    savestate_hidden_rdram_set = on ? hidden_set : NULL;
}

/* Content loaded, nothing run yet: no device, no PC, no RSP plugin. */
static void content_loaded(size_t rdram_size)
{
    memset(&g_dev, 0, sizeof(g_dev));
    memset(&rsp, 0, sizeof(rsp));
    started = 0;
    savestate_rdram_size = rdram_size;
}

/* After the first frame: main_init has created the device, r4300_init has set
 * PC, the RSP plugin is connected. */
static void first_frame(size_t rdram_size)
{
    g_dev.ri.rdram.dram = ram;
    g_dev.ri.rdram.dram_size = rdram_size;
    gfx.viStatusChanged = vi_changed;
    gfx.viWidthChanged = vi_changed;
    rsp.getState = get_rsp;
    rsp.setState = set_rsp;
    cp0[CP0_STATUS_REG] = CP0_STATUS_FR;
    pc = 0x80000400;
    started = 1;
}

int main(void)
{
    static const size_t rdram_sizes[2] = { 4u << 20, 8u << 20 };
    unsigned r, on, timed;
    size_t plain = 0;

    for (on = 0; on < 2; on++)
        for (r = 0; r < 2; r++)
        for (timed = 0; timed < 2; timed++)
        {
            size_t early, later, i;
            unsigned char* data;

            attach((int)on);
            content_loaded(rdram_sizes[r]);
            assert(machine_time_full_speed(&g_dev, (int)timed) == (int)timed);
            early = savestates_get_m64p_size();
            assert(early != 0);
            if (!timed)
                plain = early;
            else
                assert(early > plain);

            first_frame(rdram_sizes[r]);
            later = savestates_get_m64p_size();
            assert(later == early);

            /* and it is the bytes a save writes */
            data = malloc(early + 64);
            memset(data, 0x5A, early + 64);
            assert(savestates_save_m64p(data, early + 64));
            for (i = early; i < early + 64; i++)
                assert(data[i] == 0x5A);
            assert(!savestates_save_m64p(data, early - 1));
            if (on)
                assert(memcmp(data + early - SAVESTATE_IRQ_CHUNK_SIZE - (12 + rdram_sizes[r] / 8), "PRHR", 4) == 0);
            free(data);
        }

    /* With the renderer, 8 MiB states are 512 KiB larger than 4 MiB ones
     * (PRHR); without it the RDRAM size does not change the size. */
    attach(1);
    content_loaded(4u << 20);
    {
        size_t four = savestates_get_m64p_size();
        content_loaded(8u << 20);
        assert(savestates_get_m64p_size() == four + (512u << 10));
    }
    attach(0);
    content_loaded(4u << 20);
    {
        size_t four = savestates_get_m64p_size();
        content_loaded(8u << 20);
        assert(savestates_get_m64p_size() == four);
    }
    return 0;
}

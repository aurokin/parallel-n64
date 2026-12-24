/* The "PRVI" savestate chunk carries ParaLLEl-RDP's VI frame state, whose
 * frame counter seeds the gamma-dither noise. A state saved at any frame and
 * loaded in a fresh process must hand the shaders the seeds the saving run
 * used (ADR-0019). States without the chunk still load and restart the VI
 * from a fresh renderer's state, whatever this process scanned out before. */
#include "main/device.h"
#include "main/rom.h"
#include "main/savestates.h"
#include "main/scheduler.h"
#include "plugin/plugin.h"
#include "r4300/cp0.h"
#include "r4300/cp1.h"
#include "r4300/tlb.h"
#include "rsp/rsp_state.h"
#include "vi_frame_state_model.h"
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
void cp0_savestate_load(const unsigned char *payload) { (void)payload; }
uint32_t cp0_random_save(void) { return 31; }
void cp0_random_load(uint32_t word) { (void)word; }
void tlb_complete_loaded_entries(int entries_complete) { (void)entries_complete; }
void shuffle_fpr_data(uint32_t old_status, uint32_t new_status)
{ (void)old_status; (void)new_status; }
void cp0_update_count(void) { }
mclock_t master_clock_now(void) { return 0; }
void savestates_load_set_pc(uint32_t value) { pc = value; }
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
void load_eventqueue_infos(char* data, int serviced, const unsigned char* saved_clock) { assert((unsigned char)data[0] == 0xff); }
void StateChanged(m64p_core_param param, int value) { (void)param; (void)value; }
void vi_ensure_frame_end(struct vi_controller *vi) { (void)vi; }
static void vi_changed(void) {}
static struct rsp_arch_state rsp_regs;
static int get_rsp(struct rsp_arch_state* state) { *state = rsp_regs; return 1; }
static void set_rsp(const struct rsp_arch_state* state) { (void)state; }

#define VI_CHUNK (12 + SAVESTATE_VI_PAYLOAD)
#define AFTER 24 /* frames run after the save point */

/* A game's VI frames: no origin during boot, then drawn frames with a blanked
 * stretch and an invalid one, so the blank history and the persist window are
 * live across the save point. */
static void frame(unsigned n, int* origin_zero, int* blank, int* invalid)
{
    *origin_zero = n < 3;
    *blank = n >= 40 && n < 43;
    *invalid = n >= 45 && n < 47;
}

/* Runs frames [from, to) and records each drawn frame's noise seed, or ~0,
 * into `seeds` unless it is NULL. */
static void run(unsigned from, unsigned to, uint32_t* seeds)
{
    unsigned n;
    for (n = from; n < to; n++)
    {
        int o, b, i;
        uint32_t seed;
        frame(n, &o, &b, &i);
        if (!vi_model_scanout(o, b, i, &seed))
            seed = ~0u;
        if (seeds)
            seeds[n - from] = seed;
    }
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

static uint32_t le32(const unsigned char* p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

int main(void)
{
    uint32_t plain[AFTER], saving[AFTER], loaded[AFTER];
    unsigned at;
    size_t size;
    unsigned char *data, *old;

    g_dev.ri.rdram.dram = ram;
    g_dev.ri.rdram.dram_size = sizeof(ram);
    gfx.viStatusChanged = vi_changed;
    gfx.viWidthChanged = vi_changed;
    rsp.getState = get_rsp;
    rsp.setState = set_rsp;
    cp0[CP0_STATUS_REG] = CP0_STATUS_FR;
    pc = 0x80000400;
    savestate_vi_state_get = vi_model_get;
    savestate_vi_state_set = vi_model_set;
    assert(vi_model_payload_size() == SAVESTATE_VI_PAYLOAD);

    /* Save points before, inside and after the blank and invalid stretches. */
    for (at = 2; at <= 50; at++)
    {
        uint32_t boot;

        /* The run that never saves. */
        vi_model_power_on();
        run(0, at, NULL);
        run(at, at + AFTER, plain);

        /* The saving run: saving changes nothing it draws. */
        vi_model_power_on();
        run(0, at, NULL);
        data = save(&size);
        assert(memcmp(data + size - SAVESTATE_IRQ_CHUNK_SIZE - VI_CHUNK, "PRVI", 4) == 0);
        assert(le32(data + size - SAVESTATE_IRQ_CHUNK_SIZE - VI_CHUNK + 4) == 1 && le32(data + size - SAVESTATE_IRQ_CHUNK_SIZE - VI_CHUNK + 8) == SAVESTATE_VI_PAYLOAD);
        assert(memcmp(data + size - SAVESTATE_IRQ_CHUNK_SIZE - VI_CHUNK - RSP_TRAILER_SIZE, "PRSP", 4) == 0);
        run(at, at + AFTER, saving);
        assert(memcmp(saving, plain, sizeof(plain)) == 0);

        /* A fresh process: one boot frame of its own, then the load. */
        vi_model_power_on();
        vi_model_scanout(1, 0, 0, &boot);
        assert(savestates_load_m64p(data, size));
        run(at, at + AFTER, loaded);
        assert(memcmp(loaded, plain, sizeof(plain)) == 0);
        free(data);
    }

    /* From here on, one state saved at frame 30. */
    vi_model_power_on();
    run(0, 30, NULL);
    data = save(&size);
    run(30, 30 + AFTER, plain);

    /* A state from before the chunk still loads (the size gate counts the
     * chunk as optional) and restarts the VI as a fresh renderer would, even
     * in a process that has drawn frames: its first drawn frame has seed 0. */
    old = malloc(size - SAVESTATE_IRQ_CHUNK_SIZE - VI_CHUNK);
    memcpy(old, data, size - SAVESTATE_IRQ_CHUNK_SIZE - VI_CHUNK);
    vi_model_power_on();
    run(0, 30, NULL);
    assert(savestates_load_m64p(old, size - SAVESTATE_IRQ_CHUNK_SIZE - VI_CHUNK));
    run(30, 30 + AFTER, loaded);
    assert(loaded[0] == 0);
    assert(memcmp(loaded, plain, sizeof(plain)) != 0);
    free(old);

    /* An unknown chunk between PRSP and PRVI is skipped by its length. */
    old = malloc(size + 20);
    memcpy(old, data, size - SAVESTATE_IRQ_CHUNK_SIZE - VI_CHUNK);
    memcpy(old + size - SAVESTATE_IRQ_CHUNK_SIZE - VI_CHUNK, "ZZZZ\1\0\0\0\x08\0\0\0abcdefgh", 20);
    memcpy(old + size - SAVESTATE_IRQ_CHUNK_SIZE - VI_CHUNK + 20, data + size - SAVESTATE_IRQ_CHUNK_SIZE - VI_CHUNK, VI_CHUNK + SAVESTATE_IRQ_CHUNK_SIZE);
    vi_model_power_on();
    assert(savestates_load_m64p(old, size + 20));
    run(30, 30 + AFTER, loaded);
    assert(memcmp(loaded, plain, sizeof(plain)) == 0);

    /* A PRVI version this core does not know loads like a missing chunk. */
    old[size - SAVESTATE_IRQ_CHUNK_SIZE - VI_CHUNK + 20 + 4] = 2;
    vi_model_power_on();
    run(0, 30, NULL);
    assert(savestates_load_m64p(old, size + 20));
    run(30, 30 + AFTER, loaded);
    assert(loaded[0] == 0);
    free(old);
    free(data);

    /* Without ParaLLEl-RDP no chunk is written; PRSP stays last before PRIQ. */
    savestate_vi_state_get = NULL;
    savestate_vi_state_set = NULL;
    data = save(&size);
    assert(memcmp(data + size - SAVESTATE_IRQ_CHUNK_SIZE - RSP_TRAILER_SIZE, "PRSP", 4) == 0);
    free(data);
    return 0;
}

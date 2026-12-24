/* ParaLLEl-RDP's machine state in savestates: the DP ingest's partial command
 * ("PRDC") and RDRAM's hidden bits ("PRHR") after PRVI. Checked here, with the
 * renderer replaced by hooks that record their calls:
 *  - savestates_get_m64p_size (what retro_serialize_size returns) is exactly
 *    the number of bytes a save writes, with and without the renderer, and a
 *    fixed number for a configuration (it calls no renderer hook);
 *  - the renderer is drained before RDRAM is written, so a write it still had
 *    outstanding is in the saved RDRAM;
 *  - the chunks' order and sizes (PRHR: dram_size / 8, so 1 MiB for 8 MiB of
 *    RDRAM and 512 KiB for 4 MiB);
 *  - a load hands the payloads back, and a state without the chunks loads and
 *    hands NULL (nothing pending, hidden RDRAM all 3s). */
#include "main/device.h"
#include "main/rom.h"
#include "main/savestates.h"
#include "main/scheduler.h"
#include "plugin/plugin.h"
#include "r4300/cp0.h"
#include "r4300/cp1.h"
#include "r4300/tlb.h"
#include "ri/rdram_bus.h"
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
void load_eventqueue_infos(char* data, int serviced, const unsigned char* saved_clock) { (void)data; }
void StateChanged(m64p_core_param param, int value) { (void)param; (void)value; }
void vi_ensure_frame_end(struct vi_controller *vi) { (void)vi; }
static void vi_changed(void) {}
static struct rsp_arch_state rsp_regs;
static int get_rsp(struct rsp_arch_state* state) { *state = rsp_regs; return 1; }
static void set_rsp(const struct rsp_arch_state* state) { (void)state; }

/* The renderer, as hooks. */
#define LATE_WORD 100            /* RDRAM word a still-running RDP command writes */
#define LATE_VALUE 0xCAFEF00Du
static unsigned syncs, noise_gets, vi_gets, dp_gets, hidden_gets;
static const unsigned char *dp_loaded, *hidden_loaded;
static size_t hidden_loaded_size;
static unsigned dp_sets, hidden_sets;
static void sync(void) { ++syncs; ram[LATE_WORD] = LATE_VALUE; }
static uint32_t noise_get(void) { ++noise_gets; return 77; }
static unsigned noise_sets;
static uint32_t noise_loaded;
static void noise_set(uint32_t value) { ++noise_sets; noise_loaded = value; }
static void vi_get(unsigned char* payload) { ++vi_gets; memset(payload, 0, SAVESTATE_VI_PAYLOAD); }
static void vi_set(const unsigned char* payload) { (void)payload; }
static int dp_get(unsigned char* payload)
{
    size_t i;
    ++dp_gets;
    for (i = 0; i < SAVESTATE_DP_INGEST_PAYLOAD; i++)
        payload[i] = (unsigned char)(0x40 + i);
    return 1;
}
static void dp_set(const unsigned char* payload) { ++dp_sets; dp_loaded = payload; }
static void hidden_get(unsigned char* packed, size_t size)
{
    size_t i;
    ++hidden_gets;
    for (i = 0; i < size; i++)
        packed[i] = (unsigned char)(i * 7 + (i >> 12));
}
static void hidden_set(const unsigned char* packed, size_t size)
{
    ++hidden_sets;
    hidden_loaded = packed;
    hidden_loaded_size = size;
}

static const unsigned char *live_loaded;
static unsigned live_sets;
static int live_given = 1;
static void live_get(unsigned char *bytes)
{
    memset(bytes, 0x75, SAVESTATE_LIVE_RDP_PAYLOAD);
    bytes[SAVESTATE_LIVE_RDP_GIVEN] = (unsigned char)live_given;
}
static const unsigned char *texture_loads_loaded;
static void live_set(const unsigned char *bytes, const unsigned char *loads) { ++live_sets; live_loaded = bytes; texture_loads_loaded = loads; }
static void texture_loads_get(unsigned char *bytes) { memset(bytes, 0x76, SAVESTATE_TEXTURE_LOADS_PAYLOAD); }

static void attach(int on)
{
    savestate_live_rdp_get = on ? live_get : NULL;
    savestate_live_rdp_set = on ? live_set : NULL;
    savestate_texture_loads_get = on ? texture_loads_get : NULL;
    savestate_renderer_sync = on ? sync : NULL;
    savestate_rdp_noise_get = on ? noise_get : NULL;
    savestate_rdp_noise_set = on ? noise_set : NULL;
    savestate_vi_state_get = on ? vi_get : NULL;
    savestate_vi_state_set = on ? vi_set : NULL;
    savestate_dp_ingest_get = on ? dp_get : NULL;
    savestate_dp_ingest_set = on ? dp_set : NULL;
    savestate_hidden_rdram_get = on ? hidden_get : NULL;
    savestate_hidden_rdram_set = on ? hidden_set : NULL;
}

static uint32_t le32(const unsigned char* p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

/* Saves into a buffer with a guard band; checks the save wrote exactly the
 * measured size. */
static unsigned char* save_exact(size_t* size)
{
    unsigned char* data;
    size_t i;
    *size = savestates_get_m64p_size();
    assert(*size != 0);
    data = malloc(*size + 64);
    memset(data, 0x5A, *size + 64);
    assert(savestates_save_m64p(data, *size + 64));
    for (i = *size; i < *size + 64; i++)
        assert(data[i] == 0x5A);
    assert(!savestates_save_m64p(data, *size - 1));
    assert(savestates_save_m64p(data, *size));
    return data;
}

int main(void)
{
    const size_t prhr_8 = 12 + (8u << 20) / 8, prdc = 12 + SAVESTATE_DP_INGEST_PAYLOAD,
                 prtl = 12 + SAVESTATE_TEXTURE_LOADS_PAYLOAD, prrg = 12 + SAVESTATE_LIVE_RDP_PAYLOAD + prtl;
    size_t size, size4, bare, i, rdram_at = 0;
    unsigned char *data, *old;

    g_dev.ri.rdram.dram = ram;
    g_dev.ri.rdram.dram_size = sizeof(ram);
    gfx.viStatusChanged = vi_changed;
    gfx.viWidthChanged = vi_changed;
    rsp.getState = get_rsp;
    rsp.setState = set_rsp;
    cp0[CP0_STATUS_REG] = CP0_STATUS_FR;
    pc = 0x80000400;
    ram[0] = 0x13572468u;
    ram[1] = 0x9ABCDEF0u;

    /* Without the renderer: no renderer chunk, PRSP last before PRIQ, size exact. */
    attach(0);
    data = save_exact(&bare);
    assert(memcmp(data + bare - SAVESTATE_IRQ_CHUNK_SIZE - RSP_TRAILER_SIZE, "PRSP", 4) == 0);

    /* Loaded with the renderer, it gives the noise seed of a fresh one rather
     * than leaving the count the process has reached. */
    attach(1);
    assert(savestates_load_m64p(data, bare));
    assert(noise_sets == 1 && noise_loaded == 0);
    /* The RDP registers of the session stay: the state was made at full speed. */
    assert(live_sets == 0);
    syncs = dp_sets = hidden_sets = 0;
    free(data);

    /* With it: measuring calls no hook and gives the same number every time. */
    attach(1);
    size = savestates_get_m64p_size();
    assert(size == savestates_get_m64p_size());
    assert(syncs == 0 && noise_gets == 0 && vi_gets == 0 && dp_gets == 0 && hidden_gets == 0);
    assert(size == bare + 12 + prrg + 24 + prdc + prhr_8);   /* PRDP, PRRG, PRTL, PRVI, PRDC, PRHR */

    data = save_exact(&size);
    /* Two complete saves in save_exact (and one that did not fit). */
    assert(syncs >= 2 && dp_gets >= 2 && hidden_gets >= 2);

    /* Order and sizes at the end: ... PRSP, PRRG, PRTL, PRVI, PRDC, PRHR, PRIQ. */
    assert(memcmp(data + size - SAVESTATE_IRQ_CHUNK_SIZE - prhr_8, "PRHR", 4) == 0);
    assert(le32(data + size - SAVESTATE_IRQ_CHUNK_SIZE - prhr_8 + 4) == 1 && le32(data + size - SAVESTATE_IRQ_CHUNK_SIZE - prhr_8 + 8) == (8u << 20) / 8);
    assert(memcmp(data + size - SAVESTATE_IRQ_CHUNK_SIZE - prhr_8 - prdc, "PRDC", 4) == 0);
    assert(le32(data + size - SAVESTATE_IRQ_CHUNK_SIZE - prhr_8 - prdc + 8) == SAVESTATE_DP_INGEST_PAYLOAD);
    assert(memcmp(data + size - SAVESTATE_IRQ_CHUNK_SIZE - prhr_8 - prdc - 24, "PRVI", 4) == 0);
    assert(memcmp(data + size - SAVESTATE_IRQ_CHUNK_SIZE - prhr_8 - prdc - 24 - prrg, "PRRG", 4) == 0);
    assert(memcmp(data + size - SAVESTATE_IRQ_CHUNK_SIZE - prhr_8 - prdc - 24 - prtl, "PRTL", 4) == 0);
    assert(memcmp(data + size - SAVESTATE_IRQ_CHUNK_SIZE - prhr_8 - prdc - 24 - prrg - RSP_TRAILER_SIZE, "PRSP", 4) == 0);

    /* The renderer was drained before RDRAM was written. */
    for (i = 0; i + 8 <= size; i += 4)
        if (le32(data + i) == 0x13572468u && le32(data + i + 4) == 0x9ABCDEF0u)
        {
            rdram_at = i;
            break;
        }
    assert(rdram_at != 0);
    assert(le32(data + rdram_at + 4 * LATE_WORD) == LATE_VALUE);

    /* A load hands back what was saved. */
    ram[LATE_WORD] = 0;
    assert(savestates_load_m64p(data, size));
    assert(noise_sets == 2 && noise_loaded == 77);
    assert(live_sets == 1 && live_loaded && live_loaded[0] == 0x75);
    assert(texture_loads_loaded == data + size - SAVESTATE_IRQ_CHUNK_SIZE - prhr_8 - prdc - 24 - prtl + 12);
    assert(texture_loads_loaded[0] == 0x76 && texture_loads_loaded[SAVESTATE_TEXTURE_LOADS_PAYLOAD - 1] == 0x76);
    assert(dp_sets == 1 && dp_loaded == data + size - SAVESTATE_IRQ_CHUNK_SIZE - prhr_8 - prdc + 12);
    assert(dp_loaded[0] == 0x40 && dp_loaded[SAVESTATE_DP_INGEST_PAYLOAD - 1] == (unsigned char)(0x40 + 175));
    assert(hidden_sets == 1 && hidden_loaded == data + size - SAVESTATE_IRQ_CHUNK_SIZE - prhr_8 + 12 && hidden_loaded_size == (8u << 20) / 8);
    assert(hidden_loaded[(8u << 20) / 8 - 1] == (unsigned char)((((8u << 20) / 8 - 1) * 7) + (((8u << 20) / 8 - 1) >> 12)));

    /* A state from before the chunks (ends at PRVI) loads; both get NULL. */
    old = malloc(size - SAVESTATE_IRQ_CHUNK_SIZE - prhr_8 - prdc);
    memcpy(old, data, size - SAVESTATE_IRQ_CHUNK_SIZE - prhr_8 - prdc);
    assert(savestates_load_m64p(old, size - SAVESTATE_IRQ_CHUNK_SIZE - prhr_8 - prdc));
    assert(dp_sets == 2 && dp_loaded == NULL);
    assert(hidden_sets == 2 && hidden_loaded == NULL);
    free(old);

    /* One saved while no renderer ran (or by 0.4.0 at N64 speed): at full speed
     * the session's registers stay. */
    live_given = 0;
    old = save_exact(&size4);
    live_sets = 0;
    assert(size4 == size && savestates_load_m64p(old, size4) && live_sets == 0);
    free(old);
    live_given = 1;

    /* 4 MiB of RDRAM: a 512 KiB PRHR, and an 8 MiB state still loads there,
     * handing its whole payload over (the renderer fills what it covers). */
    g_dev.ri.rdram.dram_size = 4u << 20;
    free(save_exact(&size4));
    assert(size4 == size - (4u << 20) / 8);
    assert(savestates_load_m64p(data, size));
    assert(hidden_loaded_size == (8u << 20) / 8);
    free(data);

    g_dev.sp.timeslice = 1;
    data = save_exact(&size);
    assert(size == size4 + 24 /* PRTS */ + 12 + RDRAM_BUS_SAVE_SIZE);
    /* The RSP's DMA on the RDRAM bus, last before PRIQ. */
    {
        const unsigned char* bus = data + size - SAVESTATE_IRQ_CHUNK_SIZE - 12 - RDRAM_BUS_SAVE_SIZE;
        assert(memcmp(bus, "PRRB", 4) == 0 && le32(bus + 4) == 2 && le32(bus + 8) == RDRAM_BUS_SAVE_SIZE);
    }
    assert(savestates_load_m64p(data, size));
    assert(live_loaded && live_loaded[0] == 0x75 && live_loaded[SAVESTATE_LIVE_RDP_PAYLOAD - 1] == 0x75);
    free(data);

    /* A state with them but without the texture loads, as 0.4.0 makes at N64 speed. */
    savestate_texture_loads_get = NULL;
    live_given = 0;
    data = save_exact(&size);
    assert(savestates_load_m64p(data, size));
    assert(live_loaded && live_loaded[0] == 0x75 && texture_loads_loaded == NULL);
    free(data);

    /* A state without the live RDP registers, with the time slice: power-on ones. */
    attach(0);
    data = save_exact(&size);
    attach(1);
    live_sets = 0;
    assert(savestates_load_m64p(data, size));
    assert(live_sets == 1 && live_loaded == NULL);
    free(data);
    return 0;
}

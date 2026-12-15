/* Device registers and timing state survive a save and a load (ADR-0019):
 * what a state does not carry, a loaded run computes differently from the
 * run that saved it.
 *
 * The PI's domain 2 timing registers (save memory and the 64DD) had their
 * slots filled with domain 1's values, so a loaded run timed domain 2
 * transfers with the cartridge's timing. */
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
void tlb_complete_loaded_entries(int entries_complete) { (void)entries_complete; }
void shuffle_fpr_data(uint32_t old_status, uint32_t new_status)
{ (void)old_status; (void)new_status; }
void update_x86_rounding_mode(uint32_t value) { (void)value; }
void cp0_update_count(void) { }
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
void load_eventqueue_infos(char* data, int serviced, const unsigned char* saved_clock) { (void)data; (void)serviced; (void)saved_clock; }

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
    return 0;
}

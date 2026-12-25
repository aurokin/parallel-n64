/* A hard reset (reset_hard -> poweron_device) returns every component to its
 * power-on state, RDRAM included; the renderer's machine state must follow,
 * so a run that resets then draws what a fresh power-on draws. poweron_device
 * calls the renderer hook first, before RDRAM is cleared, so no renderer write
 * lands after the clear. Here the hook drives the VI frame state
 * (vi_frame_state.hpp) whose counter seeds the gamma-dither noise; the other
 * components are stubs that record the order they power on in. */
#include "main/device.h"
#include "vi_frame_state_model.h"
#undef NDEBUG
#include <assert.h>
#include <string.h>

struct device g_dev;
int g_gs_vi_counter;
/* savestates.c finishes a CPU write in flight when loading a state without PRPI. */
int pi_finish_io_write(struct pi_controller* pi, uint32_t* latch) { (void)pi; (void)latch; return 0; }

static const char* order[16];
static unsigned steps;
static void step(const char* name) { assert(steps < 16); order[steps++] = name; }

void init_r4300(struct r4300_core* r4300, unsigned int emumode, unsigned int count_per_op, int special_rom)
{ (void)r4300; (void)emumode; (void)count_per_op; (void)special_rom; }
void init_rdp(struct rdp_core* dp, struct r4300_core* r4300, struct rsp_core* sp, struct ri_controller* ri)
{ (void)dp; (void)r4300; (void)sp; (void)ri; }
void init_rsp(struct rsp_core* sp, struct r4300_core* r4300, struct rdp_core* dp, struct ri_controller* ri,
              uint32_t audio_signal)
{ (void)sp; (void)r4300; (void)dp; (void)ri; (void)audio_signal; }
void init_ai(struct ai_controller* ai, void* user_data,
             void (*set_audio_format)(void*, unsigned int, unsigned int),
             void (*push_audio_samples)(void*, const void*, size_t),
             struct r4300_core* r4300, struct ri_controller* ri, struct vi_controller* vi,
             unsigned int fixed_audio_pos)
{ (void)ai; (void)user_data; (void)set_audio_format; (void)push_audio_samples; (void)r4300; (void)ri; (void)vi; (void)fixed_audio_pos; }
void init_pi(struct pi_controller* pi, uint8_t* rom, size_t rom_size, uint8_t* ddrom, size_t ddrom_size,
             void* flashram_user_data, void (*flashram_save)(void*), uint8_t* flashram_data,
             void* sram_user_data, void (*sram_save)(void*), uint8_t* sram_data,
             struct r4300_core* r4300, struct ri_controller* ri)
{ (void)pi; (void)rom; (void)rom_size; (void)ddrom; (void)ddrom_size; (void)flashram_user_data; (void)flashram_save;
  (void)flashram_data; (void)sram_user_data; (void)sram_save; (void)sram_data; (void)r4300; (void)ri; }
void init_ri(struct ri_controller* ri, uint32_t* dram, size_t dram_size)
{ (void)ri; (void)dram; (void)dram_size; }
void init_si(struct si_controller* si, void* eeprom_user_data, void (*eeprom_save)(void*), uint8_t* eeprom_data,
             size_t eeprom_size, uint16_t eeprom_id, void* af_rtc_user_data,
             const struct tm* (*af_rtc_get_time)(void*), const uint8_t* ipl3,
             struct r4300_core* r4300, struct ri_controller* ri)
{ (void)si; (void)eeprom_user_data; (void)eeprom_save; (void)eeprom_data; (void)eeprom_size; (void)eeprom_id;
  (void)af_rtc_user_data; (void)af_rtc_get_time; (void)ipl3; (void)r4300; (void)ri; }
void init_vi(struct vi_controller* vi, unsigned int clock, unsigned int expected_refresh_rate, struct r4300_core* r4300)
{ (void)vi; (void)clock; (void)expected_refresh_rate; (void)r4300; }
void init_dd(struct dd_controller* dd, struct r4300_core* r4300, uint8_t* dd_disk, size_t dd_disk_size)
{ (void)dd; (void)r4300; (void)dd_disk; (void)dd_disk_size; }

void poweron_r4300(struct r4300_core* r4300) { (void)r4300; step("r4300"); }
void poweron_rdp(struct rdp_core* dp) { (void)dp; step("rdp"); }
void poweron_rsp(struct rsp_core* sp) { (void)sp; step("rsp"); }
void poweron_ai(struct ai_controller* ai) { (void)ai; step("ai"); }
void poweron_pi(struct pi_controller* pi) { (void)pi; step("pi"); }
void poweron_ri(struct ri_controller* ri) { (void)ri; step("ri (clears RDRAM)"); }
void poweron_si(struct si_controller* si) { (void)si; step("si"); }
void poweron_vi(struct vi_controller* vi) { (void)vi; step("vi"); }
void poweron_dd(struct dd_controller* dd) { (void)dd; step("dd"); }
void poweron_memory(void) { step("memory"); }
void add_interrupt_event_count(int type, unsigned int count) { (void)type; (void)count; }
void vi_restart(struct vi_controller* vi) { (void)vi; }
void rdram_bus_attach(void) {}

static void renderer_power_on(void)
{
    step("renderer");
    vi_model_power_on();
}

#define FRAMES 60

/* A game's VI frames from power-on: no origin while booting, then drawn
 * frames with a blanked and an invalid stretch. */
static void boot_frame(unsigned n, int* origin_zero, int* blank, int* invalid)
{
    *origin_zero = n < 4;
    *blank = n >= 20 && n < 23;
    *invalid = n >= 30 && n < 32;
}

static void run(uint32_t* seeds)
{
    unsigned n;
    for (n = 0; n < FRAMES; n++)
    {
        int o, b, i;
        uint32_t seed;
        boot_frame(n, &o, &b, &i);
        seeds[n] = vi_model_scanout(o, b, i, &seed) ? seed : ~0u;
    }
}

/* Frames of the run before the reset, ending blank and with an invalid frame
 * just drawn over, so every piece of the frame state is away from power-on. */
static void play_before_reset(void)
{
    unsigned n;
    uint32_t seed;
    for (n = 0; n < 500; n++)
        vi_model_scanout(n < 4, 0, n == 497, &seed);
    vi_model_scanout(0, 1, 0, &seed);
}

int main(void)
{
    uint32_t fresh[FRAMES], after_reset[FRAMES];
    unsigned i, renderer_at = 99, ri_at = 99;

    /* Power-on, then N frames. */
    vi_model_power_on();
    run(fresh);

    /* Play, hard reset (poweron_device, as reset_hard calls it), N frames. */
    poweron_renderer = renderer_power_on;
    vi_model_power_on();
    play_before_reset();
    steps = 0;
    poweron_device(&g_dev);
    run(after_reset);
    assert(memcmp(after_reset, fresh, sizeof(fresh)) == 0);

    /* The renderer powers on first, before RDRAM is cleared. */
    for (i = 0; i < steps; i++)
    {
        if (strcmp(order[i], "renderer") == 0)
            renderer_at = i;
        if (strcmp(order[i], "ri (clears RDRAM)") == 0)
            ri_at = i;
    }
    assert(renderer_at == 0 && ri_at < steps);

    /* Without the hook the counters carry on from the run before the reset:
     * the seeds differ from a fresh power-on's. */
    poweron_renderer = NULL;
    vi_model_power_on();
    play_before_reset();
    steps = 0;
    poweron_device(&g_dev);
    run(after_reset);
    assert(memcmp(after_reset, fresh, sizeof(fresh)) != 0);
    return 0;
}

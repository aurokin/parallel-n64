/* The real AI feeding the real backend while no buffer plays: a frame's idle
 * time is a frame of sound at the frontend, from power-on, whatever rate the
 * last session left in the backend and whatever rate the game sets before its
 * first buffer. The AI counts idle time in the DAC's samples and the backend
 * resamples them, so the two have to agree on the rate. */
#include "main/device.h"
#include "plugin/audio_libretro/audio_plugin.h"
#include "r4300/r4300_core.h"

#include <libretro.h>
#undef NDEBUG
#include <assert.h>
#include <string.h>

void set_audio_format_via_libretro(void* user_data, unsigned int frequency, unsigned int bits);
void push_audio_samples_via_libretro(void* user_data, const void* buffer, size_t size);

/* Symbols the resampler's driver lookup references but never reaches here. */
int config_userdata_get_float(void *u, const char *k, float *v, float d) { (void)u; (void)k; *v = d; return 0; }
int config_userdata_get_int(void *u, const char *k, int *v, int d) { (void)u; (void)k; *v = d; return 0; }
int config_userdata_get_hex(void *u, const char *k, unsigned *v, unsigned d) { (void)u; (void)k; *v = d; return 0; }
int config_userdata_get_float_array(void *u, const char *k, float **v, unsigned *n, const float *d, unsigned nd)
{ (void)u; (void)k; (void)v; (void)n; (void)d; (void)nd; return 0; }
int config_userdata_get_int_array(void *u, const char *k, int **v, unsigned *n, const int *d, unsigned nd)
{ (void)u; (void)k; (void)v; (void)n; (void)d; (void)nd; return 0; }
int config_userdata_get_string(void *u, const char *k, char **o, const char *d) { (void)u; (void)k; (void)o; (void)d; return 0; }
void config_userdata_free(void *p) { (void)p; }

struct device g_dev;
static uint32_t cp0_regs[CP0_REGS_COUNT];
static mclock_t now;
void cp0_update_count(void) {}
uint32_t* r4300_cp0_regs(void) { return cp0_regs; }
mclock_t master_clock_now(void) { return now; }
/* No buffer is queued here. */
void schedule_event_at(int type, mclock_t time) { (void)type; (void)time; assert(0); }
int scheduled_event_time(int type, mclock_t* time) { (void)type; (void)time; return 0; }
unsigned int get_event(int type) { (void)type; return 0; }
void add_interrupt_event(int type, unsigned int delay) { (void)type; (void)delay; assert(0); }
void raise_rcp_interrupt(struct r4300_core* cpu, uint32_t intr) { (void)cpu; (void)intr; }
void signal_rcp_interrupt(struct r4300_core* cpu, uint32_t intr) { (void)cpu; (void)intr; }
void clear_rcp_interrupt(struct r4300_core* cpu, uint32_t intr) { (void)cpu; (void)intr; }

static size_t received;
static size_t frontend(const int16_t *data, size_t frames) { (void)data; received += frames; return frames; }
retro_audio_sample_batch_t audio_batch_cb = frontend;

enum { FIELD = 811125 };   /* Counts, 60 to a second of sound */

/* A second of frames in which nothing plays: each is a frame of sound to
 * within one sample at `rate`. */
static void idle_second(unsigned rate)
{
   const size_t sample = 44100 / rate + 2;
   unsigned i;
   for (i = 0; i < 60; i++)
   {
      received = 0;
      now += mclock_from_count(FIELD);
      ai_hand_over_played(&g_dev.ai);
      assert(received + sample >= 735 && received <= 735 + sample);
   }
}

int main(void)
{
   /* The last three, 24 to 12 MHz, are beyond what the resampler can step. */
   static const uint32_t dacrates[] = { 1520, 2206, 1103, 0x3fff, 131, 1, 2, 3 };
   size_t i;

   g_dev.vi.clock = 48681812;
   g_dev.vi.delay = FIELD;
   g_dev.vi.expected_refresh_rate = 60;
   init_audio_libretro(2048);
   set_audio_format_via_libretro(&g_dev.ai, 22050, 16);   /* the last session's */
   init_ai(&g_dev.ai, NULL, set_audio_format_via_libretro, push_audio_samples_via_libretro,
         &g_dev.r4300, &g_dev.ri, &g_dev.vi, 0);
   poweron_ai(&g_dev.ai);
   ai_hand_over_played(&g_dev.ai);   /* the clock is known from here */

   idle_second(44100);
   for (i = 0; i < sizeof(dacrates) / sizeof(dacrates[0]); i++)
   {
      write_ai_regs(&g_dev.ai, AI_DACRATE_REG * 4, dacrates[i], ~0u);
      idle_second(48681812 / (dacrates[i] + 1));
   }
   deinit_audio_libretro();
   return 0;
}

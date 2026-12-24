/* A damaged savestate may ruin the game, but the frontend must get control
 * back: a load whose event queue or VI raster never ends a frame left
 * retro_run running for ever. Each case spoils the machine, saves that, loads
 * it and wants three more frames. */
#include <stdio.h>

#include "support/cpu_harness.h"
#include "main/device.h"
#include "main/main.h"
#include "main/savestates.h"
#include "main/scheduler.h"
#include "r4300/interrupt.h"
#include "r4300/r4300_core.h"

#define CODE 0x00001000u
#define COUNT_WRITTEN 0x20000000u   /* the wrap marker is not serviced here */
#define STATE_MAX (24u << 20)

static unsigned char state[STATE_MAX];
static int frames, spoil, loaded, device_time;

static void no_vi_event(void) { remove_event(VI_INT); }
static void late_vi_event(void) { remove_event(VI_INT); schedule_event(VI_INT, SCHEDULE_DELAY_MAX); }
static void late_check(void) { *r4300_next_interrupt() += 0x40000000u; }
static void misplaced_marker(void)
{
   remove_event(SPECIAL_INT);
   add_interrupt_event_count(SPECIAL_INT, cpu_harness_cp0(9) + 64);
}
static void raster_long_ago(void) { g_dev.vi.raster.line_start = g_dev.vi.next_event = -(INT64_C(1) << 61); }
static void raster_far_ahead(void) { g_dev.vi.raster.line_start = g_dev.vi.next_event = INT64_C(1) << 61; }

static const struct { const char *name; void (*spoil)(void); } cases[] = {
   { "undamaged", NULL },
   { "no VI event", no_vi_event },
   { "VI event 23 s away", late_vi_event },
   { "next check 23 s away", late_check },
   { "wrap marker away from Count 0", misplaced_marker },
   { "raster long ago", raster_long_ago },
   { "raster far ahead", raster_far_ahead },
};

static void frame_end(void)
{
   if (++frames == 2)
   {
      if (cases[spoil].spoil)
         cases[spoil].spoil();
      loaded = savestates_get_m64p_size() <= STATE_MAX && savestates_save_m64p(state, STATE_MAX)
         && savestates_load_m64p(state, savestates_get_m64p_size());
   }
   if (frames == 5)
      cpu_harness_stop();
}

static void prepare(void)
{
   if (device_time)
   {
      g_dev.vi.device_time = 1;
      remove_event(VI_INT);
      vi_restart(&g_dev.vi);
   }
}

int main(void)
{
   enum cpu_engine e;
   int failures = 0;
   setvbuf(stdout, NULL, _IONBF, 0);
   cpu_harness_set_frame_hook(frame_end);
   cpu_harness_set_prepare_hook(prepare);
   cpu_harness_set_fault_recovery(1);
   for (device_time = 0; device_time < 2; ++device_time)
      for (e = ENGINE_PURE; e <= ENGINE_CACHED; ++e)
         for (spoil = 0; spoil < (int)(sizeof(cases) / sizeof(cases[0])); ++spoil)
         {
            struct mips_program p = {0};
            uint32_t ticks;
            int ok;
            emit_li(&p, T0, COUNT_WRITTEN);
            emit(&p, mips_mtc0(T0, 9));
            emit(&p, mips_addiu(T1, T1, 1));
            emit(&p, mips_beq(R0, R0, -2));
            emit(&p, mips_nop());
            frames = loaded = 0;
            cpu_harness_run(e, p.words, p.count, CODE);
            ticks = cpu_harness_cp0(9) - COUNT_WRITTEN;
            /* Five fields take under 8,000,000 ticks. */
            ok = loaded && frames == 5 && ticks < 8000000u;
            printf("%s %s, %s, %s: %d frames, %u ticks\n", ok ? "ok  " : "FAIL", cpu_engine_names[e],
                  device_time ? "device time" : "per-game timing", cases[spoil].name, frames, ticks);
            failures += !ok;
         }
   return failures != 0;
}

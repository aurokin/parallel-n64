/* How content load resolves the accurate-timing core option together with the
 * machine-time development switches (main/device_time.h).
 *
 * Off, the option must leave today's behaviour untouched: for every spelling
 * of the three variables the result equals device_time_switches(). On, it
 * must set exactly the documented switches, PI, SI, RDP and VI device time with the RSP
 * time slice and stall timing, and leave the other members to the variables:
 * the same result as naming "pi", "si", "dp" and "vi" in PARALLEL_N64_DEVICE_TIME. On
 * also asks for the CPU cost model, which those variables never do. */
#include "main/device_time.h"
#undef NDEBUG
#include <assert.h>
#include <stdio.h>

#define COUNT(a) (sizeof(a) / sizeof((a)[0]))

/* Spellings the variables can have, NULL for unset; malformed ones included. */
static const char *const device_times[] = {
   NULL, "", "0", "1", "all", "pi", "si", "ai", "vi", "si,pi", "vi,ai", "si,ai,vi",
   "pi,", ",vi", "PI", "pi vi", "bogus"
};
static const char *const slices[]  = { NULL, "", "0", "1", "2", "yes" };
static const char *const stalls[]  = { NULL, "", "0", "1" };

static int same(struct device_time_switches a, struct device_time_switches b)
{
   return a.members == b.members && a.timeslice == b.timeslice && a.stalls == b.stalls &&
      a.pi_implied == b.pi_implied && a.pi_refused == b.pi_refused && a.accurate == b.accurate &&
      a.cpu_time == b.cpu_time;
}

/* PARALLEL_N64_DEVICE_TIME with "pi", "si", "dp" and "vi" added, as a user of the variable
 * would write it: unchanged when it already names them ("1" and "all" are
 * whole values and cannot take a list). */
static const char *with_option_members(const char *device_time, char *buffer, size_t size)
{
   if ((device_time_members(device_time) & ACCURATE_TIMING_MEMBERS) == ACCURATE_TIMING_MEMBERS)
      return device_time;
   if (!device_time || !*device_time)
      return "pi,si,dp,vi";
   snprintf(buffer, size, "%s,pi,si,dp,vi", device_time);
   return buffer;
}

int main(void)
{
   size_t d, s, t;
   struct device_time_switches on;

   /* The option's value: only "enabled" turns it on. */
   assert(!accurate_timing_enabled(NULL));
   assert(!accurate_timing_enabled(""));
   assert(!accurate_timing_enabled("disabled"));
   assert(!accurate_timing_enabled("Enabled"));
   assert(!accurate_timing_enabled("enabled "));
   assert(accurate_timing_enabled("enabled"));

   /* The documented set: PI, SI, RDP and VI device time, the slice and stalls, nothing else. */
   assert(ACCURATE_TIMING_MEMBERS == (DEVICE_TIME_PI | DEVICE_TIME_SI | DEVICE_TIME_DP | DEVICE_TIME_VI));
   on = accurate_timing_switches(1, NULL, NULL, NULL);
   assert(on.members == ACCURATE_TIMING_MEMBERS && on.timeslice == 1 && on.stalls == 1);
   assert(on.accurate == 1 && on.pi_implied == 1 && on.pi_refused == 0 && on.cpu_time == 1);

   for (d = 0; d < COUNT(device_times); d++)
      for (s = 0; s < COUNT(slices); s++)
         for (t = 0; t < COUNT(stalls); t++)
         {
            const char *dt = device_times[d], *sl = slices[s], *st = stalls[t];
            const struct device_time_switches env = device_time_switches(dt, sl, st);
            const struct device_time_switches off = accurate_timing_switches(0, dt, sl, st);
            struct device_time_switches as_pi;
            char buffer[32];

            /* Off: exactly the development switches, and never "accurate". */
            assert(same(off, env));
            assert(off.accurate == 0 && off.cpu_time == 0);

            /* On: the variables' members plus the option's, the slice and stalls
             * always on, and an explicit RSP off refused as beside "pi". */
            on = accurate_timing_switches(1, dt, sl, st);
            assert(on.accurate == 1);
            assert(on.members == (env.members | ACCURATE_TIMING_MEMBERS));
            assert(on.timeslice == 1 && on.stalls == 1);
            as_pi = device_time_switches(with_option_members(dt, buffer, sizeof(buffer)), sl, st);
            as_pi.accurate = as_pi.cpu_time = 1;
            assert(same(on, as_pi));
         }

   /* The variables still add a member the option does not carry. */
   on = accurate_timing_switches(1, "ai", NULL, NULL);
   assert(on.members == (ACCURATE_TIMING_MEMBERS | DEVICE_TIME_AI));
   /* ... and cannot take the RSP timing away. */
   on = accurate_timing_switches(1, NULL, "0", "0");
   assert(on.timeslice == 1 && on.stalls == 1 && on.pi_refused == 1);
   return 0;
}

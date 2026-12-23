/* How content load resolves the machine-time development switches:
 * PARALLEL_N64_DEVICE_TIME, PARALLEL_N64_RSP_TIMESLICE and
 * PARALLEL_N64_RSP_STALLS (main/device_time.h).
 *
 * PI device time never runs without the RSP time slice and its pipeline
 * stalls. With PI bus time and a flat RSP, IPL3's boot load outlasts the RSP's
 * patience: Donkey Kong 64 booted to a blank screen and Banjo-Tooie froze.
 * Every other combination keeps the meaning it had before that rule. */
#include "main/device_time.h"
#undef NDEBUG
#include <assert.h>

static void expect(const char *device_time, const char *slice, const char *stalls,
      unsigned int members, int timeslice, int stall_timing, int implied, int refused)
{
   const struct device_time_switches sw = device_time_switches(device_time, slice, stalls);
   assert(sw.members == members);
   assert(sw.timeslice == timeslice);
   assert(sw.stalls == stall_timing);
   assert(sw.pi_implied == implied);
   assert(sw.pi_refused == refused);
}

int main(void)
{
   /* Nothing set: every device and the RSP keep the main line's timing. */
   expect(NULL, NULL, NULL, 0, 0, 0, 0, 0);
   expect("0", NULL, NULL, 0, 0, 0, 0, 0);

   /* The PI alone, or in any list, brings the slice and stalls. */
   expect("pi", NULL, NULL, DEVICE_TIME_PI, 1, 1, 1, 0);
   expect("si,pi", NULL, NULL, DEVICE_TIME_PI | DEVICE_TIME_SI, 1, 1, 1, 0);
   expect("all", NULL, NULL, DEVICE_TIME_ALL, 1, 1, 1, 0);
   expect("1", NULL, NULL, DEVICE_TIME_ALL, 1, 1, 1, 0);
   /* Asking for them as well is not an implication. */
   expect("pi", "1", NULL, DEVICE_TIME_PI, 1, 1, 0, 0);

   /* An explicit off beside the PI is refused, never PI time alone. */
   expect("pi", "0", NULL, DEVICE_TIME_PI, 1, 1, 1, 1);
   expect("pi", "1", "0", DEVICE_TIME_PI, 1, 1, 1, 1);
   expect("pi", NULL, "0", DEVICE_TIME_PI, 1, 1, 1, 1);
   expect("pi", "0", "0", DEVICE_TIME_PI, 1, 1, 1, 1);
   expect("all", "0", NULL, DEVICE_TIME_ALL, 1, 1, 1, 1);

   /* The SI and AI alone leave the RSP switches as they are. */
   expect("si", NULL, NULL, DEVICE_TIME_SI, 0, 0, 0, 0);
   expect("ai", NULL, NULL, DEVICE_TIME_AI, 0, 0, 0, 0);
   expect("si,ai", NULL, NULL, DEVICE_TIME_SI | DEVICE_TIME_AI, 0, 0, 0, 0);
   expect("ai", "1", "0", DEVICE_TIME_AI, 1, 0, 0, 0);

   /* The VI is never timed without the PI, the RSP and the RDP: alone it froze
    * Cruis'n Exotica and left Indiana Jones blank. */
   expect("vi", NULL, NULL, DEVICE_TIME_VI | DEVICE_TIME_PI | DEVICE_TIME_DP, 1, 1, 1, 0);
   expect("pi,vi", NULL, NULL, DEVICE_TIME_VI | DEVICE_TIME_PI | DEVICE_TIME_DP, 1, 1, 1, 0);
   expect("si,ai,vi", NULL, NULL, DEVICE_TIME_ALL, 1, 1, 1, 0);
   expect("vi", "1", "0", DEVICE_TIME_VI | DEVICE_TIME_PI | DEVICE_TIME_DP, 1, 1, 1, 1);

   /* Without the PI the RSP switches mean what they did: the slice for "1",
    * stalls with it unless "0", and no stalls without the slice. */
   expect(NULL, "1", NULL, 0, 1, 1, 0, 0);
   expect(NULL, "1", "0", 0, 1, 0, 0, 0);
   expect(NULL, "1", "1", 0, 1, 1, 0, 0);
   expect(NULL, "0", NULL, 0, 0, 0, 0, 0);
   expect(NULL, NULL, "1", 0, 0, 0, 0, 0);
   expect(NULL, NULL, "0", 0, 0, 0, 0, 0);
   return 0;
}

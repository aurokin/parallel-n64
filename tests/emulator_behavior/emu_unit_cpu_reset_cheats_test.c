/* Every power-on starts the cheat codes anew: boot codes (F0, F1) are written
 * once, in the first field, and the others from the 61st field on. RDRAM is
 * cleared, so a boot code that is not written again is lost. The first run
 * begins where the game before it stopped, with the count of fields it left (a
 * second game in the same process); the second follows a hard reset
 * (retro_reset). */
#include <stdio.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#include "support/cpu_harness.h"
#include "main/cheat.h"
#include "main/device.h"
#include "main/main.h"
#include "r4300/r4300_core.h"
#include "r4300/reset.h"

#define FIELDS 64
#define BOOT_WORD 0x200u
#define FIELD_WORD 0x300u

/* The field, counted from 1, that first wrote each code's word; 0: never. */
struct start { unsigned boot, field; };

static struct { struct start first, after_reset; unsigned powerons; } seen;
static unsigned fields;

static void poweron_seen(void)
{
   ++seen.powerons;
   fields = 0;
}

/* Runs at the end of each field, after the field's codes are written. */
static void frame_end(void)
{
   struct start *s = seen.powerons >= 2 ? &seen.after_reset : &seen.first;

   ++fields;
   cpu_harness_install_handlers();   /* a reset rebuilt the memory map */
   if (!s->boot && cpu_harness_read_word(BOOT_WORD) >> 16 == 0x1234)
      s->boot = fields;
   if (!s->field && cpu_harness_read_word(FIELD_WORD) >> 16 == 0x5678)
      s->field = fields;
   if (fields < FIELDS)
      return;
   if (seen.powerons >= 2)
      cpu_harness_stop();
   else
      reset_hard_job = 1;
}

int main(void)
{
   enum cpu_engine e;
   int failures = 0;

   setvbuf(stdout, NULL, _IONBF, 0);
   poweron_renderer = poweron_seen;
   for (e = ENGINE_PURE; e <= ENGINE_CACHED; ++e)
   {
      int fds[2], status = -1, ok;
      pid_t child;

      if (pipe(fds) != 0)
         return 2;
      child = fork();
      if (child == 0)
      {
         struct mips_program p;
         p.count = 0;
         emit(&p, mips_beq(R0, R0, -1));
         emit(&p, mips_nop());
         cheat_add_text("test", "F1000200 1234 81000300 5678");
         cpu_harness_set_frame_hook(frame_end);
         g_dev.vi.present_at_field_end = 1;   /* a frame, so frame_end(), at each field's end */
         g_gs_vi_counter = 60;
         if (!cpu_harness_run_boot_pif(e, p.words, p.count))
            _exit(3);
         _exit(write(fds[1], &seen, sizeof(seen)) == (ssize_t)sizeof(seen) ? 0 : 2);
      }
      close(fds[1]);
      ok = child > 0 && read(fds[0], &seen, sizeof(seen)) == (ssize_t)sizeof(seen);
      close(fds[0]);
      waitpid(child, &status, 0);
      ok = ok && status == 0 && seen.powerons == 2
         && seen.first.boot == 1 && seen.first.field == 61
         && seen.after_reset.boot == 1 && seen.after_reset.field == 61;
      printf("%s %-18s boot code in field %u, others from %u; after the reset %u and %u (status %d, %u power-ons)\n",
             ok ? "ok  " : "FAIL", cpu_engine_names[e], seen.first.boot, seen.first.field,
             seen.after_reset.boot, seen.after_reset.field, status, seen.powerons);
      failures += !ok;
      memset(&seen, 0, sizeof(seen));
   }
   return failures != 0;
}

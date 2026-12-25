/* The core logs without asking whether it can (mupen64plus-video-paraLLEl/
 * rdp.cpp), so a frontend without a log interface must not leave it without a
 * logger (libretro/frontend_log.h). */
#include "frontend_log.h"
#undef NDEBUG
#include <assert.h>
#include <stdbool.h>

static bool offered;
static retro_log_printf_t logger;
static unsigned calls;

static void RETRO_CALLCONV count(enum retro_log_level level, const char *format, ...)
{
   (void)level;
   (void)format;
   calls++;
}

static bool RETRO_CALLCONV environment(unsigned command, void *data)
{
   assert(command == RETRO_ENVIRONMENT_GET_LOG_INTERFACE);
   if (offered)
      ((struct retro_log_callback*)data)->log = logger;
   return offered;
}

static void log_a_line(void)
{
   retro_log_printf_t log_cb = frontend_log(environment);
   assert(log_cb);
   log_cb(RETRO_LOG_INFO, "%s %u\n", "information", 1u);
   log_cb(RETRO_LOG_WARN, "%s %u\n", "warning", 2u);
}

int main(void)
{
   /* No log interface, and one without a function. */
   log_a_line();
   offered = true;
   log_a_line();
   assert(calls == 0);

   logger = count;
   log_a_line();
   assert(calls == 2);
   return 0;
}

/* Where the core's log goes. A frontend may have no log interface; the core
 * calls the logger without asking, so there is always one. */
#ifndef PARALLEL_N64_FRONTEND_LOG_H
#define PARALLEL_N64_FRONTEND_LOG_H

#include <stdarg.h>
#include <stdio.h>

#include <libretro.h>

static void RETRO_CALLCONV log_to_stderr(enum retro_log_level level, const char *format, ...)
{
   va_list arguments;
   if (level < RETRO_LOG_WARN)
      return;
   va_start(arguments, format);
   vfprintf(stderr, format, arguments);
   va_end(arguments);
}

/* The frontend's logger, or standard error for warnings and errors. */
static retro_log_printf_t frontend_log(retro_environment_t environ_cb)
{
   struct retro_log_callback log = { NULL };
   if (environ_cb(RETRO_ENVIRONMENT_GET_LOG_INTERFACE, &log) && log.log)
      return log.log;
   return log_to_stderr;
}

#endif

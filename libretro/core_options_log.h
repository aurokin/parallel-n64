/* Core option report: what the core actually runs with.
 *
 * At content load, and whenever the option set changes afterwards, the core
 * logs every option it defines as key=value(source), where source is
 * "frontend" when the frontend supplied the value and "fallback" when it
 * supplied none (the core then uses its own built-in fallback, which for a few
 * options differs from the default; the value is logged as "-").
 * Spaces and '%' in values are percent-encoded so entries stay
 * space-separated.
 *
 * One set is split over numbered lines of at most CORE_OPTIONS_LOG_LINE_MAX
 * bytes, because some RetroArch builds format log lines into a fixed buffer:
 *   Core options [load 1/3]: parallel-n64-cpucore=dynamic_recompiler(frontend) ...
 * tools/regression/option_profiles.py parses these lines for the runners'
 * `options` gate. */
#ifndef PARALLEL_N64_CORE_OPTIONS_LOG_H
#define PARALLEL_N64_CORE_OPTIONS_LOG_H

#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>

#include <libretro.h>

#define CORE_OPTIONS_LOG_LINE_MAX 700

typedef void (*core_options_line_cb)(void *ctx, const char *line);

static inline bool core_options_append(char *out, size_t size, size_t *len, const char *text)
{
   size_t n = strlen(text);
   if (*len + n + 1 > size)
      return false;
   memcpy(out + *len, text, n + 1);
   *len += n;
   return true;
}

/* Writes the space-separated entries of every option in definitions (a core
 * options v2 table ending in a NULL key) into out. Returns false when out
 * is too small; out then holds a truncated, still terminated string. */
static inline bool core_options_snapshot(const struct retro_core_option_v2_definition *definitions,
      retro_environment_t env, char *out, size_t size)
{
   size_t len = 0;
   const struct retro_core_option_v2_definition *def;
   if (!size)
      return false;
   out[0] = '\0';
   for (def = definitions; def->key; def++)
   {
      struct retro_variable var;
      char value[128];
      size_t v = 0;
      const char *source = "frontend";
      const char *p;
      var.key = def->key;
      var.value = NULL;
      if (!env(RETRO_ENVIRONMENT_GET_VARIABLE, &var) || !var.value)
      {
         var.value = "-";
         source = "fallback";
      }
      for (p = var.value; *p && v + 4 < sizeof(value); p++)
      {
         if (*p == ' ' || *p == '%')
         {
            snprintf(value + v, sizeof(value) - v, "%%%02X", (unsigned char)*p);
            v += 3;
         }
         else
            value[v++] = *p;
      }
      value[v] = '\0';
      if ((len && !core_options_append(out, size, &len, " "))
            || !core_options_append(out, size, &len, def->key)
            || !core_options_append(out, size, &len, "=")
            || !core_options_append(out, size, &len, value)
            || !core_options_append(out, size, &len, "(")
            || !core_options_append(out, size, &len, source)
            || !core_options_append(out, size, &len, ")"))
         return false;
   }
   return true;
}

/* Length of the next line's body starting at entries: whole entries only,
 * at most max bytes unless a single entry is longer. */
static inline size_t core_options_next_line(const char *entries, size_t max)
{
   size_t taken = 0;
   while (entries[taken])
   {
      const char *end = strchr(entries + taken + (taken ? 1 : 0), ' ');
      size_t next = end ? (size_t)(end - entries) : strlen(entries);
      if (taken && next > max)
         break;
      taken = next;
   }
   return taken;
}

/* Calls cb once per line of snapshot, labelled with event ("load" or
 * "change"). Returns the number of lines. */
static inline unsigned core_options_emit(const char *snapshot, const char *event,
      core_options_line_cb cb, void *ctx)
{
   char line[CORE_OPTIONS_LOG_LINE_MAX + 64];
   unsigned total = 0, part = 0;
   const char *at = snapshot;
   while (*at)
   {
      size_t n = core_options_next_line(at, CORE_OPTIONS_LOG_LINE_MAX);
      total++;
      at += n;
      while (*at == ' ')
         at++;
   }
   if (!total)
      total = 1;
   at = snapshot;
   do
   {
      size_t n = core_options_next_line(at, CORE_OPTIONS_LOG_LINE_MAX);
      int head = snprintf(line, sizeof(line), "Core options [%s %u/%u]: ", event, ++part, total);
      if (head < 0)
         return part - 1;
      if (n > sizeof(line) - (size_t)head - 1)
         n = sizeof(line) - (size_t)head - 1;
      memcpy(line + head, at, n);
      line[head + n] = '\0';
      cb(ctx, line);
      at += n;
      while (*at == ' ')
         at++;
   } while (*at);
   return part;
}

#endif

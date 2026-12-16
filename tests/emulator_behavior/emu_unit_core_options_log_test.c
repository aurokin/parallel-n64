/* The core's option report (libretro/core_options_log.h): every defined
 * option with the value and source the frontend gave, split into numbered
 * lines that tools/regression/option_profiles.py parses. */
#include "core_options_log.h"
#undef NDEBUG
#include <assert.h>
#include <stdio.h>
#include <string.h>

static const struct retro_variable definitions[] = {
   { "parallel-n64-cpucore", "CPU Core; dynamic_recompiler|cached_interpreter" },
   { "parallel-n64-parallel-rdp-upscaling", "Upscaling; 1x|2x|4x|8x" },
   { "parallel-n64-parallel-rdp-hirestex-memory", "Memory; auto|512 MB|1 GB" },
   { "parallel-n64-pak1", "Player 1 Pak; none|memory|rumble" },
   { NULL, NULL },
};

/* The frontend supplies these; any other key gets no value. */
static const char *supplied[][2] = {
   { "parallel-n64-cpucore", "block_jit" },
   { "parallel-n64-parallel-rdp-upscaling", "4x" },
   { "parallel-n64-parallel-rdp-hirestex-memory", "512 MB" },
};
static bool refuse_all;

static bool environment(unsigned command, void *data)
{
   struct retro_variable *var = data;
   size_t i;
   assert(command == RETRO_ENVIRONMENT_GET_VARIABLE);
   if (refuse_all)
      return false;
   for (i = 0; i < sizeof(supplied) / sizeof(supplied[0]); i++)
      if (!strcmp(var->key, supplied[i][0]))
      {
         var->value = supplied[i][1];
         return true;
      }
   var->value = NULL;
   return true;
}

static char lines[16][CORE_OPTIONS_LOG_LINE_MAX + 64];
static unsigned count;

static void collect(void *ctx, const char *line)
{
   assert(ctx == lines);
   assert(count < 16);
   assert(strlen(line) < sizeof(lines[0]));
   strcpy(lines[count++], line);
}

int main(void)
{
   char snapshot[4096];
   static struct retro_variable many[64];
   static char keys[64][48];
   char big[8192];
   unsigned i, n;

   /* Values and sources, percent-encoded spaces, a key without a value. */
   assert(core_options_snapshot(definitions, environment, snapshot, sizeof(snapshot)));
   assert(!strcmp(snapshot,
         "parallel-n64-cpucore=block_jit(frontend) "
         "parallel-n64-parallel-rdp-upscaling=4x(frontend) "
         "parallel-n64-parallel-rdp-hirestex-memory=512%20MB(frontend) "
         "parallel-n64-pak1=-(fallback)"));

   /* A frontend that refuses GET_VARIABLE leaves every key on its fallback. */
   refuse_all = true;
   assert(core_options_snapshot(definitions, environment, snapshot, sizeof(snapshot)));
   assert(strstr(snapshot, "parallel-n64-cpucore=-(fallback)") == snapshot);
   refuse_all = false;

   /* Too small a buffer is reported, and the string stays terminated. */
   assert(!core_options_snapshot(definitions, environment, snapshot, 20));
   assert(strlen(snapshot) < 20);

   /* A short set is one line. */
   assert(core_options_snapshot(definitions, environment, snapshot, sizeof(snapshot)));
   count = 0;
   n = core_options_emit(snapshot, "load", collect, lines);
   assert(n == 1 && count == 1);
   {
      const char *head = "Core options [load 1/1]: ";
      assert(!strncmp(lines[0], head, strlen(head)));
      assert(!strcmp(lines[0] + strlen(head), snapshot));
   }

   /* A long set splits on entry boundaries; every line is numbered with the
    * total, stays under the limit, and the parts rejoin to the set. */
   for (i = 0; i < 63; i++)
   {
      snprintf(keys[i], sizeof(keys[i]), "parallel-n64-option-number-%02u", i);
      many[i].key = keys[i];
      many[i].value = "Label; a|b";
   }
   many[63].key = NULL;
   assert(core_options_snapshot(many, environment, big, sizeof(big)));
   count = 0;
   n = core_options_emit(big, "change", collect, lines);
   assert(n == count && n > 1);
   {
      char joined[8192] = "";
      for (i = 0; i < n; i++)
      {
         char head[64];
         const char *body;
         snprintf(head, sizeof(head), "Core options [change %u/%u]: ", i + 1, n);
         assert(!strncmp(lines[i], head, strlen(head)));
         body = lines[i] + strlen(head);
         assert(strlen(body) <= CORE_OPTIONS_LOG_LINE_MAX);
         assert(body[0] != ' ' && body[strlen(body) - 1] == ')');
         if (i)
            strcat(joined, " ");
         strcat(joined, body);
      }
      assert(!strcmp(joined, big));
   }

   /* An empty table still reports one (empty) line. */
   {
      static const struct retro_variable none[] = { { NULL, NULL } };
      assert(core_options_snapshot(none, environment, snapshot, sizeof(snapshot)));
      count = 0;
      assert(core_options_emit(snapshot, "load", collect, lines) == 1);
      assert(!strcmp(lines[0], "Core options [load 1/1]: "));
   }
   return 0;
}

/* The core option table (libretro/core_options.h) and its two forms: what a
 * v2 frontend is given, and the SET_VARIABLES strings an older one gets.
 * Built twice, with every feature define and with none. */
#include "core_options.h"
#undef NDEBUG
#include <assert.h>
#include <stdio.h>
#include <string.h>

static unsigned frontend_version;
static bool frontend_answers_version;
static const struct retro_variable *got_v0;
static const struct retro_core_options_v2 *got_v2;
static struct retro_core_options_v2 got_v2_copy;

static bool environment(unsigned command, void *data)
{
   switch (command)
   {
      case RETRO_ENVIRONMENT_GET_CORE_OPTIONS_VERSION:
         if (!frontend_answers_version)
            return false;
         *(unsigned *)data = frontend_version;
         return true;
      case RETRO_ENVIRONMENT_SET_VARIABLES:
         got_v0 = data;
         return true;
      case RETRO_ENVIRONMENT_SET_CORE_OPTIONS_V2:
         got_v2_copy = *(const struct retro_core_options_v2 *)data;
         got_v2 = &got_v2_copy;
         return false; /* a v2 frontend with categories switched off */
      default:
         assert(!"unexpected environment call");
         return false;
   }
}

static bool category_exists(const char *key)
{
   const struct retro_core_option_v2_category *c;
   for (c = core_option_categories; c->key; c++)
      if (!strcmp(c->key, key))
         return true;
   return false;
}

static void check_table(void)
{
   const struct retro_core_option_v2_definition *a, *b;
   for (a = core_option_definitions; a->key; a++)
   {
      size_t i, defaults = 0;
      assert(!strncmp(a->key, "parallel-n64-", 13));
      assert(a->desc && *a->desc && a->info && *a->info);
      assert(!a->category_key || category_exists(a->category_key));
      for (i = 0; a->values[i].value; i++)
      {
         assert(!strchr(a->values[i].value, '|'));
         defaults += !strcmp(a->values[i].value, a->default_value);
      }
      assert(i >= 2 && defaults == 1);
      /* 0.4.0 stored "none" as its default for every pak: it must not match. */
      if (!strncmp(a->key, "parallel-n64-pak", 16))
         for (i = 0; a->values[i].value; i++)
            assert(strcmp(a->values[i].value, "none"));
      for (b = a + 1; b->key; b++)
         assert(strcmp(a->key, b->key));
   }
}

/* Each v0 string is "Label; default|other...", with the same value set. */
static void check_v0(const struct retro_variable *vars)
{
   const struct retro_core_option_v2_definition *def;
   for (def = core_option_definitions; def->key; def++, vars++)
   {
      char expected[1024];
      const char *values = strstr(vars->value, "; ");
      size_t i, listed = 1;
      const char *p;
      assert(!strcmp(vars->key, def->key));
      assert(values && !memchr(vars->value, ';', (size_t)(values - vars->value)));
      values += 2;
      snprintf(expected, sizeof(expected), "%s|", def->default_value);
      assert(!strncmp(values, expected, strlen(expected)));
      for (p = values; *p; p++)
         listed += *p == '|';
      for (i = 0; def->values[i].value; i++)
      {
         char bounded[1024], item[128];
         snprintf(bounded, sizeof(bounded), "|%s|", values);
         snprintf(item, sizeof(item), "|%s|", def->values[i].value);
         assert(strstr(bounded, item));
      }
      assert(listed == i);
   }
   assert(!vars->key && !vars->value);
}

int main(void)
{
   struct retro_variable few[4];
   static struct retro_variable vars[CORE_OPTIONS_MAX];
   char text[256];

   check_table();

   /* v2 frontends get the table itself. */
   frontend_answers_version = true;
   frontend_version = 2;
   core_options_set(environment);
   assert(got_v2 && !got_v0);
   assert(got_v2->definitions == core_option_definitions && got_v2->categories == core_option_categories);

   /* v1 and older frontends, and those that do not answer, get v0. */
   got_v2 = NULL;
   frontend_version = 1;
   core_options_set(environment);
   assert(got_v0 && !got_v2);
   check_v0(got_v0);
   got_v0 = NULL;
   frontend_answers_version = false;
   core_options_set(environment);
   assert(got_v0 && !got_v2);
   check_v0(got_v0);

   /* Too little room is refused, never truncated. */
   assert(!core_options_to_v0(core_option_definitions, few, 4, text, sizeof(text)));
   assert(!core_options_to_v0(core_option_definitions, vars, CORE_OPTIONS_MAX, text, sizeof(text)));
   return 0;
}

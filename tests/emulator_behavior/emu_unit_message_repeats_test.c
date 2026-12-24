/* SPDX-License-Identifier: MIT
 *
 * A crashed game raises the same warning millions of times. Only the first
 * ones may reach the frontend's log; other messages, status output and the
 * next started core are not affected. */
#include <stdio.h>
#include <string.h>

#include "api/m64p_types.h"
#include "api/callbacks.h"

static unsigned int shown;
static char last[256];
static int failures;

static void on_message(void *context, int level, const char *message)
{
   (void)context; (void)level;
   shown++;
   snprintf(last, sizeof(last), "%s", message);
}

static void check(int ok, const char *what)
{
   if (ok) return;
   printf("FAIL: %s (%u shown, last \"%s\")\n", what, shown, last);
   failures++;
}

static void repeat(int level, unsigned int times)
{
   unsigned int i;
   shown = 0;
   for (i = 0; i < times; i++)
      DebugMessage(level, "reserved opcode: %x", i);
}

int main(void)
{
   SetDebugCallback(on_message, NULL);

   repeat(M64MSG_WARNING, 3);
   check(shown == 3 && !strcmp(last, "reserved opcode: 2"), "a few warnings are not all shown");
   repeat(M64MSG_WARNING, 1000000);
   check(shown > 10 && shown < 200, "a flood of one warning is not cut");
   check(strstr(last, "not shown again") != NULL, "the cut is not mentioned");

   shown = 0;
   DebugMessage(M64MSG_ERROR, "another error");
   check(shown == 1 && !strcmp(last, "another error"), "another message is lost after a flood");
   repeat(M64MSG_INFO, 1000);
   check(shown == 1000, "information is cut");

   SetDebugCallback(on_message, NULL);
   repeat(M64MSG_WARNING, 1);
   check(shown == 1, "a warning is lost in the next started core");

   printf("message repeats: %d failures\n", failures);
   return failures != 0;
}

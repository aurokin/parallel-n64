/* What a condition (D0-D3, and D8-DB with the GameShark button) in a cheat
 * decides about: the next code, and that one's code too when it is another
 * condition. The second of two conditions used to be skipped or ignored, so
 * the code behind them was always applied: Duke Nukem 64's rapid fire wrote
 * without its button. A repeat (50) is one code, however many it stands for. */
#undef NDEBUG
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "main/cheat.h"
#include "main/device.h"
#include "main/eventloop.h"
#include "main/main.h"
#include "main/rom.h"

static uint32_t memory[0x800000 / 4];

/* A code that sets the byte at 0x200 + n, and one condition that holds, one
 * that does not (memory is clear at 0x100). */
#define SET(n) "8000020" #n " 0001 "
#define TRUE_IF "D0000100 0000 "
#define FALSE_IF "D0000100 0001 "

/* Bit n: the byte at 0x200 + n was set. */
static unsigned apply(const char *codes, int button)
{
   unsigned i, set = 0;

   memset(memory, 0, sizeof(memory));
   event_set_gameshark(button);
   cheat_add_text("test", codes);
   cheat_apply_cheats(ENTRY_VI);
   for (i = 0; i < 8; ++i)
      set |= ((memory[0x200 / 4 + i / 4] >> (24 - 8 * (i & 3))) & 1) << i;
   cheat_delete_all();
   return set;
}

int main(void)
{
   static const struct { const char *name, *codes; unsigned without_button, with_button; } cases[] = {
      { "true",                  TRUE_IF SET(0) SET(1), 3, 3 },
      { "false",                 FALSE_IF SET(0) SET(1), 2, 2 },
      { "true, true",            TRUE_IF TRUE_IF SET(0) SET(1), 3, 3 },
      { "true, false",           TRUE_IF FALSE_IF SET(0) SET(1), 2, 2 },
      { "false, true",           FALSE_IF TRUE_IF SET(0) SET(1), 2, 2 },
      { "false, false",          FALSE_IF FALSE_IF SET(0) SET(1), 2, 2 },
      { "three, the first false", FALSE_IF TRUE_IF TRUE_IF SET(0) SET(1), 2, 2 },
      { "three, the last false", TRUE_IF TRUE_IF FALSE_IF SET(0) SET(1), 2, 2 },
      { "false, then a repeat",  FALSE_IF "50000301 0000 " SET(0) SET(4), 16, 16 },
      { "true, then a repeat",   TRUE_IF "50000301 0000 " SET(0) SET(4), 23, 23 },
      { "one after another",     FALSE_IF SET(0) TRUE_IF SET(1), 2, 2 },
      { "button",                "D8000100 0000 " SET(0) SET(1), 2, 3 },
      { "button, true",          "D8000100 0000 " TRUE_IF SET(0) SET(1), 2, 3 },
      { "true, button code",     TRUE_IF "88000200 0001 " SET(1), 2, 3 },
   };
   unsigned i;
   int failures = 0;

   g_dev.ri.rdram.dram = memory;
   g_dev.ri.rdram.dram_size = sizeof(memory);
   for (i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i)
   {
      const unsigned without = apply(cases[i].codes, 0), with = apply(cases[i].codes, 1);
      const int ok = without == cases[i].without_button && with == cases[i].with_button;

      printf("%s %s: set %02x, with the button %02x\n", ok ? "ok  " : "FAIL", cases[i].name, without, with);
      failures += !ok;
   }
   return failures != 0;
}

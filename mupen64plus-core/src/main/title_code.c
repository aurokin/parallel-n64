#include "title_code.h"

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "api/callbacks.h"
#include "device.h"
#include "main.h"
#include "r4300/r4300_core.h"
#include "ri/rdram_guard.h"
#include "rom.h"
#include "savestates.h"

/* Mario Kart 64 moves a race on by a fixed number of steps for every picture:
 * as many as the fields a picture took on the console with that many players
 * on that course. Two is usual; four players get 3, D.K.'s Jungle Parkway 3
 * or 4, two more courses 3 with three players. At full speed nearly every
 * picture takes two fields, so there the game must always take two steps.
 * These are the five stores of a 3 or a 4 into the number of steps. The
 * change stores a register that holds 2 at that place, the one the branch
 * next to it stores. */
enum { WORDS = 5 };

struct title_code
{
   char id[5];
   unsigned char revision;
   uint16_t steps;         /* low half of the variable's address */
   uint32_t at[WORDS];     /* physical */
};

static const struct title_code titles[] = {
   { "NKTE", 0, 0x0114, { 0x17b8, 0x195c, 0x1b38, 0x1b6c, 0x1b80 } },
   { "NKTP", 0, 0x0254, { 0x1798, 0x193c, 0x1b18, 0x1b4c, 0x1b60 } },
   { "NKTP", 1, 0x0174, { 0x1798, 0x193c, 0x1b18, 0x1b4c, 0x1b60 } },
   { "NKTJ", 0, 0xdb04, { 0x1798, 0x193c, 0x1b18, 0x1b4c, 0x1b60 } },
   { "NKTJ", 1, 0xc8ec, { 0x1798, 0x193c, 0x1b18, 0x1b4c, 0x1b60 } },
};

static const uint32_t game[WORDS] = { /* sw rt, steps(at), rt = */
   0xac230000, 0xac230000, 0xac230000, 0xac230000, 0xac2d0000, /* v1 v1 v1 v1 t5 */
};
static const uint32_t two[WORDS] = {
   0xac240000, 0xac2c0000, 0xac240000, 0xac240000, 0xac240000, /* a0 t4 a0 a0 a0 */
};

static const struct title_code *title;
/* Our words have been in this run's program. Stays set when they are taken
 * out and when a state is loaded: a cheat code that was written over one of
 * them brings it back when it is switched off. */
static int made;

static uint32_t *word_at(unsigned i) { return &g_dev.ri.rdram.dram[title->at[i] / 4]; }

static int all_there(const uint32_t *words)
{
   unsigned i;
   for (i = 0; i < WORDS; ++i)
      if (*word_at(i) != (words[i] | title->steps))
         return 0;
   return 1;
}

/* Every word that is still `old` becomes `new_words`'. */
static void exchange(const uint32_t *old, const uint32_t *new_words)
{
   unsigned i;
   for (i = 0; i < WORDS; ++i)
   {
      if (*word_at(i) != (old[i] | title->steps))
         continue;
      rdram_guard_before_dma(title->at[i], 4);
      invalidate_r4300_physical_range(title->at[i], 4);
      *word_at(i) = new_words[i] | title->steps;
   }
}

/* A program that differs from the game's in one of the five words, by a cheat
 * code, an achievement tool or a ROM hack, is another program: it is left as
 * it is, and what was changed before goes back. */
void title_code_apply(void)
{
   if (!title || (made && all_there(two)))
      return;
   if (made)
      exchange(two, game);
   if (all_there(game))
   {
      made = 1;
      exchange(game, two);
   }
}

/* `rdram` is the copy of RDRAM in a savestate: puts the game's own
 * instructions back there. */
static void restore(unsigned char *rdram)
{
   unsigned i;
   for (i = 0; made && i < WORDS; ++i)
   {
      const uint32_t ours = two[i] | title->steps, own = game[i] | title->steps;
      if (!memcmp(rdram + title->at[i], &ours, 4))
         memcpy(rdram + title->at[i], &own, 4);
   }
}

void title_code_select(int full_speed)
{
   size_t i;
   title = NULL;
   made = 0;
   for (i = 0; full_speed && i < sizeof(titles) / sizeof(titles[0]); ++i)
      if (!strcmp(ROM_PARAMS.game_code, titles[i].id)
            && ROM_HEADER.mask_ROM_version == titles[i].revision)
      {
         title = &titles[i];
         DebugMessage(M64MSG_INFO, "Mario Kart 64: always two steps a picture at full speed.");
      }
   savestate_rdram_saved = title ? restore : NULL;
   savestate_rdram_loaded = title ? title_code_apply : NULL;
}

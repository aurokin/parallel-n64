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

/* One word of a program. A word that stays as it is (`game` and `ours` equal)
 * only has to be there: it makes sure the place is the one that was meant. */
struct change
{
   uint32_t at;            /* physical */
   uint32_t game, ours;
};

enum { WORDS = 16 };

struct title_code
{
   char id[5];
   unsigned char revision;
   const char *what;
   struct change words[WORDS];   /* up to the first `at` of 0 */
};

/* Mario Kart 64 moves a race on by a fixed number of steps for every picture:
 * as many as the fields a picture took on the console with that many players
 * on that course. Two is usual; four players get 3, D.K.'s Jungle Parkway 3
 * or 4, two more courses 3 with three players. At full speed nearly every
 * picture takes two fields, so there the game must always take two steps.
 * These are the five stores of a 3 or a 4 into the number of steps, whose
 * address ends in `v`. The change stores a register that holds 2 at that
 * place, the one the branch next to it stores. */
#define TWO_STEPS(v, a, b, c, d, e) "Mario Kart 64: always two steps a picture", { \
   { a, 0xac230000 | v, 0xac240000 | v }, /* sw v1 -> a0 */ \
   { b, 0xac230000 | v, 0xac2c0000 | v }, /* sw v1 -> t4 */ \
   { c, 0xac230000 | v, 0xac240000 | v }, \
   { d, 0xac230000 | v, 0xac240000 | v }, \
   { e, 0xac2d0000 | v, 0xac240000 | v } } /* sw t5 -> a0 */

/* A countered attack puts character 0 of Tom and Jerry in Fists of Furry at
 * a frame that two of its animations do not have. The sparkles of a long held
 * attack button then read pose 0, which is none, and a multiplication with a
 * denormal stops the thread. Here there are no sparkles without a pose, as the
 * function does without an animation. v0 is the pose; at `p` the game loads the
 * factor, which moves down by one word. */
#define NO_POSE(p) \
   { p + 0x00, 0x3c014040, 0x10400084 }, /* lui at -> beqz v0: the function's end */ \
   { p + 0x04, 0x44812000, 0x3c014040 }, /* mtc1 at,f4 -> lui at */ \
   { p + 0x08, 0x00000000, 0x44812000 }  /* nop -> mtc1 at,f4 */

/* Tom and Jerry in Fists of Furry keeps thrown objects and the pieces of broken
 * ones in 50 slots. When all are taken it gives an old one back and moves the
 * last into the gap. That goes wrong in two ways. While the game is paused the
 * function for it refuses, and the caller tries again for ever. And a thrown
 * object that hits something breaks into pieces while the game still works on
 * it: with full slots its own can be the one that is given back, or it is the
 * last and moves, and the game reads the model of what is there now, which for
 * a flat piece is a null pointer.
 * Here a new piece takes the place of an old one, so nothing moves, and never
 * that of the object the game works on. The loop over the objects notes its
 * address, s2, in a word of its stack frame that the game does not use; `spot` is
 * that word, always at one place because only the main loop calls it. The search
 * leaves this one out: when it gets there, it takes that slot as its end (a0), so it
 * goes on through all others and stops before it, also when no slot is marked as free
 * to go. The old piece is taken out of the list of `list`, as the function for giving
 * back does.
 * A savestate can be made anywhere in here and go on in the other program. So the
 * calls return to a place where both do the right thing. */
#define TAKE_THE_PLACE(pose, work, at, spot, next, give, list, remove, again, on) "Tom and Jerry: two freezes in fights", { \
   { work, 0x00000000, 0xafb202a8 },              /* nop -> sw s2,0x2a8(sp) */ \
   { at - 0x44, 0x00000000, 0x3c06800e },         /* nop -> lui a2 */ \
   { at - 0x3c, 0x24060001, 0x8cc60000 | spot },  /* li a2,1 -> lw a2,spot(a2) */ \
   { at + 0x00, 0x00021482, 0x52060004 },         /* srl v0,v0,18 -> beql s0,a2: next slot, and */ \
   { at + 0x04, 0x14460003, 0x02202021 },         /* bne v0,a2 -> move a0,s1: the new end */ \
   { at + 0x0c, 0x3c03800c, 0x54400001 },         /* lui v1 -> bnel v0,zero: this one, and */ \
   { at + 0x10, next, 0x00801821 },               /* lw v1 -> move v1,a0: end of the search */ \
   { at + 0x50, give, 0x10000003 },               /* jal -> b, over the return of that call */ \
   { at + 0x60, 0x26310001, 0x3c04800e },         /* addiu s1,s1,1 -> lui a0 */ \
   { at + 0x64, 0x2a220032, 0x24840000 | list },  /* slti v0,s1,50 -> addiu a0,a0,list */ \
   { at + 0x68, 0x5040fff6, remove },             /* beqzl v0 -> jal */ \
   { at + 0x6c, 0x24110002, 0x02002821 },         /* li s1,2 -> move a1,s0 */ \
   { at + 0x70, again, on },                      /* j */ \
   NO_POSE(pose) }

/* The credits of Ms. Pac-Man Maze Madness are a boat ride whose objects are
 * created per picture and removed by time. At full speed there are twice as
 * many pictures a second and so twice as many objects, more than the game has
 * drawing records and vertices for, and it reads through pointers that are
 * not there. The first four words halve how often the four places create one.
 * The other two bound the index into the picture's 1,024 vertices, whose
 * overrun destroys the pointer behind them: v1 held the same address half as
 * a1, so its instruction is free for that. */
#define HALF_AS_MANY "Ms. Pac-Man: half as many new objects a picture in the credits", { \
   { 0x852e0, 0x24040100, 0x24040200 }, /* one in 256 -> one in 512 */ \
   { 0x85728, 0x30420001, 0x30420003 }, /* every 2nd picture -> every 4th */ \
   { 0x85e2c, 0x30420003, 0x30420007 }, /* every 4th -> every 8th */ \
   { 0x85eec, 0x30420003, 0x30420007 }, \
   { 0x07f74, 0x3c03800d, 0x304203fc }, /* lui v1 -> andi v0,v0,0x3fc */ \
   { 0x07f80, 0x8c644790, 0x8ca44790 } } /* lw a0,(v1) -> lw a0,(a1) */

static const struct title_code titles[] = {
   { "NKTE", 0, TWO_STEPS(0x0114, 0x17b8, 0x195c, 0x1b38, 0x1b6c, 0x1b80) },
   { "NKTP", 0, TWO_STEPS(0x0254, 0x1798, 0x193c, 0x1b18, 0x1b4c, 0x1b60) },
   { "NKTP", 1, TWO_STEPS(0x0174, 0x1798, 0x193c, 0x1b18, 0x1b4c, 0x1b60) },
   { "NKTJ", 0, TWO_STEPS(0xdb04, 0x1798, 0x193c, 0x1b18, 0x1b4c, 0x1b60) },
   { "NKTJ", 1, TWO_STEPS(0xc8ec, 0x1798, 0x193c, 0x1b18, 0x1b4c, 0x1b60) },
   { "NTJE", 0, TAKE_THE_PLACE(0x3d770, 0x5de54, 0x5d6d8, 0xaef8, 0x8c6341b4, 0x0c0176d0, 0x3c78, 0x0c016935, 0x080175c7, 0x080175ea) },
   { "NTJP", 0, TAKE_THE_PLACE(0x3d700, 0x5de24, 0x5d6a8, 0xb338, 0x8c634224, 0x0c0176c4, 0x40b8, 0x0c016929, 0x080175bb, 0x080175de) },
   { "NP9E", 0, HALF_AS_MANY },
};

static const struct title_code *title;
/* Our words have been in this run's program. Stays set when they are taken
 * out and when a state is loaded: a cheat code that was written over one of
 * them brings it back when it is switched off. */
static int made;

static uint32_t *word_at(const struct change *w) { return &g_dev.ri.rdram.dram[w->at / 4]; }

static const struct change *next_word(const struct change *w)
{
   ++w;
   return w < title->words + WORDS && w->at ? w : NULL;
}

static int all_there(int ours)
{
   const struct change *w;
   for (w = title->words; w; w = next_word(w))
      if (*word_at(w) != (ours ? w->ours : w->game))
         return 0;
   return 1;
}

static void write_word(const struct change *w, uint32_t value)
{
   if (*word_at(w) == value)
      return;
   rdram_guard_before_dma(w->at, 4);
   invalidate_r4300_physical_range(w->at, 4);
   *word_at(w) = value;
}

/* `word` with every byte that is ours put back to the game's. Byte by byte,
 * because a cheat code writes one or two of the four and the rest would stay
 * ours. These places are never loaded with anything else than the program. */
static uint32_t without_ours(const struct change *w, uint32_t word)
{
   uint32_t byte;
   for (byte = 0xff; byte; byte <<= 8)
      if (!((word ^ w->ours) & byte))
         word = (word & ~byte) | (w->game & byte);
   return word;
}

/* After power-on or a reset IPL3 loads the first megabyte of the program and
 * sums it for several fields, and does not start a program whose sum is wrong.
 * Ms. Pac-Man's is packed: its loader then unpacks the game and copies from what
 * it has already unpacked, four of our words among it. The wait must cover both.
 * The boot ROM leaves 1,023 in VI_V_INTR, a line no picture has; the game puts
 * its own there when it sets up the VI. */
static int boots(void) { return (g_dev.vi.regs[VI_V_INTR_REG] & 0x3ff) == 0x3ff; }

/* A program that differs from the game's in one of these words, by a cheat
 * code, an achievement tool or a ROM hack, is another program: it is left as
 * it is, and what was changed before goes back. */
void title_code_apply(void)
{
   const struct change *w;
   if (!title || boots() || (made && all_there(1)))
      return;
   for (w = made ? title->words : NULL; w; w = next_word(w))
      write_word(w, without_ours(w, *word_at(w)));
   if (all_there(0))
   {
      made = 1;
      for (w = title->words; w; w = next_word(w))
         write_word(w, w->ours);
   }
}

/* `rdram` is the copy of RDRAM in a savestate: puts the game's own
 * instructions back there. */
static void restore(unsigned char *rdram)
{
   const struct change *w;
   uint32_t word;
   for (w = made ? title->words : NULL; w; w = next_word(w))
   {
      memcpy(&word, rdram + w->at, 4);
      word = without_ours(w, word);
      memcpy(rdram + w->at, &word, 4);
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
         DebugMessage(M64MSG_INFO, "%s at full speed.", title->what);
      }
   savestate_rdram_saved = title ? restore : NULL;
   savestate_rdram_loaded = title ? title_code_apply : NULL;
}

/* Mario Kart 64 stores how many steps a race takes for the next picture in five
 * places, and at full speed all five must store 2 (main/title_code.c). A
 * program with the same five stores at the game's addresses runs here on every
 * engine, over several fields: the change must reach code that has already
 * run, no savestate may hold it, and a state must load at either speed. The
 * other titles' words are checked in RDRAM only, from the console's boot on. */
#include <stdio.h>
#include <string.h>

#include "support/cpu_harness.h"
#include "main/cheat.h"
#include "main/device.h"
#include "main/main.h"
#include "main/rom.h"
#include "main/savestates.h"
#include "main/title_code.h"
#include "r4300/r4300_core.h"

#define CODE 0x00001700u
#define STATE_MAX (24u << 20)

struct release { const char *code; unsigned revision; uint16_t steps; uint32_t at[5]; };
static const struct release releases[] = {
   { "NKTE", 0, 0x0114, { 0x17b8, 0x195c, 0x1b38, 0x1b6c, 0x1b80 } },
   { "NKTP", 0, 0x0254, { 0x1798, 0x193c, 0x1b18, 0x1b4c, 0x1b60 } },
   { "NKTP", 1, 0x0174, { 0x1798, 0x193c, 0x1b18, 0x1b4c, 0x1b60 } },
   { "NKTJ", 0, 0xdb04, { 0x1798, 0x193c, 0x1b18, 0x1b4c, 0x1b60 } },
   { "NKTJ", 1, 0xc8ec, { 0x1798, 0x193c, 0x1b18, 0x1b4c, 0x1b60 } },
};
static const struct release other_title = { "NKTG", 0, 0x0114, { 0x17b8, 0x195c, 0x1b38, 0x1b6c, 0x1b80 } };
static const unsigned from[5] = { V1, V1, V1, V1, T5 };
static const uint32_t games[5] = { 3, 3, 3, 3, 4 }, twos[5] = { 2, 2, 2, 2, 2 }, edited[5] = { 4, 3, 3, 3, 4 }, cheated[5] = { 0, 3, 3, 3, 4 };

static unsigned char state[STATE_MAX], boot_state[STATE_MAX];
static const struct release *release;
static const char *what;
static int frames, full_speed, other_speed, every_field, cheat, failures;
/* Fields a cheat code takes until the program is what it stays. It is on from
 * the second field; ON_AND_OFF switches it off two fields later. The entry
 * answers one field after either. */
enum { ON = 1, ON_AND_OFF = 3 };
static const uint32_t *expected;

static uint32_t *rdram(uint32_t address) { return &g_dev.ri.rdram.dram[address / 4]; }
static uint32_t variable(void) { return 0x00150000u + (uint32_t)(int16_t)release->steps; }

/* Each store has a variable of its own here, one word after the other. */
static void check(const char *when)
{
   unsigned i;
   for (i = 0; i < 5; ++i)
      if (*rdram(variable() + 4 * i) != expected[i])
      {
         printf("FAIL %s revision %u, %s, %s: store %u gave %u, not %u\n", release->code, release->revision,
               what, when, i, *rdram(variable() + 4 * i), expected[i]);
         ++failures;
      }
   memset(rdram(variable()), 0, 5 * 4);
}

static unsigned state_holds(uint32_t word)
{
   size_t i;
   unsigned found = 0;
   for (i = 0; i + 4 <= STATE_MAX; i += 4)
      found += !memcmp(state + i, &word, 4);
   return found;
}

static void frame_end(void)
{
   ++frames;
   /* As run-ahead and rewind do. */
   if (every_field && (!savestates_save_m64p(state, STATE_MAX) || !savestates_load_m64p(state, STATE_MAX)))
      ++failures;
   /* In the core codes are written before title_code_apply. This hook runs
    * after it, so the entry sees them a field later. */
   if (cheat && frames == 2)
   {
      char code[32];
      snprintf(code, sizeof(code), "%08X AC20", 0x81000000u | release->at[0]);   /* sw r0 */
      if (!cheat_add_text("test", code))
         ++failures;
   }
   if (cheat == ON_AND_OFF && frames == 4 && !cheat_set_enabled("test", 0))
      ++failures;
   cheat_apply_cheats(ENTRY_VI);
   if (cheat && frames == 2 + cheat)
      memset(rdram(variable()), 0, 5 * 4);
   if (frames == 1)
      memset(rdram(variable()), 0, 5 * 4);   /* what ran before the first field's end */
   if (frames == 3 + cheat)
   {
      check("running");
      memset(state, 0, sizeof(state));
      if (!savestates_save_m64p(state, STATE_MAX) || !state_holds(mips_sw(T5, (int16_t)release->steps, AT))
            || state_holds(mips_sw(A0, (int16_t)release->steps, AT))
            || state_holds(mips_sw(T4, (int16_t)release->steps, AT)))
      {
         printf("FAIL %s revision %u, %s: the state does not hold the game's own program\n",
               release->code, release->revision, what);
         ++failures;
      }
   }
   if (frames == 5 + cheat)
   {
      check("after a save");
      if (other_speed)
      {
         full_speed = !full_speed;
         expected = full_speed ? twos : games;
         title_code_select(full_speed);
      }
      if (!savestates_load_m64p(state, STATE_MAX))
         ++failures;
      memset(rdram(variable()), 0, 5 * 4);
   }
   if (frames == 7 + cheat)
   {
      check(other_speed ? "loaded at the other speed" : "loaded at the same speed");
      cpu_harness_stop();
   }
}

static void prepare(void)
{
   memcpy(ROM_PARAMS.game_code, release->code, 5);
   ROM_HEADER.mask_ROM_version = release->revision;
   title_code_select(full_speed);
}

static void run(enum cpu_engine engine, const char *name, int at_full_speed, int change, const uint32_t *gives)
{
   struct mips_program p = {0};
   unsigned i;
   what = name; full_speed = at_full_speed; other_speed = change; frames = 0;
   expected = gives;
   emit_li(&p, A0, 2);
   emit_li(&p, T4, 2);
   emit_li(&p, V1, 3);
   emit_li(&p, T5, 4);
   {
      const size_t loop = p.count;
      emit(&p, mips_lui(AT, 0x8015));
      for (i = 0; i < 5; ++i)
      {
         while (CODE + 4 * p.count < release->at[i])
            emit(&p, mips_nop());
         emit(&p, mips_sw(gives == edited && !i ? T5 : from[i], (int16_t)release->steps, AT));
         emit(&p, mips_addiu(AT, AT, 4));
      }
      emit(&p, mips_beq(R0, R0, (int16_t)(loop - p.count - 1)));
      emit(&p, mips_nop());
   }
   cpu_harness_run(engine, p.words, p.count, CODE);
   cheat_delete_all();
   if (frames != 7 + cheat)
   {
      printf("FAIL %s, %s: ended after %d fields\n", cpu_engine_names[engine], name, frames);
      ++failures;
   }
}

/* The titles whose words are changed one by one. The words stand in RDRAM here
 * and are not run: this checks which word becomes which, and when. A cheat code
 * is written over half of one of them. */
struct word { uint32_t at, game, ours; };
struct program { const char *code; unsigned revision; struct word words[16]; };
static const struct program programs[] = {
   { "NTJE", 0, { { 0x5de54, 0, 0xafb202a8 }, { 0x5d694, 0, 0x3c06800e }, { 0x5d69c, 0x24060001, 0x8cc6aef8 }, { 0x5d6d8, 0x00021482, 0x52060004 },
                  { 0x5d6dc, 0x14460003, 0x02202021 }, { 0x5d6e4, 0x3c03800c, 0x54400001 }, { 0x5d6e8, 0x8c6341b4, 0x00801821 }, { 0x5d728, 0x0c0176d0, 0x10000003 },
                  { 0x5d738, 0x26310001, 0x3c04800e }, { 0x5d73c, 0x2a220032, 0x24843c78 }, { 0x5d740, 0x5040fff6, 0x0c016935 }, { 0x5d744, 0x24110002, 0x02002821 },
                  { 0x5d748, 0x080175c7, 0x080175ea }, { 0x3d770, 0x3c014040, 0x10400084 }, { 0x3d774, 0x44812000, 0x3c014040 }, { 0x3d778, 0, 0x44812000 } } },
   { "NTJP", 0, { { 0x5de24, 0, 0xafb202a8 }, { 0x5d664, 0, 0x3c06800e }, { 0x5d66c, 0x24060001, 0x8cc6b338 }, { 0x5d6a8, 0x00021482, 0x52060004 },
                  { 0x5d6ac, 0x14460003, 0x02202021 }, { 0x5d6b4, 0x3c03800c, 0x54400001 }, { 0x5d6b8, 0x8c634224, 0x00801821 }, { 0x5d6f8, 0x0c0176c4, 0x10000003 },
                  { 0x5d708, 0x26310001, 0x3c04800e }, { 0x5d70c, 0x2a220032, 0x248440b8 }, { 0x5d710, 0x5040fff6, 0x0c016929 }, { 0x5d714, 0x24110002, 0x02002821 },
                  { 0x5d718, 0x080175bb, 0x080175de }, { 0x3d700, 0x3c014040, 0x10400084 }, { 0x3d704, 0x44812000, 0x3c014040 }, { 0x3d708, 0, 0x44812000 } } },
   { "NP9E", 0, { { 0x852e0, 0x24040100, 0x24040200 }, { 0x85728, 0x30420001, 0x30420003 }, { 0x85e2c, 0x30420003, 0x30420007 },
                  { 0x85eec, 0x30420003, 0x30420007 }, { 0x07f74, 0x3c03800d, 0x304203fc }, { 0x07f80, 0x8c644790, 0x8ca44790 } } },
};
static const struct program *program;
static const struct word *cheated_word;
static uint32_t with_cheat;   /* that word while the code is on */
static int low_half;

#define EACH_WORD(w) for (w = program->words; w < program->words + 16 && w->at; ++w)

static void words_are(int ours, int cheat_on, const char *when)
{
   const struct word *w;
   EACH_WORD(w)
   {
      const uint32_t want = cheat_on && w == cheated_word ? with_cheat : ours ? w->ours : w->game;
      if (*rdram(w->at) != want)
      {
         printf("FAIL %s, code at %06x, %s: %06x holds %08x, not %08x\n", program->code,
               cheated_word->at + 2 * low_half, when, w->at, *rdram(w->at), want);
         ++failures;
      }
   }
}

/* One word's new value can be another's own. */
static unsigned games_words(uint32_t value)
{
   const struct word *w;
   unsigned n = 0;
   EACH_WORD(w)
      n += w->game == value;
   return n;
}

static void state_is_the_games(void)
{
   const struct word *w;
   memset(state, 0, sizeof(state));
   if (!savestates_save_m64p(state, STATE_MAX))
      ++failures;
   EACH_WORD(w)
      if ((w->game && state_holds(w->game) != games_words(w->game)) || (w->ours && state_holds(w->ours) != games_words(w->ours)))
      {
         printf("FAIL %s: the state does not hold the game's own program\n", program->code);
         ++failures;
      }
}

static void place_words(void)
{
   const struct word *w;
   memcpy(ROM_PARAMS.game_code, program->code, 5);
   ROM_HEADER.mask_ROM_version = program->revision;
   title_code_select(full_speed);
   EACH_WORD(w)
      *rdram(w->at) = w->game;
   g_dev.vi.regs[VI_V_INTR_REG] = 1023;   /* as the boot ROM leaves it */
}

static void check_words(void)
{
   char code[32];
   switch (++frames)
   {
      case 1:   /* IPL3 still sums the program */
         words_are(0, 0, "before the game has set up the VI");
         if (!savestates_save_m64p(boot_state, STATE_MAX))
            ++failures;
         g_dev.vi.regs[VI_V_INTR_REG] = 2;
         break;
      case 2:   /* the field's end has put ours in place */
         words_are(full_speed, 0, "running");
         if (cheated_word == program->words && !low_half)
            state_is_the_games();
         words_are(full_speed, 0, "after a save");
         snprintf(code, sizeof(code), "%08X 1357", 0x81000000u | (cheated_word->at + 2 * low_half));
         with_cheat = low_half ? (cheated_word->game & 0xffff0000u) | 0x1357 : (cheated_word->game & 0xffff) | 0x13570000;
         if (!cheat_add_text("test", code))
            ++failures;
         break;
      case 3:   /* written in the field's end before this one */
         words_are(0, 1, "a cheat code is on");
         if (!cheat_set_enabled("test", 0) || !savestates_save_m64p(state, STATE_MAX))
            ++failures;
         break;
      case 4:
         words_are(full_speed, 0, "the cheat code is off");
         full_speed = !full_speed;
         title_code_select(full_speed);
         if (!savestates_load_m64p(state, STATE_MAX))
            ++failures;
         words_are(0, 1, "loaded at the other speed, saved with the cheat code on");
         if (!savestates_load_m64p(boot_state, STATE_MAX))
            ++failures;
         words_are(0, 0, "a state from the boot loaded");
         break;
      case 5:
         words_are(0, 0, "a field after that");
         g_dev.vi.regs[VI_V_INTR_REG] = 2;
         break;
      default:
         words_are(full_speed, 0, "the game runs again");
         cpu_harness_stop();
   }
   cheat_apply_cheats(ENTRY_VI);
}

static void run_words(int at_full_speed)
{
   struct mips_program p = {0};
   full_speed = at_full_speed; frames = 0;
   emit(&p, mips_beq(R0, R0, -1));
   emit(&p, mips_nop());
   cpu_harness_run(ENGINE_PURE, p.words, p.count, CODE);
   cheat_delete_all();
   if (frames != 6)
   {
      printf("FAIL %s: ended after %d fields\n", program->code, frames);
      ++failures;
   }
}

int main(void)
{
   enum cpu_engine e;
   unsigned r;
   setvbuf(stdout, NULL, _IONBF, 0);
   cpu_harness_set_frame_hook(frame_end);
   cpu_harness_set_prepare_hook(prepare);
   for (e = ENGINE_PURE; e <= ENGINE_CACHED; ++e)
      for (r = 0; r < sizeof(releases) / sizeof(releases[0]); ++r)
      {
         release = &releases[r];
         run(e, "full speed", 1, 0, twos);
         run(e, "full speed, then N64 speed", 1, 1, twos);
         run(e, "N64 speed", 0, 0, games);
         run(e, "N64 speed, then full speed", 0, 1, games);
         run(e, "one store is not the game's", 1, 0, edited);
         every_field = 1;
         run(e, "saved and loaded every field", 1, 0, twos);
         every_field = 0;
         cheat = ON;
         run(e, "a cheat code writes one of the five", 1, 0, cheated);
         cheat = ON_AND_OFF;
         run(e, "a cheat code is switched on and off", 1, 0, twos);
         cheat = 0;
      }
   release = &other_title;
   run(ENGINE_PURE, "another title", 1, 0, games);
   cpu_harness_set_frame_hook(check_words);
   cpu_harness_set_prepare_hook(place_words);
   for (r = 0; r < sizeof(programs) / sizeof(programs[0]); ++r)
   {
      program = &programs[r];
      EACH_WORD(cheated_word)
         for (low_half = 0; low_half < 2; ++low_half)
         {
            run_words(1);
            run_words(0);
         }
   }
   title_code_select(0);
   printf("%d failures\n", failures);
   return failures != 0;
}

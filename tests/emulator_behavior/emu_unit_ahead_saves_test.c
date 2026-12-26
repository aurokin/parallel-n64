/* Save memory goes back with the states of Run-Ahead (libretro/ahead_saves.c). */
#undef NDEBUG
#include <assert.h>
#include <string.h>

#include "ahead_saves.h"

static uint8_t pak[64], gb[8];
static const struct save_region regions[] = { { pak, sizeof(pak) }, { gb, sizeof(gb) } };

static void start(void)
{
   memset(pak, 0, sizeof(pak));
   memset(gb, 0, sizeof(gb));
   ahead_saves_start(regions, 2);
}

/* A game that makes a note in the first free slot, once. */
static void make_note(void)
{
   unsigned i = 0;
   while (pak[i]) ++i;
   pak[i] = 0xaa;
}

/* One frame is run ahead and taken back, then the game gets there itself. */
static void run_ahead(void)
{
   start();
   ahead_saves_keep(100);
   make_note();
   gb[7] = 1;
   assert(ahead_saves_back(100) && pak[0] == 0 && gb[7] == 0);
   make_note();
   assert(pak[0] == 0xaa && pak[1] == 0);
   /* What the game wrote before the state stays. */
   ahead_saves_keep(200);
   assert(ahead_saves_back(200) && pak[0] == 0xaa);
}

/* Preemptive Frames keeps the last frames and goes back to the oldest. It then
 * saves the same times again, now with other saves. */
static void many_frames(void)
{
   int64_t t;

   start();
   for (t = 0; t < 40; ++t)
   {
      ahead_saves_keep(t);
      pak[1] = (uint8_t)(t + 1);
   }
   assert(ahead_saves_back(28) && pak[1] == 28);
   for (t = 29; t < 40; ++t)
   {
      pak[1] = (uint8_t)(100 + t);
      ahead_saves_keep(t);
   }
   assert(ahead_saves_back(35) && pak[1] == 135);
}

/* Frames without a save do not push out the copy the others need. */
static void quiet_frames(void)
{
   int64_t t;

   start();
   pak[2] = 7;
   for (t = 0; t < 100; ++t)
      ahead_saves_keep(t);
   pak[2] = 8;
   assert(ahead_saves_back(0) && pak[2] == 7);
}

/* A state it does not know leaves the saves alone. */
static void unknown_states(void)
{
   int64_t t;

   start();
   assert(!ahead_saves_back(0));
   for (t = 1; t <= 30; ++t)
   {
      pak[3] = (uint8_t)t;
      ahead_saves_keep(t);
   }
   assert(!ahead_saves_back(1) && pak[3] == 30);
   assert(!ahead_saves_back(31) && pak[3] == 30);
   assert(ahead_saves_back(15) && pak[3] == 15);
   /* Nor does the next content get the last one's. */
   start();
   assert(!ahead_saves_back(30) && pak[3] == 0);
}

int main(void)
{
   run_ahead();
   many_frames();
   quiet_frames();
   unknown_states();
   return 0;
}

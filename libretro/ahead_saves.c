#include "ahead_saves.h"

#include <stdlib.h>
#include <string.h>

/* Most frames write no save, and their states share one copy. The frontend goes
 * back 12 frames at most, further only in netplay. */
enum { STATES = 128, COPIES = 16, REGIONS = 4 };

static struct save_region regions[REGIONS];
static unsigned region_count;

/* Copies are numbered from 1; copy n is in slot n % COPIES until n + COPIES. */
static uint8_t *copies[COPIES];
static uint64_t newest;
/* The copy save memory was last equal to. */
static uint64_t current;

static struct { int64_t time; uint64_t copy; } states[STATES];
static unsigned next_state;

static bool held(uint64_t copy)
{
   return copy && copy + COPIES > newest;
}

static bool unchanged(const uint8_t *copy)
{
   unsigned i;
   for (i = 0; i < region_count; copy += regions[i++].size)
      if (memcmp(regions[i].data, copy, regions[i].size))
         return false;
   return true;
}

void ahead_saves_start(const struct save_region *list, unsigned count)
{
   unsigned i;

   region_count = count < REGIONS ? count : REGIONS;
   for (i = 0; i < region_count; ++i)
      regions[i] = list[i];
   for (i = 0; i < COPIES; ++i)
   {
      free(copies[i]);
      copies[i] = NULL;
   }
   memset(states, 0, sizeof(states));
   newest = current = 0;
}

void ahead_saves_keep(int64_t time)
{
   unsigned i;

   if (!held(current) || !unchanged(copies[current % COPIES]))
   {
      uint8_t **slot = &copies[(newest + 1) % COPIES], *to;
      size_t size = 0;

      for (i = 0; i < region_count; ++i)
         size += regions[i].size;
      if (!*slot && !(*slot = (uint8_t*)malloc(size)))
         return;
      for (to = *slot, i = 0; i < region_count; to += regions[i++].size)
         memcpy(to, regions[i].data, regions[i].size);
      current = ++newest;
   }
   for (i = 0; i < STATES; ++i)
      if (states[i].copy && states[i].time == time)
         break;
   if (i == STATES)
   {
      i = next_state;
      next_state = (next_state + 1) % STATES;
   }
   states[i].time = time;
   states[i].copy = current;
}

bool ahead_saves_back(int64_t time)
{
   const uint8_t *from;
   unsigned i;

   for (i = 0; i < STATES; ++i)
      if (states[i].copy && states[i].time == time)
         break;
   if (i == STATES || !held(states[i].copy))
      return false;
   current = states[i].copy;
   from    = copies[current % COPIES];
   /* The frontend may be reading save memory for its file: no needless write. */
   if (!unchanged(from))
      for (i = 0; i < region_count; from += regions[i++].size)
         memcpy(regions[i].data, from, regions[i].size);
   return true;
}

#ifndef PARALLEL_N64_AHEAD_SAVES_H
#define PARALLEL_N64_AHEAD_SAVES_H

#include <libretro.h>

/* Save memory belongs to the game, not the player's savestate. RetroArch's
 * private Run-Ahead and Preemptive Frames buffers are different: the game
 * will run the same frames again and must not see their writes yet. */
bool ahead_saves_keep(retro_environment_t environment, const void *buffer, int64_t time);
void ahead_saves_back(retro_environment_t environment, const void *buffer, int64_t time);
void ahead_saves_clear(void);

#endif

/* Save memory for states that the frontend takes to go back a few frames:
 * Run-Ahead, Preemptive Frames, netplay.
 *
 * A savestate holds no save memory, so that loading an old one cannot take a
 * later save away. But a frame that is run ahead and then taken back also takes
 * back what the game wrote: the game comes to the same write again and must not
 * find it done. Perfect Dark made its note on the pak twice, Namco Museum 64
 * none at all. */
#ifndef PARALLEL_N64_AHEAD_SAVES_H
#define PARALLEL_N64_AHEAD_SAVES_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

struct save_region { void *data; size_t size; };

/* The save memory of the content that starts, at most four regions; none when
 * it ends. Forgets what was kept before. */
void ahead_saves_start(const struct save_region *regions, unsigned count);

/* A state was saved at this master time, and the frontend will go back to it.
 * One saved earlier at the same time is not loaded any more. */
void ahead_saves_keep(int64_t time);

/* That state was loaded. False if its save memory is not known any more; it
 * then stays as it is. */
bool ahead_saves_back(int64_t time);

#endif

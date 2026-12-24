/* Whether this core is a copy that the frontend loaded beside one that is
 * already on screen.
 *
 * RetroArch's Run-Ahead in Second Instance Mode copies the core's file, loads
 * the copy and starts the game in it. The frontend has one set of video
 * callbacks. A copy that asks for Vulkan replaces the first core's: that core
 * then never hears that the video closes, keeps its renderer, and the process
 * crashes when the core's library is unloaded. The copy never gets a renderer
 * either. When the copy refuses the game before it asks for Vulkan, RetroArch
 * says so on screen and runs ahead with one instance, which works. */
#ifndef PARALLEL_N64_SECOND_INSTANCE_H
#define PARALLEL_N64_SECOND_INSTANCE_H

#include <stdbool.h>
#include <libretro.h>

/* True when the frontend's video already runs and the file this code was
 * loaded from is not the core the frontend names. Anything it cannot find out
 * counts as the first core. Call it before SET_HW_RENDER. */
bool is_second_instance(retro_environment_t environ_cb);

#endif

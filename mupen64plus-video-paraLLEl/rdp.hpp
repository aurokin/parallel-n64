#ifndef PARALLEL_RDP_HPP
#define PARALLEL_RDP_HPP

#include "vulkan_headers.hpp"

#include <libretro.h>
#include <libretro_vulkan.h>
#include <memory>
#include <string>
#include <vector>

#include "rdp_device.hpp"
#include "context.hpp"
#include "device.hpp"

namespace RDP
{
bool init();
// Why there is no renderer, for the player; null while there is one.
const char *init_failure();
void deinit();
void begin_frame();

void process_commands();
// In place of process_commands while no renderer runs.
void drop_commands();
extern const struct retro_hw_render_interface_vulkan *vulkan;

extern unsigned width;
extern unsigned height;
// 1, 2, 4 or 8; 0 picks by device when the renderer starts (choose_auto_upscaling).
extern unsigned upscaling;
extern unsigned downscaling_steps;
extern unsigned overscan;
extern bool divot_filter, gamma_dither, vi_aa, vi_scale, dither_filter, interlacing;
extern bool native_texture_lod, native_tex_rect;
extern bool hires_textures;
extern unsigned hires_filter;
extern unsigned hires_memory_mb;
// Core option: dump the textures the hi-res lookup keys and no pack serves.
extern bool hires_dump;
// Core option: process accepted RDP commands on the emulation thread instead
// of the renderer's worker thread (read at renderer init).
extern bool commands_on_emulation_thread;
void reset_hires_messages();
extern std::string hires_cache_path;
extern std::string hires_ident, hires_gliden_name;

void complete_frame();
void deinit();

void profile_refresh_begin();
void profile_refresh_end();
}

#endif

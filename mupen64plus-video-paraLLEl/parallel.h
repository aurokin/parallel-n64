#ifndef PARALLEL_H__
#define PARALLEL_H__

#include <volk.h>
#include <libretro.h>
#include <libretro_vulkan.h>

#ifdef __cplusplus
extern "C" {
#endif

bool parallel_init(const struct retro_hw_render_interface_vulkan *vulkan);
/* Why there is no renderer, for the player, at most 62 characters; NULL while there is one. */
const char *parallel_init_failure(void);
void parallel_deinit(void);
/* ParaLLEl-RDP noise-seed counter carried in savestates (see savestates.h). */
uint32_t parallel_get_noise_state(void);
void parallel_set_noise_state(uint32_t base_primitive_index);
/* ParaLLEl-RDP VI scanout state carried in savestates ("PRVI", see savestates.h).
 * set restores a fresh renderer's state for NULL or a payload it does not define. */
#define PARALLEL_VI_STATE_SIZE 12
void parallel_get_vi_state(unsigned char *out);
void parallel_set_vi_state(const unsigned char *in);
/* Returns the renderer to a freshly started renderer's machine state (see
 * poweron_renderer in device.h); options and caches are kept. */
void parallel_power_on(void);
/* Savestate support (see savestates.h): drain the renderer so RDRAM holds every
 * write of the commands it has taken; the DP command ingest's pending partial
 * command ("PRDC"; get returns 0 if it cannot describe it); hidden RDRAM packed
 * two bits per halfword ("PRHR"; set with NULL restores the power-on 3s). */
#define PARALLEL_DP_INGEST_STATE_SIZE 176
#define PARALLEL_LIVE_RDP_GIVEN 1020 /* SAVESTATE_LIVE_RDP_GIVEN */
void parallel_savestate_sync(void);
void parallel_get_live_rdp(unsigned char *payload);
void parallel_set_live_rdp(const unsigned char *payload, const unsigned char *loads);
void parallel_get_texture_loads(unsigned char *payload);
int parallel_get_dp_ingest(unsigned char *out);
void parallel_set_dp_ingest(const unsigned char *in);
void parallel_get_hidden_rdram(unsigned char *packed, size_t packed_size);
void parallel_set_hidden_rdram(const unsigned char *packed, size_t packed_size);

/* With PARALLEL_N64_SAVE_TIMING set, the core times its savestate work and
 * logs count, median and maximum per step when the renderer shuts down
 * (savestate_timing.hpp). now_us returns 0 when it is off; note records the
 * time since `started_us` for a metric. */
enum parallel_save_timing_metric
{
   PARALLEL_SAVE_TIMING_SAVE_CALL = 0, /* retro_serialize, whole */
   PARALLEL_SAVE_TIMING_LOAD_CALL = 5  /* retro_unserialize, whole */
};
uint64_t parallel_save_timing_now_us(void);
void parallel_save_timing_note(int metric, uint64_t started_us);
bool parallel_frame_is_valid(void);
unsigned parallel_frame_width(void);
unsigned parallel_frame_height(void);
void parallel_begin_frame(void);

void parallel_set_divot_filter(bool enable);
void parallel_set_gamma_dither(bool enable);
void parallel_set_vi_aa(bool enable);
void parallel_set_vi_scale(bool enable);
void parallel_set_dither_filter(bool enable);
void parallel_set_interlacing(bool enable);

void parallel_set_upscaling(unsigned factor);
void parallel_set_downscaling_steps(unsigned steps);
void parallel_set_native_texture_lod(bool enable);
void parallel_set_native_tex_rect(bool enable);
void parallel_set_hires_textures(bool enable);
void parallel_set_hires_filter(unsigned filter);
void parallel_set_hires_memory(unsigned mb);
void parallel_set_hires_dump(bool enable);
void parallel_set_commands_on_emulation_thread(bool enable);
void parallel_set_hires_cache_path(const char *path);
/* Reads a canonical 64-byte ROM header before frontend name normalization. */
void parallel_set_hires_rom_header(const uint8_t *header64);

unsigned parallel_get_upscaling();

void parallel_set_overscan_crop(unsigned pixels);

void parallel_profile_video_refresh_begin(void);
void parallel_profile_video_refresh_end(void);

const VkApplicationInfo *parallel_get_application_info(void);
bool parallel_create_device(struct retro_vulkan_context *context,
      VkInstance instance,
      VkPhysicalDevice gpu,
      VkSurfaceKHR surface,
      PFN_vkGetInstanceProcAddr get_instance_proc_addr,
      const char **required_device_extensions,
      unsigned num_required_device_extensions,
      const char **required_device_layers,
      unsigned num_required_device_layers,
      const VkPhysicalDeviceFeatures *required_features);
VkInstance parallel_create_instance(PFN_vkGetInstanceProcAddr get_instance_proc_addr,
      const VkApplicationInfo *app,
      retro_vulkan_create_instance_wrapper_t create_instance_wrapper,
      void *opaque);
bool parallel_create_device2(struct retro_vulkan_context *context,
      VkInstance instance,
      VkPhysicalDevice gpu,
      VkSurfaceKHR surface,
      PFN_vkGetInstanceProcAddr get_instance_proc_addr,
      retro_vulkan_create_device_wrapper_t create_device_wrapper,
      void *opaque);

#ifdef __cplusplus
}
#endif

#endif

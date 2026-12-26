#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <libretro.h>
#ifndef NO_LIBCO
#include <libco.h>
#endif
#include <compat/fopen_utf8.h>
#include <file/file_path.h>

#include "api/m64p_frontend.h"
#include "plugin/plugin.h"
#include "api/m64p_types.h"
#include "r4300/r4300.h"
#include "r4300/r4300_core.h"
#include "r4300/exception.h"
#include "r4300/interrupt.h"
#include "r4300/idle_yield.h"
#include "r4300/cpu_time_model.h"
#include "ri/rdram_bus.h"
#include "memory/memory.h"
#include "main/main.h"
#include "main/device.h"
#include "main/device_time.h"
#include "main/machine_time.h"
#include "main/cheat.h"
#include "main/title_code.h"
#include "main/version.h"
#include "main/savestates.h"
#include "main/rom.h"
#include "dd/dd_disk.h"
#include "dd/dd_rom.h"
#include "pi/pi_controller.h"
#include "ri/rdram_guard.h"
#ifdef RDRAM_GUARD_TRAP
#include "ri/rdram_guard_trap.h"
#endif
#include "si/pif.h"
#include "libretro_memory.h"
#include "pak_choice.h"
#include "ahead_saves.h"
#include "core_options.h"
#include "core_options_log.h"
#include "core_version.h"
#include "frontend_log.h"
#include "second_instance.h"

/* Cxd4 RSP */
#include "../mupen64plus-rsp-cxd4/config.h"
#include "plugin/audio_libretro/audio_plugin.h"
#include "plugin/audio_libretro/audio_record.h"

#ifndef PRESCALE_WIDTH
#define PRESCALE_WIDTH  640
#endif

#ifndef PRESCALE_HEIGHT
#define PRESCALE_HEIGHT 625
#endif

#if defined(NO_LIBCO) && defined(NEW_DYNAREC)
#error cannot currently use dynarecs without libco
#endif

/* forward declarations */
int InitGfx(void);

#if defined(HAVE_PARALLEL)
#include "../mupen64plus-video-paraLLEl/parallel.h"

/* The renderer defines the PRVI payload that the savestate code frames. */
typedef char parallel_vi_state_size_matches[(PARALLEL_VI_STATE_SIZE == SAVESTATE_VI_PAYLOAD) ? 1 : -1];
typedef char parallel_dp_ingest_size_matches[(PARALLEL_DP_INGEST_STATE_SIZE == SAVESTATE_DP_INGEST_PAYLOAD) ? 1 : -1];
typedef char parallel_live_rdp_given_matches[(PARALLEL_LIVE_RDP_GIVEN == SAVESTATE_LIVE_RDP_GIVEN) ? 1 : -1];

#ifndef RETRO_ENVIRONMENT_GET_HW_RENDER_CONTEXT_NEGOTIATION_INTERFACE_SUPPORT
/* Not in the bundled libretro.h yet. */
#define RETRO_ENVIRONMENT_GET_HW_RENDER_CONTEXT_NEGOTIATION_INTERFACE_SUPPORT (73 | RETRO_ENVIRONMENT_EXPERIMENTAL)
#endif

static struct retro_hw_render_callback hw_render;
static struct retro_hw_render_context_negotiation_interface_vulkan hw_context_negotiation;
static const struct retro_hw_render_interface_vulkan *vulkan;
#endif

struct retro_perf_callback perf_cb;
retro_get_cpu_features_t perf_get_cpu_features_cb = NULL;

retro_log_printf_t log_cb                         = NULL;
retro_video_refresh_t video_cb                    = NULL;
retro_input_poll_t poll_cb                        = NULL;
retro_input_state_t input_cb                      = NULL;
retro_audio_sample_batch_t audio_batch_cb         = NULL;
retro_environment_t environ_cb                    = NULL;

struct retro_rumble_interface rumble;

#define SUBSYSTEM_CART_DISK 0x0101
#define SUBSYSTEM_CART_GB   0x0102

#define MEMORY_GB_SAVE_RAM  ((1 << 8) | RETRO_MEMORY_SAVE_RAM)

/* For content of several files a frontend saves only the memory listed here,
 * under the name of the file it is listed with. */
static const struct retro_subsystem_memory_info n64_cart_memory[] = {
   { "srm", RETRO_MEMORY_SAVE_RAM },
};

static const struct retro_subsystem_rom_info n64_cart_disk[] = {
   { "Cartridge", "n64|z64|v64|bin", false, false, false, n64_cart_memory, 1 },
   { "Disk",      "ndd|bin",         false, false, false, NULL, 0 },
   { NULL }
};

static const struct retro_subsystem_memory_info gb_cart_memory[] = {
   { "srm", MEMORY_GB_SAVE_RAM },
};

static const struct retro_subsystem_rom_info n64_cart_gb[] = {
   { "Cartridge",          "n64|z64|v64|bin", false, false, true, n64_cart_memory, 1 },
   { "Game Boy Cartridge", "gb|gbc",          false, false, true, gb_cart_memory, 1 },
   { NULL }
};

static const struct retro_subsystem_info subsystems[] = {
   { "Cartridge and Disk", "n64_cart_disk", n64_cart_disk, 2, SUBSYSTEM_CART_DISK},
   { "Cartridge and Game Boy Cartridge (Transfer Pak)", "n64_cart_gb", n64_cart_gb, 2, SUBSYSTEM_CART_GB},
   { NULL }
};

save_memory_data saved_memory;

/* The Game Boy cartridge in player 1's Transfer Pak, if one was loaded. */
static uint8_t* gb_rom;
static uint8_t gb_save[GB_CART_MAX_SAVE];

static uint64_t host_seconds(void)
{
   return (uint64_t)time(NULL);
}

static struct gb_cart* gb_cartridge(void)
{
   return &g_dev.si.pif.controllers[0].transferpak.gb_cart;
}

static void remove_gb_cartridge(void)
{
   memset(gb_cartridge(), 0, sizeof(struct gb_cart));
   free(gb_rom);
   gb_rom = NULL;
}

static bool insert_gb_cartridge(const struct retro_game_info *info)
{
   remove_gb_cartridge();
   if (!info->data || info->size == 0 || !(gb_rom = malloc(info->size)))
      return false;
   memcpy(gb_rom, info->data, info->size);
   memset(gb_save, 0xff, sizeof(gb_save));
   if (init_gb_cart(gb_cartridge(), gb_rom, info->size, gb_save) == 0)
   {
      gb_cartridge()->host_time = host_seconds;
      return true;
   }
   if (log_cb)
      log_cb(RETRO_LOG_ERROR, "Transfer Pak: not a Game Boy cartridge with a supported mapper (plain, MBC1, MBC2, MBC3, MBC5, HuC1 or HuC3).\n");
   remove_gb_cartridge();
   return false;
}

#ifdef NO_LIBCO
static bool stop_stepping;
#else
cothread_t main_thread;
static cothread_t game_thread;
/* Whether a load has entered game_thread. It runs one session: after a failed
 * load or an unload it only switches back, so the next load needs a new one. */
static bool game_thread_used;
#endif

static bool vulkan_inited           = false;

int astick_deadzone                       = 0;
int astick_snap_active                    = 0;
int astick_snap_max_angle                 = 15;
int astick_snap_min_displacement_percent  = 70;
int astick_sensitivity                    = 100;
int first_time                            = 1;
bool flip_only                            = false;

static uint8_t* cart_data           = NULL;
static uint32_t cart_size           = 0;
static uint8_t* disk_data           = NULL;
static uint32_t disk_size           = 0;

static bool     emu_initialized     = false;
static unsigned audio_buffer_size   = 2048;

static bool     first_context_reset = false;

/* The RSP that "auto" selects: paraLLEl-RSP when it is built in, else CXD4. */
#if defined(HAVE_PARALLEL_RSP)
#define RSP_PLUGIN_AUTO RSP_PARALLEL
#else
#define RSP_PLUGIN_AUTO RSP_CXD4
#endif
static enum rsp_plugin_type rsp_plugin = RSP_PLUGIN_AUTO;
uint32_t screen_width               = 640;
uint32_t screen_height              = 480;
uint32_t screen_pitch               = 0;

unsigned int FAKE_SDL_TICKS         = 0;

bool alternate_mapping;

static bool initializing            = true;
/* From a successful retro_load_game to retro_unload_game. */
static bool content_loaded          = false;

/* after the controller's CONTROL* member has been assigned we can update
 * them straight from here... */
extern int input_has_mouse(void);
extern void input_collect_mouse_motion(void);
extern void inputSetPresent(unsigned port, int present);
/* The motor of a Rumble Pak: a new order, and what a loaded state says. */
extern void input_set_motor(unsigned port, bool on);
extern void input_motor_loaded(unsigned port, bool on);
extern struct
{
    CONTROL *control;
    BUTTONS buttons;
} controller[4];

/* ...but it won't be at least the first time we're called, in that case set
 * these instead for input_plugin to read. */
int pad_pak_types[4];

int pad_present[4] = {1, 1, 1, 1};

static void n64DebugCallback(void* aContext, int aLevel, const char* aMessage)
{
    enum retro_log_level level;
    if (!log_cb)
       return;

    switch (aLevel)
    {
       case M64MSG_ERROR:
          level = RETRO_LOG_ERROR;
          break;
       case M64MSG_INFO:
          level = RETRO_LOG_INFO;
          break;
       case M64MSG_WARNING:
          level = RETRO_LOG_WARN;
          break;
       case M64MSG_VERBOSE:
       case M64MSG_STATUS:
          level = RETRO_LOG_DEBUG;
          break;
       default:
          return;
    }
    /* As an argument: a message can hold a game's name or a path, with any
     * characters in it. */
    log_cb(level, "mupen64plus: %s\n", aMessage);
}

extern m64p_rom_header ROM_HEADER;

static void core_settings_autoselect_rsp_plugin(void);

static void core_settings_set_defaults(void)
{
   struct retro_variable rsp_var = { "parallel-n64-rspplugin", 0 };
   environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &rsp_var);

   /* Load RSP plugin core option */

   if (rsp_var.value)
   {
      if (rsp_var.value && !strcmp(rsp_var.value, "auto"))
         core_settings_autoselect_rsp_plugin();
      if (rsp_var.value && !strcmp(rsp_var.value, "cxd4"))
         rsp_plugin = RSP_CXD4;
      if (rsp_var.value && !strcmp(rsp_var.value, "parallel"))
         rsp_plugin = RSP_PARALLEL;
   }
}



static void core_settings_autoselect_rsp_plugin(void)
{
   struct retro_variable rsp_var = { "parallel-n64-rspplugin", 0 };

   environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &rsp_var);

   if (rsp_var.value && strcmp(rsp_var.value, "auto") != 0)
      return;

   rsp_plugin = RSP_PLUGIN_AUTO;

   if (
          (!strcmp((const char*)ROM_HEADER.Name, "GAUNTLET LEGENDS"))
      )
   {
      rsp_plugin = RSP_CXD4;
   }

   /* This only runs from emu_step_initialize(), after retro_load_game() has
    * set vulkan_inited, so it always overrides the Gauntlet Legends case:
    * that game runs on RSP_PLUGIN_AUTO like every other. The case is kept
    * until Gauntlet Legends has been checked on paraLLEl-RSP. */
   if (vulkan_inited)
      rsp_plugin = RSP_PLUGIN_AUTO;

}

static void setup_variables(void)
{

   static const struct retro_controller_description port[] = {
      { "Controller", RETRO_DEVICE_JOYPAD },
      { "Mouse", RETRO_DEVICE_MOUSE },
      { "RetroPad", RETRO_DEVICE_JOYPAD },
   };

   static const struct retro_controller_info ports[] = {
      { port, 3 },
      { port, 3 },
      { port, 3 },
      { port, 3 },
      { 0, 0 }
   };

   core_options_set(environ_cb);
   environ_cb(RETRO_ENVIRONMENT_SET_CONTROLLER_INFO, (void*)ports);
   environ_cb(RETRO_ENVIRONMENT_SET_SUBSYSTEM_INFO, (void*)subsystems);
}

/* Releases what a load opened, so that the next one starts clean: the core
 * refuses to open an image while one is open or its machine runs. */
static void close_images(void)
{
   mupen_main_exit();
   CoreDoCommand(M64CMD_ROM_CLOSE, 0, NULL);
   CoreDoCommand(M64CMD_DISK_CLOSE, 0, NULL);
   CoreDoCommand(M64CMD_DDROM_CLOSE, 0, NULL);
   g_dd_disk = NULL;
   g_dd_disk_size = 0;
   g_ddrom_size = 0;
}

/* Whether an image is a cartridge's; else it is a 64DD disk's, which begins
 * with one of two words. */
static bool is_cartridge_rom(const void *data, size_t size)
{
   uint32_t word;
   if (size < sizeof(word))
      return true;
   memcpy(&word, data, sizeof(word));
   return word != 0x16D348E8 && word != 0x56EE6322;
}

static bool emu_step_load_data()
{
   const char *dir;
   bool loaded = false;

   if(CoreStartup(FRONTEND_API_VERSION, ".", ".", "Core", n64DebugCallback, 0, 0) && log_cb)
       log_cb(RETRO_LOG_ERROR, "mupen64plus: Failed to initialize core\n");

   if (cart_data != NULL && cart_size != 0)
   {
      /* N64 Cartridge loading */
      loaded = true;

      if (log_cb)
         log_cb(RETRO_LOG_INFO, "EmuThread: M64CMD_ROM_OPEN\n");

      if(CoreDoCommand(M64CMD_ROM_OPEN, cart_size, (void*)cart_data))
      {
         if (log_cb)
            log_cb(RETRO_LOG_ERROR, "mupen64plus: Failed to load ROM\n");
         goto load_fail;
      }

      free(cart_data);
      cart_data = NULL;

      if (log_cb)
         log_cb(RETRO_LOG_INFO, "EmuThread: M64CMD_ROM_GET_HEADER\n");

#ifdef HAVE_PARALLEL
      /* Capture the raw header before GET_HEADER substitutes its normalized name. */
      parallel_set_hires_rom_header((const uint8_t *)&ROM_HEADER);
#endif
      if(CoreDoCommand(M64CMD_ROM_GET_HEADER, sizeof(ROM_HEADER), &ROM_HEADER))
      {
         if (log_cb)
            log_cb(RETRO_LOG_ERROR, "mupen64plus; Failed to query ROM header information\n");
         goto load_fail;
      }
   }
   if (disk_data != NULL && disk_size != 0)
   {
      /* 64DD Disk loading */
      char disk_ipl_path[4096];
      FILE *fPtr;
      long romlength = 0;
      uint8_t* ipl_data = NULL;

      loaded = true;
      if (!environ_cb(RETRO_ENVIRONMENT_GET_SYSTEM_DIRECTORY, &dir) || !dir)
         goto load_fail;

      /* connect saved_memory.disk to disk */
      g_dd_disk = saved_memory.disk;

      if (log_cb)
         log_cb(RETRO_LOG_INFO, "EmuThread: M64CMD_DISK_OPEN\n");
      printf("M64CMD_DISK_OPEN\n");

      if(CoreDoCommand(M64CMD_DISK_OPEN, disk_size, (void*)disk_data))
      {
         if (log_cb)
            log_cb(RETRO_LOG_ERROR, "mupen64plus: Failed to load DISK\n");
         goto load_fail;
      }

      free(disk_data);
      disk_data = NULL;

      /* 64DD IPL LOAD - assumes "64DD_IPL.bin" is in system folder */
      fill_pathname_join(disk_ipl_path, dir, "64DD_IPL.bin", sizeof(disk_ipl_path));

      if (log_cb)
         log_cb(RETRO_LOG_INFO, "64DD_IPL.bin path: %s\n", disk_ipl_path);

      /* The frontend gives the folder in UTF-8 on every system. */
      fPtr = (FILE*)fopen_utf8(disk_ipl_path, "rb");
      if (fPtr == NULL)
      {
         if (log_cb)
            log_cb(RETRO_LOG_ERROR, "mupen64plus: Failed to load DISK IPL\n");
         goto load_fail;
      }

      fseek(fPtr, 0L, SEEK_END);
      romlength = ftell(fPtr);
      fseek(fPtr, 0L, SEEK_SET);

      ipl_data = romlength > 0 ? malloc(romlength) : NULL;
      if (ipl_data == NULL)
      {
         if (log_cb)
            log_cb(RETRO_LOG_ERROR, "mupen64plus: couldn't allocate DISK IPL buffer\n");
         fclose(fPtr);
         free(ipl_data);
         ipl_data = NULL;
         goto load_fail;
      }

      if (fread(ipl_data, 1, romlength, fPtr) != (size_t)romlength)
      {
         if (log_cb)
            log_cb(RETRO_LOG_ERROR, "mupen64plus: couldn't read DISK IPL file to buffer\n");
         fclose(fPtr);
         free(ipl_data);
         ipl_data = NULL;
         goto load_fail;
      }
      fclose(fPtr);

      if (log_cb)
         log_cb(RETRO_LOG_INFO, "EmuThread: M64CMD_DDROM_OPEN\n");
      printf("M64CMD_DDROM_OPEN\n");

      if(CoreDoCommand(M64CMD_DDROM_OPEN, romlength, (void*)ipl_data))
      {
         if (log_cb)
            log_cb(RETRO_LOG_ERROR, "mupen64plus: Failed to load DDROM\n");
         free(ipl_data);
         ipl_data = NULL;
         goto load_fail;
      }

      if (log_cb)
         log_cb(RETRO_LOG_INFO, "EmuThread: M64CMD_ROM_GET_HEADER\n");

#ifdef HAVE_PARALLEL
      /* Capture the raw header before GET_HEADER substitutes its normalized name. */
      parallel_set_hires_rom_header((const uint8_t *)&ROM_HEADER);
#endif
      if(CoreDoCommand(M64CMD_ROM_GET_HEADER, sizeof(ROM_HEADER), &ROM_HEADER))
      {
         if (log_cb)
            log_cb(RETRO_LOG_ERROR, "mupen64plus; Failed to query ROM header information\n");
         goto load_fail;
      }
   }
   return loaded;

load_fail:
   close_images();
   free(cart_data);
   cart_data = NULL;
   free(disk_data);
   disk_data = NULL;
   stop = 1;

   return false;
}

bool emu_step_render(void)
{
   if (flip_only)
   {
#if defined(HAVE_PARALLEL)
      parallel_profile_video_refresh_begin();
      video_cb(parallel_frame_is_valid() ? RETRO_HW_FRAME_BUFFER_VALID : NULL,
              parallel_frame_width(), parallel_frame_height(), 0);
      parallel_profile_video_refresh_end();
#endif
      return true;
   }

   return false;
}

static void emu_step_initialize(void)
{
   if (emu_initialized)
      return;

   emu_initialized = true;

   core_settings_set_defaults();
   core_settings_autoselect_rsp_plugin();

   plugin_connect_all(rsp_plugin);

   if (log_cb)
      log_cb(RETRO_LOG_INFO, "EmuThread: M64CMD_EXECUTE.\n");

   CoreDoCommand(M64CMD_EXECUTE, 0, NULL);
}

static void save_dd(unsigned char *payload) { dd_save_state(&g_dev.dd, payload); }
static void load_dd(const unsigned char *payload) { dd_load_state(&g_dev.dd, payload); }

/* Attaches the savestate and power-on hooks for the session's renderer and
 * 64DD, or detaches them, and fixes the RDRAM size states are written for. */
static void attach_renderer_state(bool attach)
{
   savestate_rdram_size = attach ? main_configured_rdram_size() : 0;
   savestate_dd_get = attach && g_dd_disk ? save_dd : NULL;
   savestate_dd_set = attach && g_dd_disk ? load_dd : NULL;
#if defined(HAVE_PARALLEL)
   savestate_live_rdp_get = attach ? parallel_get_live_rdp : NULL;
   savestate_live_rdp_set = attach ? parallel_set_live_rdp : NULL;
   savestate_texture_loads_get = attach ? parallel_get_texture_loads : NULL;
   savestate_rdp_noise_get = attach ? parallel_get_noise_state : NULL;
   savestate_rdp_noise_set = attach ? parallel_set_noise_state : NULL;
   savestate_vi_state_get = attach ? parallel_get_vi_state : NULL;
   savestate_vi_state_set = attach ? parallel_set_vi_state : NULL;
   poweron_renderer = attach ? parallel_power_on : NULL;
   savestate_renderer_sync = attach ? parallel_savestate_sync : NULL;
   savestate_dp_ingest_get = attach ? parallel_get_dp_ingest : NULL;
   savestate_dp_ingest_set = attach ? parallel_set_dp_ingest : NULL;
   savestate_hidden_rdram_get = attach ? parallel_get_hidden_rdram : NULL;
   savestate_hidden_rdram_set = attach ? parallel_set_hidden_rdram : NULL;
#endif
}

static void show_warning(const char *text);

#ifdef HAVE_PARALLEL
/* The game runs on without a renderer, so without this the player gets a black
 * screen. The message goes after eight seconds: it is shown again as long as
 * there is no picture. Only a graphics start that failed counts. */
static bool picture_missing;
static unsigned frames_without_picture;
static void explain_missing_picture(void)
{
   const char *reason = picture_missing ? parallel_init_failure() : NULL;
   if (reason && frames_without_picture++ % 480 == 0)
      show_warning(reason);
}
#endif

void reinit_gfx_plugin(void)
{
#ifdef HAVE_PARALLEL
    bool ready = false;
#endif

    if(first_context_reset)
    {
        first_context_reset = false;
#ifndef NO_LIBCO
        co_switch(game_thread);
#endif
    }

#ifdef HAVE_PARALLEL
    if (!environ_cb(RETRO_ENVIRONMENT_GET_HW_RENDER_INTERFACE, &vulkan) || !vulkan)
    {
       if (log_cb)
          log_cb(RETRO_LOG_ERROR, "Failed to obtain Vulkan interface.\n");
    }
    else
    {
       /* The savestate hooks stay attached for the whole content session
        * (attach_renderer_state); without a renderer they report a fresh
        * renderer's state and keep what a load gives them for the next one. */
       ready = parallel_init(vulkan);
       if (!ready && log_cb)
          log_cb(RETRO_LOG_ERROR, "parallel-RDP init failed; nothing will be rendered.\n");
    }
    picture_missing = !ready;
    frames_without_picture = 0;
    explain_missing_picture();
#endif
}

void deinit_gfx_plugin(void)
{
#if defined(HAVE_PARALLEL)
    parallel_deinit();
#endif
}

#ifdef NO_LIBCO
static void EmuThreadInit(void)
{
    emu_step_initialize();

    initializing = false;

    main_pre_run();
}

static void EmuThreadStep(void)
{
    stop_stepping = false;
    main_run();
}
#else
static void EmuThreadFunction(void)
{
    if (!emu_step_load_data())
       goto load_fail;

    /* ROM is loaded, switch back to main thread
     * so retro_load_game can return (returning failure if needed).
     * We'll continue here once the context is reset. */
    co_switch(main_thread);

    emu_step_initialize();

    /*Context is reset too, everything is safe to use.
     * Now back to main thread so we don't start pushing
     * frames outside retro_run. */
    co_switch(main_thread);

    initializing = false;
    main_pre_run();
    main_run();
    if (log_cb)
       log_cb(RETRO_LOG_INFO, "EmuThread: co_switch main_thread.\n");

    co_switch(main_thread);

load_fail:
    /*NEVER RETURN! That's how libco rolls */
    while(1)
    {
       if (log_cb)
          log_cb(RETRO_LOG_ERROR, "Running Dead N64 Emulator\n");
       co_switch(main_thread);
    }
}

static cothread_t create_game_thread(void)
{
   game_thread_used = false;
   return co_create(65536 * sizeof(void*) * 16, EmuThreadFunction);
}
#endif

const char* retro_get_system_directory(void)
{
    const char* dir;
    environ_cb(RETRO_ENVIRONMENT_GET_SYSTEM_DIRECTORY, &dir);

    return dir ? dir : ".";
}


void retro_set_video_refresh(retro_video_refresh_t cb) { video_cb = cb; }
void retro_set_audio_sample(retro_audio_sample_t cb)   { }
void retro_set_audio_sample_batch(retro_audio_sample_batch_t cb) { audio_batch_cb = cb; }
void retro_set_input_poll(retro_input_poll_t cb) { poll_cb = cb; }
void retro_set_input_state(retro_input_state_t cb) { input_cb = cb; }


void retro_set_environment(retro_environment_t cb)
{
   environ_cb = cb;

   setup_variables();
}

void retro_get_system_info(struct retro_system_info *info)
{
   info->library_name = "ParaLLEish";
#ifndef GIT_VERSION
#define GIT_VERSION ""
#endif
   info->library_version = PARALLEISH_VERSION PARALLEISH_VERSION_SUFFIX GIT_VERSION;
   info->valid_extensions = "n64|v64|z64|bin|u1|ndd";
   info->need_fullpath = false;
   info->block_extract = false;
}

/* Get the system type associated to a ROM country code. */
static m64p_system_type rom_country_code_to_system_type(char country_code)
{
    switch (country_code)
    {
        /* PAL codes */
        case 0x44:
        case 0x46:
        case 0x49:
        case 0x50:
        case 0x53:
        case 0x55:
        case 0x58:
        case 0x59:
            return SYSTEM_PAL;

        /* NTSC codes */
        case 0x37:
        case 0x41:
        case 0x45:
        case 0x4a:
        default: /* Fallback for unknown codes */
            return SYSTEM_NTSC;
    }
}

/* The frame rate the frontend is told, which retro_run keeps. */
static double frame_rate(void)
{
   /* The AI paces audio as expected_refresh_rate VI periods per second of
    * samples (sound_second in ai_controller.c), so frames and audio are
    * produced together at exactly that rate, whatever V_SYNC and the count
    * per scanline make the VI period in CPU counts. Read it from the ROM's
    * system type, which the VI is initialised from, because the VI itself
    * is not initialised yet when the frontend asks after loading. */
   /* With device time the VI runs off the video clock, so frames come at
    * the console's rate: 59.83 fields a second on NTSC, not 60. The frontend
    * asks before the game has programmed the VI, so this is the TV standard's
    * progressive raster; an interlaced mode's fields are 0.2% shorter. */
   if (g_dev.vi.device_time)
      return vi_field_rate_from_tv_standard(ROM_PARAMS.systemtype);
   return vi_expected_refresh_rate_from_tv_standard(ROM_PARAMS.systemtype);
}

/* The width of the picture for its height: the Picture Shape option. */
static float picture_shape(void)
{
   struct retro_variable var = { "parallel-n64-aspectratiohint", NULL };

   if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value && !strcmp(var.value, "widescreen"))
      return 16.0f / 9.0f;
   return 4.0f / 3.0f;
}

/* The shape the frontend was last given. */
static float told_shape;

void retro_get_system_av_info(struct retro_system_av_info *info)
{
   m64p_system_type region = rom_country_code_to_system_type(ROM_HEADER.destination_code);

   /* The base size is what the frontend sizes its window from. The picture
    * itself is the renderer's scanout, 640x240 (576 with PAL interlace) times
    * the upscaling factor, whatever the base size is, so the maximum covers
    * both. The factor is not known yet when the option leaves it to the
    * renderer: "auto" goes up to 4x. */
   info->geometry.base_width   = screen_width;
   info->geometry.base_height  = screen_height;
   info->geometry.max_width    = screen_width;
   info->geometry.max_height   = screen_height;
#ifdef HAVE_PARALLEL
   {
      unsigned factor = parallel_get_upscaling();
      if (!factor)
         factor = 4;
      if (info->geometry.max_width < 640 * factor)
         info->geometry.max_width = 640 * factor;
      if (info->geometry.max_height < 576 * factor)
         info->geometry.max_height = 576 * factor;
   }
#endif
   info->geometry.aspect_ratio = told_shape = picture_shape();
   info->timing.fps = frame_rate();
   info->timing.sample_rate = AUDIO_RATE;
}

unsigned retro_get_region (void)
{
   m64p_system_type region = rom_country_code_to_system_type(ROM_HEADER.destination_code);
   return ((region == SYSTEM_PAL) ? RETRO_REGION_PAL : RETRO_REGION_NTSC);
}


#ifdef HAVE_PARALLEL
static void context_reset(void)
{
   reinit_gfx_plugin();
}

static void context_destroy(void)
{
   deinit_gfx_plugin();
}
#endif

static bool retro_init_vulkan(void)
{
#if defined(HAVE_PARALLEL)
   hw_render.context_type    = RETRO_HW_CONTEXT_VULKAN;
   hw_render.version_major   = VK_MAKE_VERSION(1, 0, 12);
   hw_render.context_reset   = context_reset;
   hw_render.context_destroy = context_destroy;

   if (!environ_cb(RETRO_ENVIRONMENT_SET_HW_RENDER, &hw_render))
   {
      if (log_cb)
         log_cb(RETRO_LOG_ERROR, "mupen64plus: libretro frontend doesn't have Vulkan support.\n");
      show_warning("ParaLLEish needs Vulkan. Set Drivers > Video to vulkan.");
      return false;
   }

   /* Offer negotiation v2 when the frontend supports it: the 2024 Vulkan
    * backend enables Vulkan 1.2/1.3 device features only on that path. */
   {
      struct retro_hw_render_context_negotiation_interface support;
      support.interface_type = RETRO_HW_RENDER_CONTEXT_NEGOTIATION_INTERFACE_VULKAN;
      support.interface_version = 0;
      if (!environ_cb(RETRO_ENVIRONMENT_GET_HW_RENDER_CONTEXT_NEGOTIATION_INTERFACE_SUPPORT, &support))
         support.interface_version = 1;
      hw_context_negotiation.interface_version =
            support.interface_version >= RETRO_HW_RENDER_CONTEXT_NEGOTIATION_INTERFACE_VULKAN_VERSION
            ? RETRO_HW_RENDER_CONTEXT_NEGOTIATION_INTERFACE_VULKAN_VERSION : 1;
   }
   hw_context_negotiation.interface_type = RETRO_HW_RENDER_CONTEXT_NEGOTIATION_INTERFACE_VULKAN;
   hw_context_negotiation.get_application_info = parallel_get_application_info;
   hw_context_negotiation.create_device = parallel_create_device;
   hw_context_negotiation.destroy_device = NULL;
   hw_context_negotiation.create_instance = parallel_create_instance;
   hw_context_negotiation.create_device2 = parallel_create_device2;
   if (!environ_cb(RETRO_ENVIRONMENT_SET_HW_RENDER_CONTEXT_NEGOTIATION_INTERFACE, &hw_context_negotiation))
   {
      if (log_cb)
         log_cb(RETRO_LOG_ERROR, "mupen64plus: libretro frontend doesn't have context negotiation support.\n");
   }

   return true;
#else
   return false;
#endif
}

void retro_init(void)
{
   unsigned colorMode = RETRO_PIXEL_FORMAT_XRGB8888;
   uint64_t serialization_quirks = RETRO_SERIALIZATION_QUIRK_MUST_INITIALIZE;

   screen_pitch = 0;

   log_cb = frontend_log(environ_cb);
   log_cb(RETRO_LOG_INFO, "ParaLLEish: Vulkan paraLLEl-RDP core.\n");

   if (environ_cb(RETRO_ENVIRONMENT_GET_PERF_INTERFACE, &perf_cb))
      perf_get_cpu_features_cb = perf_cb.get_cpu_features;
   else
      perf_get_cpu_features_cb = NULL;

   environ_cb(RETRO_ENVIRONMENT_SET_PIXEL_FORMAT, &colorMode);
   environ_cb(RETRO_ENVIRONMENT_GET_RUMBLE_INTERFACE, &rumble);

   environ_cb(RETRO_ENVIRONMENT_SET_SERIALIZATION_QUIRKS, &serialization_quirks);
   initializing = true;

#ifndef NO_LIBCO
   main_thread = co_active();
   game_thread = create_game_thread();
#endif

}

void retro_deinit(void)
{
   mupen_main_stop();
   mupen_main_exit();

#ifndef NO_LIBCO
   co_delete(game_thread);
#endif

   deinit_audio_libretro();
   audio_record_close();

   if (perf_cb.perf_log)
      perf_cb.perf_log();

   vulkan_inited     = false;
}


static void log_core_options_line(void *ctx, const char *line)
{
   (void)ctx;
   if (log_cb)
      log_cb(RETRO_LOG_INFO, "%s\n", line);
}

/* Logs the option set at content load and again whenever it changes, so a
 * run's record shows what the core ran with (tools/regression/option_profiles.py). */
static void report_core_options(bool startup)
{
   static char last[8192];
   static char snapshot[8192];
   if (!environ_cb)
      return;
   if (!core_options_snapshot(core_option_definitions, environ_cb, snapshot, sizeof(snapshot)))
   {
      if (log_cb)
         log_cb(RETRO_LOG_WARN, "Core options: the option report does not fit its buffer.\n");
      return;
   }
   if (!startup && !strcmp(snapshot, last))
      return;
   core_options_emit(snapshot, startup ? "load" : "change", log_core_options_line, NULL);
   memcpy(last, snapshot, sizeof(last));
}

void pak_choice_plug(unsigned port, int pak)
{
   /* If controller struct is not initialised yet, set pad_pak_types instead
    * which will be looked at when initialising the controllers. */
   if (!controller[port].control)
   {
      pad_pak_types[port] = pak;
      return;
   }
   /* A Rumble Pak's motor stops when the pak is pulled out. */
   if (controller[port].control->Plugin == PLUGIN_RAW && pak != PLUGIN_RAW)
      input_set_motor(port, false);
   controller[port].control->Plugin = pak;
}

/* Shows a warning on screen for eight seconds. RetroArch's plain text display
 * fits 62 characters. */
static void show_warning(const char *text)
{
   struct retro_message_ext message = { 0 };

   message.msg      = text;
   message.duration = 8000;
   message.priority = 1;
   message.level    = RETRO_LOG_WARN;
   message.target   = RETRO_MESSAGE_TARGET_OSD;
   message.type     = RETRO_MESSAGE_TYPE_NOTIFICATION;
   message.progress = -1;
   if (!environ_cb(RETRO_ENVIRONMENT_SET_MESSAGE_EXT, &message))
   {
      struct retro_message plain = { text, 480 };
      environ_cb(RETRO_ENVIRONMENT_SET_MESSAGE, &plain);
   }
}

bool pak_choice_holds_saves(unsigned port)
{
   return mempak_has_notes(saved_memory.mempack[port]) != 0;
}

void pak_choice_log(unsigned port, int pak, const char *reason)
{
   if (log_cb)
      log_cb(RETRO_LOG_INFO, "Controller %u, Automatic: %s, %s.\n", port + 1,
            pak == PLUGIN_MEMPAK ? "Memory Pak" : pak == PLUGIN_RAW ? "Rumble Pak" : "no pak", reason);
}

void pak_choice_warn(const char *text)
{
   show_warning(text);
}

void update_variables(bool startup)
{
   struct retro_variable var;
   unsigned port;

#if defined(HAVE_PARALLEL)
   var.key = "parallel-n64-parallel-rdp-overscan";
   var.value = NULL;
   if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value)
	   parallel_set_overscan_crop(strtol(var.value, NULL, 0));
   else
	   parallel_set_overscan_crop(0);

   var.key = "parallel-n64-parallel-rdp-divot-filter";
   var.value = NULL;
   if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value)
	   parallel_set_divot_filter(!strcmp(var.value, "enabled"));
   else
	   parallel_set_divot_filter(true);

   var.key = "parallel-n64-parallel-rdp-gamma-dither";
   var.value = NULL;
   if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value)
	   parallel_set_gamma_dither(!strcmp(var.value, "enabled"));
   else
	   parallel_set_gamma_dither(true);

   var.key = "parallel-n64-parallel-rdp-vi-aa";
   var.value = NULL;
   if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value)
	   parallel_set_vi_aa(!strcmp(var.value, "enabled"));
   else
	   parallel_set_vi_aa(true);

   var.key = "parallel-n64-parallel-rdp-vi-bilinear";
   var.value = NULL;
   if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value)
	   parallel_set_vi_scale(!strcmp(var.value, "enabled"));
   else
	   parallel_set_vi_scale(true);

   var.key = "parallel-n64-parallel-rdp-dither-filter";
   var.value = NULL;
   if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value)
	   parallel_set_dither_filter(!strcmp(var.value, "enabled"));
   else
	   parallel_set_dither_filter(true);

   var.key = "parallel-n64-parallel-rdp-upscaling";
   var.value = NULL;
   if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value)
       parallel_set_upscaling(strtol(var.value, NULL, 0)); /* "auto" reads as 0 */
   else
       parallel_set_upscaling(0);

   var.key = "parallel-n64-parallel-rdp-downscaling";
   var.value = NULL;
   if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value)
   {
       if (!strcmp(var.value, "disable"))
           parallel_set_downscaling_steps(0);
       else if (!strcmp(var.value, "1/2"))
           parallel_set_downscaling_steps(1);
       else if (!strcmp(var.value, "1/4"))
           parallel_set_downscaling_steps(2);
       else if (!strcmp(var.value, "1/8"))
           parallel_set_downscaling_steps(3);
   }
   else
       parallel_set_downscaling_steps(0);

   var.key = "parallel-n64-parallel-rdp-native-texture-lod";
   var.value = NULL;
   if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value)
       parallel_set_native_texture_lod(!strcmp(var.value, "enabled"));
   else
       parallel_set_native_texture_lod(true);

   var.key = "parallel-n64-parallel-rdp-native-tex-rect";
   var.value = NULL;
   if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value)
       parallel_set_native_tex_rect(!strcmp(var.value, "enabled"));
   else
       parallel_set_native_tex_rect(true);

   var.key = "parallel-n64-parallel-rdp-hirestex";
   var.value = NULL;
   if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value)
       parallel_set_hires_textures(!strcmp(var.value, "enabled"));
   else
       parallel_set_hires_textures(true);

   var.key = "parallel-n64-parallel-rdp-hirestex-memory";
   var.value = NULL;
   if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value)
   {
       unsigned mb = 0;
       if (!strcmp(var.value, "512 MB")) mb = 512;
       else if (!strcmp(var.value, "1 GB")) mb = 1024;
       else if (!strcmp(var.value, "2 GB")) mb = 2048;
       else if (!strcmp(var.value, "4 GB")) mb = 4096;
       else if (!strcmp(var.value, "8 GB")) mb = 8192;
       parallel_set_hires_memory(mb);
   }
   else
       parallel_set_hires_memory(0);

   var.key = "parallel-n64-parallel-rdp-hirestex-dump";
   var.value = NULL;
   parallel_set_hires_dump(environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value
         && !strcmp(var.value, "enabled"));

   var.key = "parallel-n64-parallel-rdp-commands";
   var.value = NULL;
   parallel_set_commands_on_emulation_thread(environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value
         && !strcmp(var.value, "emulation"));

   var.key = "parallel-n64-parallel-rdp-hirestex-filter";
   var.value = NULL;
   if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value)
   {
       if (!strcmp(var.value, "nearest"))
           parallel_set_hires_filter(0);
       else if (!strcmp(var.value, "linear"))
           parallel_set_hires_filter(1);
       else
           parallel_set_hires_filter(2);
   }
   else
       parallel_set_hires_filter(2);

   {
      const char *system_dir = ".";
      if (!environ_cb(RETRO_ENVIRONMENT_GET_SYSTEM_DIRECTORY, &system_dir) || !system_dir)
         system_dir = ".";
      parallel_set_hires_cache_path(system_dir);
   }
#endif

   var.key   = "parallel-n64-screensize";
   var.value = NULL;

   if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value)
   {
      if (
            sscanf(var.value ? var.value : "640x480", "%dx%d", &screen_width, &screen_height) != 2)
      {
         screen_width = 640;
         screen_height = 480;
      }
   }
   else
   {
      screen_width  = 640;
      screen_height = 480;
   }

   if (startup)
   {
      var.key = "parallel-n64-audio-buffer-size";
      var.value = NULL;

      if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value)
         audio_buffer_size = atoi(var.value);
   }

   /* paraLLEl-RDP takes RDP command lists, so the LLE RSPs run graphics
    * tasks themselves; there is no HLE audio code in the audio plugin. */
   CFG_HLE_GFX = 0;
   CFG_HLE_AUD = 0;

   /* Frontend output only: what the frontend hears while no AI buffer plays. */
   var.key = "parallel-n64-audio-idle";
   var.value = NULL;
   if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value)
      audio_idle_set_mode(!strcmp(var.value, "off") ? AUDIO_IDLE_OFF
            : !strcmp(var.value, "silence") ? AUDIO_IDLE_SILENCE : AUDIO_IDLE_HOLD);
   else
      audio_idle_set_mode(AUDIO_IDLE_HOLD);

   var.key = "parallel-n64-astick-deadzone";
   var.value = NULL;

   if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value)
      astick_deadzone = (int)(atoi(var.value) * 0.01f * 0x8000);

   var.key = "parallel-n64-astick-snap-angle-active";
   var.value = NULL;

   if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value)
   {
      if (!strcmp(var.value, "enabled"))
         astick_snap_active = 1;
      else if (!strcmp(var.value, "disabled"))
         astick_snap_active = 0;
   }

   var.key = "parallel-n64-astick-snap-max-angle";
   var.value = NULL;

   if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value)
   {
      astick_snap_max_angle = (int)(atoi(var.value));
   }

   var.key = "parallel-n64-astick-snap-min-displacement-percent";
   var.value = NULL;

   if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value)
   {
      astick_snap_min_displacement_percent = (int)(atoi(var.value));
   }

   var.key = "parallel-n64-astick-sensitivity";
   var.value = NULL;

   if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value)
      astick_sensitivity = atoi(var.value);

   var.key = "parallel-n64-alt-map";
   var.value = NULL;

   if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value && startup)
   {
      if (!strcmp(var.value, "disabled"))
         alternate_mapping = false;
      else if (!strcmp(var.value, "enabled"))
         alternate_mapping = true;
   }


   for (port = 0; port < 4; ++port)
   {
      char key[] = "parallel-n64-pak1";
      key[sizeof(key) - 2] += port;
      var.key = key;
      var.value = NULL;
      if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value)
      {
         /* A GB cartridge brings its Transfer Pak, which takes the slot of port 1. */
         pak_choice_option(port, port == 0 && gb_cartridge()->rom ? "transfer" : var.value, !first_time);
      }
   }

   report_core_options(startup);
}

static void format_saved_memory(void)
{
   format_sram(saved_memory.sram);
   format_eeprom(saved_memory.eeprom, sizeof(saved_memory.eeprom));
   format_flashram(saved_memory.flashram);
   format_mempak(saved_memory.mempack[0]);
   format_mempak(saved_memory.mempack[1]);
   format_mempak(saved_memory.mempack[2]);
   format_mempak(saved_memory.mempack[3]);
   format_disk(saved_memory.disk);
}

/* A savestate whose accurate-timing setting is not the running one. */
static void report_savestate_warning(const char *log, const char *player)
{
   if (log_cb)
      log_cb(RETRO_LOG_WARN, "%s\n", log);
   if (player)
      show_warning(player);
}

/* Device time and RSP timing, read once at content load: the accurate-timing
 * core option and the development switches; see main/device_time.h.
 * Pipeline stall timing comes with the time slice; PARALLEL_N64_RSP_STALLS=0
 * keeps one clock per instruction, for comparing the two. PI device time,
 * which the option turns on, forces both on. Returns nonzero when the option
 * asks for the CPU cost model. */
static int apply_machine_time_switches(void)
{
   struct retro_variable option = { "parallel-n64-accurate-timing", NULL };
   const char *device_time = getenv("PARALLEL_N64_DEVICE_TIME");
   struct device_time_switches sw;
   int full_speed_rdp_time;

   if (!environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &option))
      option.value = NULL;
   sw = accurate_timing_switches(accurate_timing_enabled(option.value), device_time,
         getenv("PARALLEL_N64_RSP_TIMESLICE"), getenv("PARALLEL_N64_RSP_STALLS"));
   machine_time_apply(&g_dev, &sw);
   title_code_select(!g_dev.sp.timeslice && !g_dev.dp.device_time);
   full_speed_rdp_time = machine_time_full_speed(&g_dev, ROM_PARAMS.full_speed_rdp_time);
   g_dev.vi.present_at_field_end = getenv("PARALLEL_N64_PRESENT_AT_FIELD_END") != NULL;
   savestate_warning = report_savestate_warning;
   if (!log_cb)
      return sw.cpu_time;
   if (full_speed_rdp_time)
      log_cb(RETRO_LOG_INFO, "Drawing takes time at full speed: this title needs it.\n");
   /* The option's line names everything it resolved to; the development
    * switch's line keeps its meaning (members the variable named). */
   if (sw.accurate)
      log_cb(RETRO_LOG_INFO, "Accurate timing (core option): members 0x%x, RSP time slice %s, stalls %s.\n",
            sw.members, sw.timeslice ? "on" : "off", sw.stalls ? "on" : "off");
   if (device_time_members(device_time))
      log_cb(RETRO_LOG_INFO, "Device time (development switch): members 0x%x.\n",
            device_time_members(device_time));
   if (sw.pi_refused)
      log_cb(RETRO_LOG_WARN, "Device time: pi implies RSP time slice and stalls; refusing "
            "PARALLEL_N64_RSP_TIMESLICE or PARALLEL_N64_RSP_STALLS off, both stay enabled.\n");
   else if (sw.pi_implied)
      log_cb(RETRO_LOG_INFO, "Device time: pi implies RSP time slice and stalls; enabled.\n");
   return sw.cpu_time;
}

/* The CPU cost model, on with the accurate-timing option or its own
 * development switch, read once at content load; see
 * r4300/cpu_time_model.h for the setting's syntax. The log line states every
 * parameter value the run uses. PARALLEL_N64_CPU_BUS=0 leaves the waits for
 * the RDRAM bus out (ri/rdram_bus.h). A setting that cannot be read leaves the
 * switch off and says so: a run then never uses values other than the ones
 * it logged. */
static void apply_cpu_time_switch(int option)
{
   const char *bus = getenv("PARALLEL_N64_CPU_BUS");
   const char *variable = getenv("PARALLEL_N64_CPU_TIME");
   const char *setting = cpu_time_resolve(variable, option);
   const char *source = setting == variable ? "CPU time (development switch)" : "Accurate timing (core option): CPU time";
   char text[1024];

   rdram_bus_wanted = !bus || strcmp(bus, "0") != 0;
   if (!cpu_time_configure(setting, text, sizeof(text)))
   {
      if (log_cb)
         log_cb(RETRO_LOG_ERROR, "%s: %s; the switch stays off.\n", source, text);
      return;
   }
   if (!cpu_time_settings.requested || !log_cb)
      return;
   cpu_time_describe(text, sizeof(text));
   log_cb(RETRO_LOG_INFO, "%s: model on, parameters %08x: %s.\n",
         source, (unsigned)cpu_time_parameter_digest(), text);
}

/* The largest image anything can address: the cartridge's PI domain. */
#define MAX_IMAGE_SIZE 0x0FC00000

/* The core's own copy of an image; the frontend's is gone after the load. */
static bool copy_image(uint8_t **data, uint32_t *size, const struct retro_game_info *image)
{
   uint8_t *copy;
   if (!image->data || image->size == 0 || image->size > MAX_IMAGE_SIZE)
      return false;
   copy = malloc(image->size);
   if (!copy)
      return false;
   memcpy(copy, image->data, image->size);
   free(*data);
   *data = copy;
   *size = (uint32_t)image->size;
   return true;
}

bool retro_load_game(const struct retro_game_info *game)
{
   bool copied;

   if (!game || !game->data)
      return false;

#ifdef HAVE_PARALLEL
   if (is_second_instance(environ_cb))
   {
      if (log_cb)
         log_cb(RETRO_LOG_WARN, "This is a second copy of the core beside the one on screen (Run-Ahead in "
               "Second Instance Mode). The frontend has one Vulkan renderer, so the copy does not start.\n");
      return false;
   }
#endif

   format_saved_memory();

   update_variables(true);

   deinit_audio_libretro();
   init_audio_libretro(audio_buffer_size);
   initializing = true;
   audio_record_open(game->path, retro_get_system_directory(), AUDIO_RATE);

   if (!retro_init_vulkan())
      return false;
   vulkan_inited = true;

   if (is_cartridge_rom(game->data, game->size))
      copied = copy_image(&cart_data, &cart_size, game);
   else
      copied = copy_image(&disk_data, &disk_size, game);
   if (!copied)
   {
      free(disk_data);
      disk_data = NULL;
      return false;
   }

   stop      = false;
   /* Finish ROM load before doing anything funny,
    * so we can return failure if needed. */
#ifdef NO_LIBCO
    emu_step_load_data();
#else
   if (game_thread_used)
   {
      co_delete(game_thread);
      game_thread = create_game_thread();
   }
   game_thread_used = true;
   co_switch(game_thread);
#endif

   if (stop)
      return false;

   first_context_reset = true;
   core_settings_set_defaults();
   core_settings_autoselect_rsp_plugin();
   apply_cpu_time_switch(apply_machine_time_switches());
   {
      /* The guard lets the CPU run one SyncFull ahead of the GPU. The time
       * slice needs it. Without the slice SyncFull waits for the renderer,
       * unless PARALLEL_N64_RDRAM_GUARD=1 (development) turns the guard on. */
      const bool on = rdram_guard_for_session(g_dev.sp.timeslice, getenv("PARALLEL_N64_RDRAM_GUARD"));

      rdram_guard_set_inside_tasks(g_dev.sp.timeslice);
      rdram_guard_set_enabled(on);
      if (log_cb)
         log_cb(RETRO_LOG_INFO, "RDRAM guard%s: %s.\n",
               on && !g_dev.sp.timeslice ? " (development switch)" : "",
               on ? "on, the CPU runs up to one SyncFull ahead of the renderer" : "off, SyncFull waits for the renderer");
   }
   memset(&rsp_slice_stats, 0, sizeof(rsp_slice_stats));
   attach_renderer_state(true);
   {
      /* Not the 64DD disk: 70 MB is too much to compare in every frame. */
      const struct save_region saves[] = {
         { &saved_memory, sizeof(saved_memory) - sizeof(saved_memory.disk) },
         { gb_save, sizeof(gb_save) },
         { &save_writes, sizeof(save_writes) },
      };
      ahead_saves_start(saves, sizeof(saves) / sizeof(*saves));
   }
   content_loaded = true;

   return true;
}

bool retro_load_game_special(unsigned game_type, const struct retro_game_info *info, size_t num_info)
{
   if (game_type == SUBSYSTEM_CART_DISK)
   {
      if (num_info < 2 || !copy_image(&disk_data, &disk_size, &info[1]))
         return false;

      return retro_load_game(&info[0]);
   }
   if (game_type == SUBSYSTEM_CART_GB)
   {
      if (num_info < 2 || !insert_gb_cartridge(&info[1]))
         return false;
      if (retro_load_game(&info[0]))
         return true;
      remove_gb_cartridge();
   }

   return false;
}

void retro_unload_game(void)
{
    stop = 1;
    first_time = 1;

#ifdef NO_LIBCO
    EmuThreadStep();
#else
    co_switch(game_thread);
#endif

    close_images();
    remove_gb_cartridge();
    ahead_saves_start(NULL, 0);
    emu_initialized = false;
    content_loaded = false;
    if (rdram_guard_enabled() && log_cb)
    {
       /* One line per session, so a run can show how often the guard waited. */
       struct rdram_guard_stats stats;
       rdram_guard_get_stats(&stats);
       log_cb(RETRO_LOG_INFO, "RDRAM guard: %llu marks, %llu drains, %llu epoch waits, %llu retires, "
             "%llu checked CPU accesses, %llu checked DMA accesses.\n",
             (unsigned long long)stats.marks, (unsigned long long)stats.drains,
             (unsigned long long)stats.epoch_waits, (unsigned long long)stats.retires,
             (unsigned long long)stats.cpu_checks, (unsigned long long)stats.dma_checks);
       log_cb(RETRO_LOG_INFO, "RDRAM guard waits: %llu input write, %llu output write, %llu output read, "
             "%llu epoch limit, %llu frontend, %llu other.\n",
             (unsigned long long)stats.waits[RDRAM_GUARD_CAUSE_INPUT_WRITE],
             (unsigned long long)stats.waits[RDRAM_GUARD_CAUSE_OUTPUT_WRITE],
             (unsigned long long)stats.waits[RDRAM_GUARD_CAUSE_OUTPUT_READ],
             (unsigned long long)stats.waits[RDRAM_GUARD_CAUSE_EPOCH_LIMIT],
             (unsigned long long)stats.waits[RDRAM_GUARD_CAUSE_FRONTEND],
             (unsigned long long)stats.waits[RDRAM_GUARD_CAUSE_OTHER]);
    }
    if (g_dev.sp.timeslice && log_cb)
       log_cb(RETRO_LOG_INFO, "RSP slice: %llu wakes, %llu syncs, %llu idle batches skipping %llu wakes "
             "and issuing %llu instructions ahead.\n",
             (unsigned long long)rsp_slice_stats.wakes, (unsigned long long)rsp_slice_stats.syncs,
             (unsigned long long)rsp_slice_stats.idle_batches, (unsigned long long)rsp_slice_stats.idle_skipped,
             (unsigned long long)rsp_slice_stats.idle_issued);
    /* Always, so a session with no yield loop (0) is told apart from a core
     * or a log without the line. */
    if (log_cb)
       log_cb(RETRO_LOG_INFO, "Idle yield: entered %llu loops, skipped %llu turns (skip %s; %llu turns traced, "
             "%llu qualified, %llu skips, %llu Count).\n",
             (unsigned long long)idle_yield_stats.entries, (unsigned long long)idle_yield_stats.turns,
             idle_yield_enabled ? "on" : "off",
             (unsigned long long)idle_yield_stats.probes, (unsigned long long)idle_yield_stats.qualified,
             (unsigned long long)idle_yield_stats.skips, (unsigned long long)idle_yield_stats.count);
    /* Tells a game that recognised its save from one that formatted it again. */
    if (log_cb)
       log_cb(RETRO_LOG_INFO, "Save writes: EEPROM %u, SRAM %u, FlashRAM %u, Controller Paks %u %u %u %u.\n",
             save_writes.eeprom, save_writes.sram, save_writes.flashram,
             save_writes.paks[0], save_writes.paks[1], save_writes.paks[2], save_writes.paks[3]);
    /* What tools/sweep/check_pictures.py reads to find a game that has stopped. */
    if (log_cb)
       log_cb(RETRO_LOG_INFO, "Pictures: %u new in %u fields, the last at field %u; at most %u fields between two.\n",
             vi_pictures.count, vi_pictures.fields, vi_pictures.last, vi_pictures.longest);
    /* Always, for the same reason; see struct guest_fault_stats. */
    if (log_cb)
       log_cb(guest_faults.fpu + guest_faults.address_error + guest_faults.reserved_instruction ? RETRO_LOG_WARN : RETRO_LOG_INFO,
             "Guest faults: FPU %llu (unimplemented %llu, invalid %llu, divide by zero %llu, overflow %llu, "
             "underflow %llu, inexact %llu), address error %llu, reserved instruction %llu; first at PC %08x, FCR31 %08x.\n",
             (unsigned long long)guest_faults.fpu,
             (unsigned long long)guest_faults.fpu_cause[5], (unsigned long long)guest_faults.fpu_cause[4],
             (unsigned long long)guest_faults.fpu_cause[3], (unsigned long long)guest_faults.fpu_cause[2],
             (unsigned long long)guest_faults.fpu_cause[1], (unsigned long long)guest_faults.fpu_cause[0],
             (unsigned long long)guest_faults.address_error, (unsigned long long)guest_faults.reserved_instruction,
             guest_faults.first_pc, guest_faults.first_fcr31);
#ifdef RDRAM_GUARD_TRAP
    rdram_guard_trap_report();
#endif
    rdram_guard_set_enabled(0);
    attach_renderer_state(false);
}

/* Set once retro_get_memory_data has handed out RDRAM (achievements, cheat
 * search, network memory commands). Without the pointer the frontend sees
 * RDRAM only through retro_serialize, which completes outstanding RDP work
 * itself, so there is nothing to drain for at the frame boundary.
 *
 * Writes through the pointer report nothing, so the cached interpreter and
 * the block JIT with its source check off (bjit_config.verify) cannot see
 * them. The contract: such writes are data. A frontend that
 * changes code through the pointer must then call retro_cheat_reset,
 * retro_cheat_set, retro_unserialize or retro_reset before the next
 * retro_run; each drops all decoded code (r4300_frontend_wrote_rdram, a
 * savestate load, a hard reset). Cheat codes given to retro_cheat_set are
 * written by the core itself, which reports them. RetroArch's own
 * ("RetroArch" handler) cheats and WRITE_CORE_MEMORY write after a
 * retro_run with no call to the core, so a code patch made that way is not
 * seen until one of those calls. */
static bool frontend_has_rdram;

/* Only with a mouse plugged in: asking for input here is earlier in the frame
 * than the game does, which would cost every other device latency. */
static void collect_mouse_motion(void)
{
   if (!input_has_mouse())
      return;
   poll_cb();
   input_collect_mouse_motion();
}

void retro_run (void)
{
   static bool updated = false;

   if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE_UPDATE, &updated) && updated)
   {
      update_variables(false);
      if (picture_shape() != told_shape)
      {
         struct retro_system_av_info info;

         retro_get_system_av_info(&info);
         environ_cb(RETRO_ENVIRONMENT_SET_GEOMETRY, &info.geometry);
      }
   }

   collect_mouse_motion();

   FAKE_SDL_TICKS += 16;

   do
   {
#if defined(HAVE_PARALLEL)
      parallel_begin_frame();
#endif

      if (first_time)
      {
         first_time = 0;
         emu_step_initialize();
         /* Apply options after the core has initialized. */
         update_variables(false);
         pak_choice_start();
#ifdef NO_LIBCO
         EmuThreadInit();
#endif
      }

#ifdef NO_LIBCO
      EmuThreadStep();
#else
      co_switch(game_thread);
#endif

   } while (emu_step_render());
#ifdef HAVE_PARALLEL
   explain_missing_picture();
#endif

   /* The sound of this frame, or its idle time. */
   {
      const int ai_busy = (g_dev.ai.regs[AI_STATUS_REG] & UINT32_C(0x40000000)) != 0;
      ai_hand_over_played(&g_dev.ai);
      audio_record('F', ai_busy, 0, NULL, 0);
   }

   /* A frontend holding the RDRAM pointer may read or write it between
    * frames without passing the RDRAM guard; complete the outstanding RDP
    * commands before handing control back. */
   if (frontend_has_rdram)
      rdram_guard_before_frontend();
}

void retro_reset (void)
{
    pak_choice_start();
    CoreDoCommand(M64CMD_RESET, 1, (void*)0);
}

void *retro_get_memory_data(unsigned type)
{
   switch (type)
   {
   case RETRO_MEMORY_SYSTEM_RAM:
      /* The frontend may use the pointer before the next retro_run. */
      if (!frontend_has_rdram)
         rdram_guard_before_frontend();
      frontend_has_rdram = true;
      return g_rdram;
   case RETRO_MEMORY_SAVE_RAM:   return &saved_memory;
   case MEMORY_GB_SAVE_RAM:      return gb_cart_save_size(gb_cartridge()) ? gb_save : NULL;
   }

   return NULL;
}

size_t retro_get_memory_size(unsigned type)
{
   switch (type)
   {
   case RETRO_MEMORY_SYSTEM_RAM:
      return RDRAM_MAX_SIZE;

   case RETRO_MEMORY_SAVE_RAM:
      if (type != RETRO_MEMORY_SAVE_RAM)
            return 0;

      if (g_dd_disk)
            return sizeof(saved_memory);

      return sizeof(saved_memory)-sizeof(saved_memory.disk);

   case MEMORY_GB_SAVE_RAM:
      return gb_cart_save_size(gb_cartridge());
   }

   return 0;
}

/* The size is a function of the configuration alone (the renderer attached,
 * the RDRAM size; the event queue section is fixed), so it is answered from
 * content load on, before the first frame: RetroArch sizes its rewind buffer
 * then. Saving and loading wait for the first frame (`initializing`): until
 * then the device is not powered on and the CPU has no PC, and a load would
 * be overwritten when emulation starts. */
size_t retro_serialize_size (void)
{
    if (!content_loaded)
       return 0;

    return savestates_get_m64p_size();
}

#ifndef RETRO_ENVIRONMENT_GET_SAVESTATE_CONTEXT
/* Not in the bundled libretro.h yet. */
#define RETRO_ENVIRONMENT_GET_SAVESTATE_CONTEXT (72 | RETRO_ENVIRONMENT_EXPERIMENTAL)
#endif

/* Whether the frontend saves and loads this state on its own, to run frames
 * again, and not for the player. */
static bool state_for_going_back(void)
{
    enum { RUNAHEAD_SAME_INSTANCE = 1, ROLLBACK_NETPLAY = 3, FAST_SAVESTATES = 4 };
    int context = 0, enabled = 0;

    if (environ_cb(RETRO_ENVIRONMENT_GET_SAVESTATE_CONTEXT, &context))
       return context >= RUNAHEAD_SAME_INSTANCE && context <= ROLLBACK_NETPLAY;
    /* Frontends from before that call. */
    return environ_cb(RETRO_ENVIRONMENT_GET_AUDIO_VIDEO_ENABLE, &enabled) && (enabled & FAST_SAVESTATES);
}

bool retro_serialize(void *data, size_t size)
{
    size_t required_size;

    if (initializing)
       return false;

    {
       int saved;
#if defined(HAVE_PARALLEL)
       uint64_t started = parallel_save_timing_now_us();
#endif
       unsigned port;
       required_size = savestates_get_m64p_size();
       if (required_size == 0 || size < required_size)
          return false;
       for (port = 0; port < GAME_CONTROLLERS_COUNT; ++port)
          game_controller_look(&g_dev.si.pif.controllers[port]);

       saved = savestates_save_m64p(data, size);
       if (saved && state_for_going_back())
          ahead_saves_keep(master_clock_now());
#if defined(HAVE_PARALLEL)
       parallel_save_timing_note(PARALLEL_SAVE_TIMING_SAVE_CALL, started);
#endif
       return saved != 0;
    }
}

bool retro_unserialize(const void * data, size_t size)
{
    if (initializing)
       return false;

#if defined(HAVE_PARALLEL)
    {
       uint64_t started = parallel_save_timing_now_us();
       int loaded = savestates_load_m64p(data, size);
       parallel_save_timing_note(PARALLEL_SAVE_TIMING_LOAD_CALL, started);
       if (!loaded)
          return false;
    }
#else
    if (!savestates_load_m64p(data, size))
       return false;
#endif
    if (state_for_going_back())
       ahead_saves_back(master_clock_now());
    audio_state_loaded_libretro();
    audio_record('L', 0, 0, NULL, 0);
    pak_choice_state_loaded(g_dev.si.pif.controllers);
    {
        /* The frontend keeps a motor running until told otherwise. Run-Ahead
         * loads a state in every frame, so a motor that goes on is left alone. */
        unsigned port;
        for (port = 0; port < GAME_CONTROLLERS_COUNT; port++)
            input_motor_loaded(port, g_dev.si.pif.controllers[port].rumblepak.motor != 0);
        return true;
    }
}

/* Lylat Wars multiplayer needs controllers that can be detached. */
void retro_set_controller_port_device(unsigned in_port, unsigned device)
{
   if (in_port < 4)
      inputSetPresent(in_port, device == RETRO_DEVICE_NONE ? 0 : device == RETRO_DEVICE_MOUSE ? 2 : 1);
}

/* Stubs */
unsigned retro_api_version(void) { return RETRO_API_VERSION; }

void retro_cheat_reset(void)
{
	cheat_delete_all();
	if (!initializing)
		r4300_frontend_wrote_rdram();
}

void retro_cheat_set(unsigned index, bool enabled, const char* codeLine)
{
	char name[32];

	if (!codeLine)
		return;
	snprintf(name, sizeof(name), "cheat_%u", index);
	cheat_add_text(name, codeLine);
	cheat_set_enabled(name, enabled);
	if (!initializing)
		r4300_frontend_wrote_rdram();
}

int retro_stop_stepping(void)
{
#ifdef NO_LIBCO
    return stop_stepping;
#else
    return false;
#endif
}

int retro_return(bool just_flipping)
{
   if (stop)
      return 0;

#ifdef NO_LIBCO
   if (just_flipping)
   {
      /* HACK: in case the VI comes before the render? is that possible?
       * remove this when we totally remove libco */
      flip_only = 1;
      emu_step_render();
      flip_only = 0;
   }
   else
      flip_only = just_flipping;

   stop_stepping = true;
#else
   flip_only = just_flipping;
   co_switch(main_thread);
#endif

   return 0;
}

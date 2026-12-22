#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <libretro.h>
#ifndef NO_LIBCO
#include <libco.h>
#endif

#include "api/m64p_frontend.h"
#include "plugin/plugin.h"
#include "api/m64p_types.h"
#include "r4300/r4300.h"
#include "r4300/r4300_core.h"
#include "r4300/idle_yield.h"
#include "r4300/cpu_time_model.h"
#include "memory/memory.h"
#include "main/main.h"
#include "main/device.h"
#include "main/device_time.h"
#include "main/machine_time.h"
#include "main/cheat.h"
#include "main/version.h"
#include "main/savestates.h"
#include "main/rom.h"
#include "dd/dd_disk.h"
#include "pi/pi_controller.h"
#include "ri/rdram_guard.h"
#include "si/pif.h"
#include "libretro_memory.h"
#include "core_options_log.h"

/* Cxd4 RSP */
#include "../mupen64plus-rsp-cxd4/config.h"
#include "plugin/audio_libretro/audio_plugin.h"

#ifndef PRESCALE_WIDTH
#define PRESCALE_WIDTH  640
#endif

#ifndef PRESCALE_HEIGHT
#define PRESCALE_HEIGHT 625
#endif

#if defined(NO_LIBCO) && defined(DYNAREC)
#error cannot currently use dynarecs without libco
#endif

/* forward declarations */
int InitGfx(void);

#if defined(HAVE_PARALLEL)
#include "../mupen64plus-video-paraLLEl/parallel.h"

/* The renderer defines the PRVI payload that the savestate code frames. */
typedef char parallel_vi_state_size_matches[(PARALLEL_VI_STATE_SIZE == SAVESTATE_VI_PAYLOAD) ? 1 : -1];
typedef char parallel_dp_ingest_size_matches[(PARALLEL_DP_INGEST_STATE_SIZE == SAVESTATE_DP_INGEST_PAYLOAD) ? 1 : -1];

#ifndef RETRO_ENVIRONMENT_GET_HW_RENDER_CONTEXT_NEGOTIATION_INTERFACE_SUPPORT
/* Not in the bundled libretro.h yet. */
#define RETRO_ENVIRONMENT_GET_HW_RENDER_CONTEXT_NEGOTIATION_INTERFACE_SUPPORT (73 | RETRO_ENVIRONMENT_EXPERIMENTAL)
#endif

static struct retro_hw_render_callback hw_render;
static struct retro_hw_render_context_negotiation_interface_vulkan hw_context_negotiation;
static const struct retro_hw_render_interface_vulkan *vulkan;
#endif

#define ISHEXDEC ((codeLine[cursor]>='0') && (codeLine[cursor]<='9')) || ((codeLine[cursor]>='a') && (codeLine[cursor]<='f')) || ((codeLine[cursor]>='A') && (codeLine[cursor]<='F'))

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
static uint8_t gb_save[GB_CART_MAX_RAM];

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
      return true;
   if (log_cb)
      log_cb(RETRO_LOG_ERROR, "Transfer Pak: not a Game Boy cartridge with a supported mapper (plain, MBC1, MBC3 or MBC5).\n");
   remove_gb_cartridge();
   return false;
}

#ifdef NO_LIBCO
static bool stop_stepping;
#else
cothread_t main_thread;
static cothread_t game_thread;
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

static bool     reinit_screen       = false;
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
uint32_t screen_aspectmodehint;

unsigned int FAKE_SDL_TICKS         = 0;

bool alternate_mapping;

static bool initializing            = true;
/* From a successful retro_load_game to retro_unload_game. */
static bool content_loaded          = false;

/* after the controller's CONTROL* member has been assigned we can update
 * them straight from here... */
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
    char buffer[1024];
    if (!log_cb)
       return;

    sprintf(buffer, "mupen64plus: %s\n", aMessage);

    switch (aLevel)
    {
       case M64MSG_ERROR:
          log_cb(RETRO_LOG_ERROR, buffer);
          break;
       case M64MSG_INFO:
          log_cb(RETRO_LOG_INFO, buffer);
          break;
       case M64MSG_WARNING:
          log_cb(RETRO_LOG_WARN, buffer);
          break;
       case M64MSG_VERBOSE:
       case M64MSG_STATUS:
          log_cb(RETRO_LOG_DEBUG, buffer);
          break;
       default:
          break;
    }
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

/* Every option the core defines, in SET_VARIABLES form: the first listed
 * value is the default RetroArch supplies. Also the list the core reports in
 * its "Core options" log lines (core_options_log.h). */
static const struct retro_variable core_option_definitions[] = {
      { "parallel-n64-cpucore",
#ifdef DYNAREC
#if defined(IOS)
         "CPU Core; cached_interpreter|pure_interpreter|dynamic_recompiler|block_jit" },
#else
         "CPU Core; dynamic_recompiler|cached_interpreter|pure_interpreter|block_jit" },
#endif
#else
         "CPU Core; cached_interpreter|pure_interpreter|block_jit" },
#endif
      {"parallel-n64-audio-buffer-size",
         "Audio Buffer Size (restart); 2048|1024"},
      {"parallel-n64-audio-idle",
         "Audio While the AI Is Idle; hold|silence|off"},
      {"parallel-n64-astick-deadzone",
        "Analog Deadzone (percent); 15|20|25|30|0|5|10"},
      {"parallel-n64-astick-sensitivity",
        "Analog Sensitivity (percent); 100|105|110|115|120|125|130|135|140|145|150|200|50|55|60|65|70|75|80|85|90|95"},
      { "parallel-n64-astick-snap-angle-active",
      "Snap Controller Angle; disabled|enabled" },
      { "parallel-n64-astick-snap-max-angle",
         "Maximum Snap Angle (value of 5 would mean 85 to 95 degrees are snapped to 90); 1|2|3|4|5|6|7|8|9|10|11|12|13|14|15|16|17|18|19|20|21" },
      { "parallel-n64-astick-snap-min-displacement-percent",
         "Which percentage of displacement of the stick from the center causes snap to activate (zero means always); 0|10|20|30|40|50|60|65|70|75|80|85|90|95" },
      {"parallel-n64-pak1",
#ifdef CLASSIC
        "Player 1 Pak; memory|rumble|none"},
#else
        "Player 1 Pak; none|memory|rumble"},	
#endif
      {"parallel-n64-pak2",
        "Player 2 Pak; none|memory|rumble"},
      {"parallel-n64-pak3",
        "Player 3 Pak; none|memory|rumble"},
      {"parallel-n64-pak4",
        "Player 4 Pak; none|memory|rumble"},
      { "parallel-n64-disable_expmem",
         "Enable Expansion Pak RAM; enabled|disabled" },
#ifdef HAVE_PARALLEL
      { "parallel-n64-parallel-rdp-overscan",
         "(ParaLLEl-RDP) Crop pixel border pixels; 0|2|4|6|8|10|12|14|16|18|20|22|24|26|28|30|32|34|36|38|40|42|44|46|48|50|52|54|56|58|60|62|64" },
      { "parallel-n64-parallel-rdp-divot-filter",
         "(ParaLLEl-RDP) VI divot filter; enabled|disabled" },
      { "parallel-n64-parallel-rdp-gamma-dither",
         "(ParaLLEl-RDP) VI gamma dither; enabled|disabled" },
      { "parallel-n64-parallel-rdp-vi-aa",
         "(ParaLLEl-RDP) VI AA; enabled|disabled" },
      { "parallel-n64-parallel-rdp-vi-bilinear",
         "(ParaLLEl-RDP) VI bilinear; enabled|disabled" },
      { "parallel-n64-parallel-rdp-dither-filter",
         "(ParaLLEl-RDP) VI dither filter; enabled|disabled" },
      { "parallel-n64-parallel-rdp-upscaling",
         "(ParaLLEl-RDP) Upscaling factor (restart); 1x|2x|4x|8x" },
      { "parallel-n64-parallel-rdp-downscaling",
         "(ParaLLEl-RDP) Downsampling; disable|1/2|1/4|1/8" },
      { "parallel-n64-parallel-rdp-native-texture-lod",
         "(ParaLLEl-RDP) Use native texture LOD when upscaling; enabled|disabled" },
      { "parallel-n64-parallel-rdp-native-tex-rect",
         "(ParaLLEl-RDP) Native-res TEX_RECT (disabled: text/HUD halos or seams at 2x+); enabled|disabled" },
      { "parallel-n64-parallel-rdp-hirestex",
         "(ParaLLEl-RDP) Hi-res texture replacement; disabled|enabled" },
      { "parallel-n64-parallel-rdp-hirestex-filter",
         "(ParaLLEl-RDP) Hi-res texture filtering; trilinear|linear|nearest" },
      { "parallel-n64-parallel-rdp-hirestex-dump",
         "(ParaLLEl-RDP) Hi-res texture dump; disabled|enabled" },
      { "parallel-n64-parallel-rdp-hirestex-memory",
         "(ParaLLEl-RDP) Hi-res texture memory (restart); auto|512 MB|1 GB|2 GB|4 GB|8 GB" },
      { "parallel-n64-parallel-rdp-commands",
         "(ParaLLEl-RDP) Process RDP commands on (restart); worker|emulation" },
#endif
      /* The label says what "auto" (RSP_PLUGIN_AUTO) selects in this build. */
      { "parallel-n64-rspplugin",
#ifdef HAVE_PARALLEL_RSP
         "RSP Plugin (auto = paraLLEl-RSP); auto|parallel|cxd4" },
#else
         "RSP Plugin (auto = CXD4, the only RSP in this build); auto|cxd4" },
#endif

#ifdef HAVE_PARALLEL
      { "parallel-n64-screensize",
#ifdef CLASSIC
         "Resolution (restart); 320x240|640x480|960x720|1280x960|1440x1080|1600x1200|1920x1440|2240x1680|2880x2160|5760x4320" },
#else
         "Resolution (restart); 640x480|960x720|1280x960|1440x1080|1600x1200|1920x1440|2240x1680|2880x2160|5760x4320|320x240" },	
#endif
      { "parallel-n64-aspectratiohint",
         "Aspect ratio hint (reinit); normal|widescreen" },
#endif

      { "parallel-n64-alt-map",
        "Independent C-button Controls; disabled|enabled" },

      /* Read once at content load (main/device_time.h). The label stays
       * short, since frontends truncate long labels: the restart cue and the
       * cost as a range, from the average to the costliest title, since runs
       * differ from day to day. ADR-0026's amendment ("Cost") gives the
       * average, the costliest title, the host class and what the option
       * covers. */
      { "parallel-n64-accurate-timing",
         "Accurate timing (restart, about 1.4-1.7x slower); disabled|enabled" },

      { "parallel-n64-boot-device",
         "Boot Device; Default|64DD IPL" },
      { "parallel-n64-64dd-hardware",
         "64DD Hardware; disabled|enabled" },
      { NULL, NULL },
};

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

   environ_cb(RETRO_ENVIRONMENT_SET_VARIABLES, (void*)core_option_definitions);
   environ_cb(RETRO_ENVIRONMENT_SET_CONTROLLER_INFO, (void*)ports);
   environ_cb(RETRO_ENVIRONMENT_SET_SUBSYSTEM_INFO, (void*)subsystems);
}

bool is_cartridge_rom(const uint8_t* data)
{
   return (data != NULL && *((uint32_t *)data) != 0x16D348E8 && *((uint32_t *)data) != 0x56EE6322);
}

static bool emu_step_load_data()
{
   const char *dir;
   bool loaded = false;
   char slash;

   #if defined(_WIN32)
      slash = '\\';
   #else
      slash = '/';
   #endif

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
      char disk_ipl_path[256];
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
      sprintf(disk_ipl_path, "%s%c64DD_IPL.bin", dir, slash);

      if (log_cb)
         log_cb(RETRO_LOG_INFO, "64DD_IPL.bin path: %s\n", disk_ipl_path);

      fPtr = fopen(disk_ipl_path, "rb");
      if (fPtr == NULL)
      {
         if (log_cb)
            log_cb(RETRO_LOG_ERROR, "mupen64plus: Failed to load DISK IPL\n");
         goto load_fail;
      }

      fseek(fPtr, 0L, SEEK_END);
      romlength = ftell(fPtr);
      fseek(fPtr, 0L, SEEK_SET);

      ipl_data = malloc(romlength);
      if (ipl_data == NULL)
      {
         if (log_cb)
            log_cb(RETRO_LOG_ERROR, "mupen64plus: couldn't allocate DISK IPL buffer\n");
         fclose(fPtr);
         free(ipl_data);
         ipl_data = NULL;
         goto load_fail;
      }

      if (fread(ipl_data, 1, romlength, fPtr) != romlength)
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

/* Attaches the savestate and power-on hooks for the session's renderer, or
 * detaches them, and fixes the RDRAM size states are written for. */
static void attach_renderer_state(bool attach)
{
   savestate_rdram_size = attach ? main_configured_rdram_size() : 0;
#if defined(HAVE_PARALLEL)
   savestate_live_rdp_get = attach ? parallel_get_live_rdp : NULL;
   savestate_live_rdp_set = attach ? parallel_set_live_rdp : NULL;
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

void reinit_gfx_plugin(void)
{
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
       if (!parallel_init(vulkan) && log_cb)
          log_cb(RETRO_LOG_ERROR, "parallel-RDP init failed; nothing will be rendered.\n");
    }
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
   info->library_version = "2.0-rc2" GIT_VERSION;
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
    * samples (get_dma_duration in ai_controller.c), so frames and audio are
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

void retro_get_system_av_info(struct retro_system_av_info *info)
{
   m64p_system_type region = rom_country_code_to_system_type(ROM_HEADER.destination_code);

   info->geometry.base_width   = screen_width;
   info->geometry.base_height  = screen_height;
   info->geometry.max_width    = screen_width;
   info->geometry.max_height   = screen_height;
   info->geometry.aspect_ratio = 4.0 / 3.0;
   info->timing.fps = frame_rate();
   info->timing.sample_rate = 44100.0;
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
   struct retro_log_callback log;
   unsigned colorMode = RETRO_PIXEL_FORMAT_XRGB8888;
   uint64_t serialization_quirks = RETRO_SERIALIZATION_QUIRK_MUST_INITIALIZE;

   screen_pitch = 0;

   if (environ_cb(RETRO_ENVIRONMENT_GET_LOG_INTERFACE, &log))
      log_cb = log.log;
   else
      log_cb = NULL;

   if (log_cb)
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
   game_thread = co_create(65536 * sizeof(void*) * 16, EmuThreadFunction);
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

void update_variables(bool startup)
{
   struct retro_variable var;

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
       parallel_set_upscaling(strtol(var.value, NULL, 0));
   else
       parallel_set_upscaling(1);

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
       parallel_set_hires_textures(false);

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


   {
      struct retro_variable pk1var = { "parallel-n64-pak1" };
      if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &pk1var) && pk1var.value)
      {
         int p1_pak = PLUGIN_NONE;
         if (!strcmp(pk1var.value, "rumble"))
            p1_pak = PLUGIN_RAW;
         else if (!strcmp(pk1var.value, "memory"))
            p1_pak = PLUGIN_MEMPAK;
         if (gb_cartridge()->rom)
            p1_pak = PLUGIN_TRANSFER_PAK;

         /* If controller struct is not initialised yet, set pad_pak_types instead
          * which will be looked at when initialising the controllers. */
         if (controller[0].control)
            controller[0].control->Plugin = p1_pak;
         else
            pad_pak_types[0] = p1_pak;

      }
   }

   {
      struct retro_variable pk2var = { "parallel-n64-pak2" };
      if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &pk2var) && pk2var.value)
      {
         int p2_pak = PLUGIN_NONE;
         if (!strcmp(pk2var.value, "rumble"))
            p2_pak = PLUGIN_RAW;
         else if (!strcmp(pk2var.value, "memory"))
            p2_pak = PLUGIN_MEMPAK;

         if (controller[1].control)
            controller[1].control->Plugin = p2_pak;
         else
            pad_pak_types[1] = p2_pak;

      }
   }

   {
      struct retro_variable pk3var = { "parallel-n64-pak3" };
      if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &pk3var) && pk3var.value)
      {
         int p3_pak = PLUGIN_NONE;
         if (!strcmp(pk3var.value, "rumble"))
            p3_pak = PLUGIN_RAW;
         else if (!strcmp(pk3var.value, "memory"))
            p3_pak = PLUGIN_MEMPAK;

         if (controller[2].control)
            controller[2].control->Plugin = p3_pak;
         else
            pad_pak_types[2] = p3_pak;

      }
   }

   {
      struct retro_variable pk4var = { "parallel-n64-pak4" };
      if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &pk4var) && pk4var.value)
      {
         int p4_pak = PLUGIN_NONE;
         if (!strcmp(pk4var.value, "rumble"))
            p4_pak = PLUGIN_RAW;
         else if (!strcmp(pk4var.value, "memory"))
            p4_pak = PLUGIN_MEMPAK;

         if (controller[3].control)
            controller[3].control->Plugin = p4_pak;
         else
            pad_pak_types[3] = p4_pak;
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

/* Device time and RSP timing, read once at content load: the accurate-timing
 * core option and the development switches; see main/device_time.h.
 * Pipeline stall timing comes with the time slice; PARALLEL_N64_RSP_STALLS=0
 * keeps one clock per instruction, for comparing the two. PI device time,
 * which the option turns on, forces both on. */
/* A savestate whose accurate-timing setting is not the running one. */
static void log_savestate_warning(const char *message)
{
   if (log_cb)
      log_cb(RETRO_LOG_WARN, "%s\n", message);
}

static void apply_machine_time_switches(void)
{
   struct retro_variable option = { "parallel-n64-accurate-timing", NULL };
   const char *device_time = getenv("PARALLEL_N64_DEVICE_TIME");
   struct device_time_switches sw;

   if (!environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &option))
      option.value = NULL;
   sw = accurate_timing_switches(accurate_timing_enabled(option.value), device_time,
         getenv("PARALLEL_N64_RSP_TIMESLICE"), getenv("PARALLEL_N64_RSP_STALLS"));
   machine_time_apply(&g_dev, &sw);
   savestate_warning = log_savestate_warning;
   if (!log_cb)
      return;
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
}

/* Development switch for the CPU cost model, read once at content load; see
 * r4300/cpu_time_model.h for the setting's syntax. The log line states every
 * parameter value the run uses. A setting that cannot be read leaves the
 * switch off and says so: a run then never uses values other than the ones
 * it logged. */
static void apply_cpu_time_switch(void)
{
   char text[1024];

   if (!cpu_time_configure(getenv("PARALLEL_N64_CPU_TIME"), text, sizeof(text)))
   {
      if (log_cb)
         log_cb(RETRO_LOG_ERROR, "CPU time (development switch): %s; the switch stays off.\n", text);
      return;
   }
   if (!cpu_time_settings.requested || !log_cb)
      return;
   cpu_time_describe(text, sizeof(text));
   log_cb(RETRO_LOG_INFO, "CPU time (development switch): model on, parameters %08x: %s.\n",
         (unsigned)cpu_time_parameter_digest(), text);
}

bool retro_load_game(const struct retro_game_info *game)
{
   format_saved_memory();

   update_variables(true);

   init_audio_libretro(audio_buffer_size);

   if (!retro_init_vulkan())
      return false;
   vulkan_inited = true;

   if (is_cartridge_rom(game->data))
   {
      cart_data = malloc(game->size);
      cart_size = game->size;
      memcpy(cart_data, game->data, game->size);
   }
   else
   {
      disk_data = malloc(game->size);
      disk_size = game->size;
      memcpy(disk_data, game->data, game->size);
   }

   stop      = false;
   /* Finish ROM load before doing anything funny,
    * so we can return failure if needed. */
#ifdef NO_LIBCO
    emu_step_load_data();
#else
   co_switch(game_thread);
#endif

   if (stop)
      return false;

   first_context_reset = true;
   core_settings_set_defaults();
   core_settings_autoselect_rsp_plugin();
   apply_machine_time_switches();
   apply_cpu_time_switch();
   /* Only the budgeted RSP lets the CPU run while accepted RDP work is still
    * outstanding, so only it needs RDRAM writes ordered against that work. */
   rdram_guard_set_enabled(g_dev.sp.timeslice);
   memset(&rsp_slice_stats, 0, sizeof(rsp_slice_stats));
   attach_renderer_state(true);
   content_loaded = true;

   return true;
}

bool retro_load_game_special(unsigned game_type, const struct retro_game_info *info, size_t num_info)
{
   if (game_type == SUBSYSTEM_CART_DISK)
   {
      if (!info[1].data || info[1].size == 0)
         return false;
      
      disk_size = info[1].size;
      disk_data = malloc(disk_size);
      memcpy(disk_data, info[1].data, disk_size);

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

    CoreDoCommand(M64CMD_ROM_CLOSE, 0, NULL);
    remove_gb_cartridge();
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
 * them; the x86-64 recompiler compares each instruction's source word before
 * running it. The contract: such writes are data. A frontend that
 * changes code through the pointer must then call retro_cheat_reset,
 * retro_cheat_set, retro_unserialize or retro_reset before the next
 * retro_run; each drops all decoded code (r4300_frontend_wrote_rdram, a
 * savestate load, a hard reset). Cheat codes given to retro_cheat_set are
 * written by the core itself, which reports them. RetroArch's own
 * ("RetroArch" handler) cheats and WRITE_CORE_MEMORY write after a
 * retro_run with no call to the core, so a code patch made that way is not
 * seen until one of those calls. */
static bool frontend_has_rdram;

void retro_run (void)
{
   static bool updated = false;

   if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE_UPDATE, &updated) && updated)
   {
      static float last_aspect = 4.0 / 3.0;
      struct retro_variable var;

      update_variables(false);

      var.key = "parallel-n64-aspectratiohint";
      var.value = NULL;

      if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value)
      {
         float aspect_val = 4.0 / 3.0;
         float aspectmode = 0;

         if (!strcmp(var.value, "widescreen"))
         {
            aspect_val = 16.0 / 9.0;
            aspectmode = 1;
         }
         else if (!strcmp(var.value, "normal"))
         {
            aspect_val = 4.0 / 3.0;
            aspectmode = 0;
         }

         if (aspect_val != last_aspect)
         {
            screen_aspectmodehint = aspectmode;
            last_aspect = aspect_val;
            reinit_screen = true;
         }
      }
   }

   FAKE_SDL_TICKS += 16;

   if (reinit_screen)
   {
      bool ret;
      struct retro_system_av_info info;
      retro_get_system_av_info(&info);
      switch (screen_aspectmodehint)
      {
         case 0:
            info.geometry.aspect_ratio = 4.0 / 3.0;
            break;
         case 1:
            info.geometry.aspect_ratio = 16.0 / 9.0;
            break;
      }
      ret = environ_cb(RETRO_ENVIRONMENT_SET_GEOMETRY, &info.geometry);
      reinit_screen = false;
   }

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

   /* Idle output while no AI buffer plays (bit 30 of AI_STATUS: busy). It
    * reads the status and writes no machine state. */
   audio_frame_end_libretro(frame_rate(), (g_dev.ai.regs[AI_STATUS_REG] & UINT32_C(0x40000000)) != 0);

   /* A frontend holding the RDRAM pointer may read or write it between
    * frames without passing the RDRAM guard; complete the outstanding RDP
    * work before handing control back. */
   if (frontend_has_rdram)
      rdram_guard_drain_for(RDRAM_GUARD_CAUSE_FRONTEND);
}

void retro_reset (void)
{
    CoreDoCommand(M64CMD_RESET, 1, (void*)0);
}

void *retro_get_memory_data(unsigned type)
{
   switch (type)
   {
   case RETRO_MEMORY_SYSTEM_RAM:
      frontend_has_rdram = true;
      return g_rdram;
   case RETRO_MEMORY_SAVE_RAM:   return &saved_memory;
   case MEMORY_GB_SAVE_RAM:      return gb_cartridge()->ram_size ? gb_save : NULL;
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
      return gb_cartridge()->ram_size;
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
       required_size = savestates_get_m64p_size();
       if (required_size == 0 || size < required_size)
          return false;

       saved = savestates_save_m64p(data, size);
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
    audio_idle_reset_libretro();
    {
        /* Rumble is latched frontend state, outside the savestate. */
        if (rumble.set_rumble_state)
        {
            unsigned port;
            for (port = 0; port < 4; port++)
            {
                rumble.set_rumble_state(port, RETRO_RUMBLE_WEAK, 0);
                rumble.set_rumble_state(port, RETRO_RUMBLE_STRONG, 0);
            }
        }
        return true;
    }
}

/*Needed to be able to detach controllers
 * for Lylat Wars multiplayer
 *
 * Only sets if controller struct is
 * initialised as addon paks do.
 */
void retro_set_controller_port_device(unsigned in_port, unsigned device)
{
   if (in_port < 4)
   {
      switch(device)
      {
         case RETRO_DEVICE_NONE:
            if (controller[in_port].control){
               controller[in_port].control->Present = 0;
               break;
            } else {
               pad_present[in_port] = 0;
               break;
            }

         case RETRO_DEVICE_MOUSE:
            if (controller[in_port].control){
               controller[in_port].control->Present = 2;
               break;
            } else {
               pad_present[in_port] = 2;
               break;
            }

         case RETRO_DEVICE_JOYPAD:
         default:
            if (controller[in_port].control){
               controller[in_port].control->Present = 1;
               break;
            } else {
               pad_present[in_port] = 1;
               break;
            }
      }
   }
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
	char name[256];
	m64p_cheat_code mupenCode[256];
	int matchLength=0,partCount=0;
	uint32_t codeParts[256];
	int cursor;

	//Generate a name
	sprintf(name, "cheat_%u",index);

	//Break the code into Parts
	for (cursor=0;;cursor++)
   {
      if (ISHEXDEC)
         matchLength++;
      else
      {
         if (matchLength)
         {
            char *codePartS = (char*)calloc(matchLength + 1, sizeof(*codePartS));
            if (codePartS == NULL)
            {
               log_cb(RETRO_LOG_ERROR, "Unable to calloc memory in retro_cheat_set. Cheat will not be applied\n");
            }
            else 
            {
               strncpy(codePartS,codeLine+cursor-matchLength,matchLength);
               codePartS[matchLength]=0;
               codeParts[partCount++]=strtoul(codePartS,NULL,16);
               matchLength=0;

               free(codePartS);
            }
         }
      }
      if (!codeLine[cursor])
         break;
   }

	//Assign the parts to mupenCode
	for (cursor=0;2*cursor+1<partCount;cursor++)
   {
      mupenCode[cursor].address=codeParts[2*cursor];
      mupenCode[cursor].value=codeParts[2*cursor+1];
   }

	//Assign to mupenCode
	cheat_add_new(name,mupenCode,partCount/2);
	cheat_set_enabled(name,enabled);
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

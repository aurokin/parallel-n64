/* Every core option, in core options v2 form: the one table the menu, the v0
 * fallback and the "Core options" log lines (core_options_log.h) are built
 * from.
 *
 * Keys and values are what configurations, the regression runners' profiles
 * and the core itself use. Everything else is text for the player: labels say
 * what a setting does, info says what it costs and when to change it. Mark a
 * setting that only takes effect at the next content load with "(Restart)".
 * An "enabled"/"disabled" value without a label shows as On/Off in RetroArch.
 *
 * tests/emulator_behavior/emu_unit_core_options_test.c checks the table. */
#ifndef PARALLEL_N64_CORE_OPTIONS_H
#define PARALLEL_N64_CORE_OPTIONS_H

#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>

#include <libretro.h>

#include "r4300/bjit/bjit.h"

#define CORE_OPTIONS_MAX 64
/* Room for every option's v0 string. */
#define CORE_OPTIONS_V0_TEXT_MAX 8192

static struct retro_core_option_v2_category core_option_categories[] = {
#ifdef HAVE_PARALLEL
   { "video", "Picture", "Sharpness, window size and shape of the picture." },
   { "textures", "Texture Packs", "High-resolution texture replacement." },
#endif
   { "input", "Controllers", "Controller Paks, stick feel and button layout." },
   { "audio", "Audio", "Sound latency and silence handling." },
   { "system", "System", "Expansion Pak and 64DD hardware." },
#ifdef HAVE_PARALLEL
   { "video_filters", "Picture Filters (Advanced)", "The console's own video filters and fine control of upscaling. The defaults match the console." },
#endif
   { "advanced", "Emulation (Advanced)", "Emulator internals, for troubleshooting. Leave these at their defaults unless a game misbehaves." },
   { NULL, NULL, NULL },
};

/* 0.4.0 stored "none" for Empty, its default, whether or not the player chose it.
 * That value is gone, so that a stored one falls back to Automatic. */
#define PAK_INFO "What is plugged into this controller. Automatic picks for each game: a Memory Pak if it can only save there, otherwise a Rumble Pak or Memory Pak if it uses one, otherwise nothing. For a second player's own Memory Pak, choose it here. Memory Pak: games that save to the controller. Rumble Pak: vibration. A controller holds one at a time, so choose yourself if you want the other. RetroArch's log shows what Automatic chose."

static struct retro_core_option_v2_definition core_option_definitions[] = {
   /* Outside any category, so it is the first thing in the menu. Read once at
    * content load (main/device_time.h). XMB shows about six short lines of the
    * text and Ozone wraps it at 80 characters, so what a player needs comes
    * first and the list of what is timed is in the README. The cost is a round
    * figure, since it differs by title and host; ADR-0026's amendments have the
    * numbers. */
   {
      "parallel-n64-accurate-timing",
      "Game Speed (Restart)",
      NULL,
      "N64 speed brings back much of the console's slowdown and load times. "
      "Needs about twice the CPU work. Heavy games may drop frames on slower devices. "
      "Full speed, the default, leaves most of that slowdown out. "
      "Not everything is timed yet: the README has the list.",
      NULL,
      NULL,
      {
         { "disabled", "Full speed" },
         { "enabled", "N64 speed" },
         { NULL, NULL },
      },
      "disabled"
   },
#ifdef HAVE_PARALLEL
   {
      "parallel-n64-parallel-rdp-upscaling",
      "Upscaling (Restart)",
      NULL,
      "Draws 3D at a multiple of the console's resolution. Higher is sharper and needs a faster graphics card. "
      "8x needs about 4.5 GB of free video memory. "
      "Auto uses 4x on a graphics card with its own memory (4 GB or more) and 2x on others. "
      "1x is the console's own picture. Lowered automatically if the graphics card cannot do it.",
      NULL,
      "video",
      {
         { "auto", "Auto" },
         { "1x", "1x (Original)" },
         { "2x", NULL },
         { "4x", NULL },
         { "8x", NULL },
         { NULL, NULL },
      },
      "auto"
   },
   {
      "parallel-n64-screensize",
      "Window Size (Restart)",
      NULL,
      "The size reported to the frontend, which uses it for the window. "
      "It does not change how sharp the picture is; Upscaling does.",
      NULL,
      "video",
      {
         { "320x240", NULL },
         { "640x480", NULL }, { "960x720", NULL }, { "1280x960", NULL },
         { "1440x1080", NULL }, { "1600x1200", NULL }, { "1920x1440", NULL },
         { "2240x1680", NULL }, { "2880x2160", NULL }, { "5760x4320", NULL },
         { NULL, NULL },
      },
#ifdef CLASSIC
      "320x240"
#else
      "640x480"
#endif
   },
   {
      "parallel-n64-aspectratiohint",
      "Picture Shape",
      NULL,
      "Widescreen stretches the picture to 16:9, for games with their own widescreen mode. "
      "Takes effect when the frontend's aspect ratio is set to core provided.",
      NULL,
      "video",
      {
         { "normal", "4:3" },
         { "widescreen", "16:9" },
         { NULL, NULL },
      },
      "normal"
   },
   {
      "parallel-n64-parallel-rdp-overscan",
      "Crop Borders (Pixels)",
      NULL,
      "Removes this many pixels from the edges, to hide the black borders a TV would have covered.",
      NULL,
      "video",
      {
         { "0", NULL }, { "2", NULL }, { "4", NULL }, { "6", NULL }, { "8", NULL }, { "10", NULL },
         { "12", NULL }, { "14", NULL }, { "16", NULL }, { "18", NULL }, { "20", NULL }, { "22", NULL },
         { "24", NULL }, { "26", NULL }, { "28", NULL }, { "30", NULL }, { "32", NULL }, { "34", NULL },
         { "36", NULL }, { "38", NULL }, { "40", NULL }, { "42", NULL }, { "44", NULL }, { "46", NULL },
         { "48", NULL }, { "50", NULL }, { "52", NULL }, { "54", NULL }, { "56", NULL }, { "58", NULL },
         { "60", NULL }, { "62", NULL }, { "64", NULL },
         { NULL, NULL },
      },
      "0"
   },
   {
      "parallel-n64-parallel-rdp-hirestex",
      "Use Texture Packs",
      NULL,
      "Replaces game textures with those of an installed pack. Extract a pack (.hts, .htc, .phrb or a "
      "folder of pictures) in the system folder under parallel-n64/hires. Glide64 .dat packs must be converted first. "
      "Nothing changes when no pack is installed.",
      NULL,
      "textures",
      {
         { "disabled", NULL },
         { "enabled", NULL },
         { NULL, NULL },
      },
      "enabled"
   },
   {
      "parallel-n64-parallel-rdp-hirestex-filter",
      "Texture Pack Filtering",
      NULL,
      "How pack textures are smoothed. Trilinear is smoothest in the distance.",
      NULL,
      "textures",
      {
         { "trilinear", "Trilinear" },
         { "linear", "Linear" },
         { "nearest", "Nearest (Blocky)" },
         { NULL, NULL },
      },
      "trilinear"
   },
   {
      "parallel-n64-parallel-rdp-hirestex-memory",
      "Texture Pack Memory (Restart)",
      NULL,
      "Graphics memory pack textures may use. Auto fits the graphics card. "
      "Raise it if a message says textures exceed the budget.",
      NULL,
      "textures",
      {
         { "auto", "Auto" },
         { "512 MB", NULL },
         { "1 GB", NULL },
         { "2 GB", NULL },
         { "4 GB", NULL },
         { "8 GB", NULL },
         { NULL, NULL },
      },
      "auto"
   },
   {
      "parallel-n64-parallel-rdp-hirestex-dump",
      "Dump Textures",
      NULL,
      "For pack authors: saves the game's textures that no pack replaces as PNG files in the system folder, "
      "under parallel-n64/hires-dump.",
      NULL,
      "textures",
      {
         { "disabled", NULL },
         { "enabled", NULL },
         { NULL, NULL },
      },
      "disabled"
   },
#endif
   {
      "parallel-n64-pak1",
      "Player 1 Controller Pak Slot",
      NULL,
      PAK_INFO,
      NULL,
      "input",
      {
         { "auto", "Automatic" },
         { "empty", "Empty" },
         { "memory", "Memory Pak" },
         { "rumble", "Rumble Pak" },
         { NULL, NULL },
      },
      "auto"
   },
   {
      "parallel-n64-pak2",
      "Player 2 Controller Pak Slot",
      NULL,
      PAK_INFO,
      NULL,
      "input",
      {
         { "auto", "Automatic" },
         { "empty", "Empty" },
         { "memory", "Memory Pak" },
         { "rumble", "Rumble Pak" },
         { NULL, NULL },
      },
      "auto"
   },
   {
      "parallel-n64-pak3",
      "Player 3 Controller Pak Slot",
      NULL,
      PAK_INFO,
      NULL,
      "input",
      {
         { "auto", "Automatic" },
         { "empty", "Empty" },
         { "memory", "Memory Pak" },
         { "rumble", "Rumble Pak" },
         { NULL, NULL },
      },
      "auto"
   },
   {
      "parallel-n64-pak4",
      "Player 4 Controller Pak Slot",
      NULL,
      PAK_INFO,
      NULL,
      "input",
      {
         { "auto", "Automatic" },
         { "empty", "Empty" },
         { "memory", "Memory Pak" },
         { "rumble", "Rumble Pak" },
         { NULL, NULL },
      },
      "auto"
   },
   {
      "parallel-n64-astick-deadzone",
      "Stick Deadzone",
      NULL,
      "How far the analog stick must move before the game sees it. Raise it if the character drifts.",
      NULL,
      "input",
      {
         { "0", "0%" }, { "5", "5%" }, { "10", "10%" }, { "15", "15%" }, { "20", "20%" },
         { "25", "25%" }, { "30", "30%" },
         { NULL, NULL },
      },
      "15"
   },
   {
      "parallel-n64-astick-sensitivity",
      "Stick Sensitivity",
      NULL,
      "How far a full push of the stick reaches in the game. 100% is the N64 stick's range.",
      NULL,
      "input",
      {
         { "50", "50%" }, { "55", "55%" }, { "60", "60%" }, { "65", "65%" }, { "70", "70%" },
         { "75", "75%" }, { "80", "80%" }, { "85", "85%" }, { "90", "90%" }, { "95", "95%" },
         { "100", "100%" }, { "105", "105%" }, { "110", "110%" }, { "115", "115%" }, { "120", "120%" },
         { "125", "125%" }, { "130", "130%" }, { "135", "135%" }, { "140", "140%" }, { "145", "145%" },
         { "150", "150%" }, { "200", "200%" },
         { NULL, NULL },
      },
      "100"
   },
   {
      "parallel-n64-astick-snap-angle-active",
      "Snap Stick To 8 Directions",
      NULL,
      "Pulls the stick to the nearest of eight directions, like the notches around the N64 stick.",
      NULL,
      "input",
      {
         { "disabled", NULL },
         { "enabled", NULL },
         { NULL, NULL },
      },
      "disabled"
   },
   {
      "parallel-n64-astick-snap-max-angle",
      "Snap Range (Degrees)",
      NULL,
      "With snapping on: how close to a direction the stick must be. 5 snaps 85-95 degrees to 90.",
      NULL,
      "input",
      {
         { "1", NULL }, { "2", NULL }, { "3", NULL }, { "4", NULL }, { "5", NULL }, { "6", NULL }, { "7", NULL },
         { "8", NULL }, { "9", NULL }, { "10", NULL }, { "11", NULL }, { "12", NULL }, { "13", NULL }, { "14", NULL },
         { "15", NULL }, { "16", NULL }, { "17", NULL }, { "18", NULL }, { "19", NULL }, { "20", NULL }, { "21", NULL },
         { NULL, NULL },
      },
      "1"
   },
   {
      "parallel-n64-astick-snap-min-displacement-percent",
      "Snap From Stick Position",
      NULL,
      "With snapping on: how far the stick must be pushed before it snaps. 0% always snaps.",
      NULL,
      "input",
      {
         { "0", "0%" }, { "10", "10%" }, { "20", "20%" }, { "30", "30%" }, { "40", "40%" },
         { "50", "50%" }, { "60", "60%" }, { "65", "65%" }, { "70", "70%" }, { "75", "75%" },
         { "80", "80%" }, { "85", "85%" }, { "90", "90%" }, { "95", "95%" },
         { NULL, NULL },
      },
      "0"
   },
   {
      "parallel-n64-alt-map",
      "C Buttons On Face Buttons (Restart)",
      NULL,
      "Gives the four C buttons their own buttons (A, X, L and R on a RetroPad), for fighting games and similar. "
      "Off, the C buttons are on the right stick.",
      NULL,
      "input",
      {
         { "disabled", NULL },
         { "enabled", NULL },
         { NULL, NULL },
      },
      "disabled"
   },
   {
      "parallel-n64-audio-buffer-size",
      "Audio Buffer (Restart)",
      NULL,
      "Smaller has less delay; larger is safer against crackling.",
      NULL,
      "audio",
      {
         { "2048", "2048 (Safe)" },
         { "1024", "1024 (Low Latency)" },
         { NULL, NULL },
      },
      "2048"
   },
   {
      "parallel-n64-audio-idle",
      "Sound While A Game Plays Nothing",
      NULL,
      "What is sent while the game has no audio queued, for example during loading. "
      "Fade out avoids clicks. Off sends nothing, which can upset the frontend's audio sync.",
      NULL,
      "audio",
      {
         { "hold", "Fade out" },
         { "silence", "Silence" },
         { "off", "Off" },
         { NULL, NULL },
      },
      "hold"
   },
   /* The key says "disable", but the value is the Expansion Pak's own state. */
   {
      "parallel-n64-disable_expmem",
      "Expansion Pak (Restart)",
      NULL,
      "The console's 4 MB memory upgrade. A few games need it and many use it; turn it off only for a game that misbehaves with it.",
      NULL,
      "system",
      {
         { "enabled", NULL },
         { "disabled", NULL },
         { NULL, NULL },
      },
      "enabled"
   },
   {
      "parallel-n64-64dd-hardware",
      "64DD Disk Drive (Restart)",
      NULL,
      "Connects the 64DD. Needs 64DD_IPL.bin in the system folder.",
      NULL,
      "system",
      {
         { "disabled", NULL },
         { "enabled", NULL },
         { NULL, NULL },
      },
      "disabled"
   },
   {
      "parallel-n64-boot-device",
      "Start From (Restart)",
      NULL,
      "What the console starts: the game, or the 64DD's own startup program.",
      NULL,
      "system",
      {
         { "Default", "Game" },
         { "64DD IPL", "64DD" },
         { NULL, NULL },
      },
      "Default"
   },
#ifdef HAVE_PARALLEL
   {
      "parallel-n64-parallel-rdp-vi-aa",
      "Anti-Aliasing Filter",
      NULL,
      "The console's edge smoothing. Used only where the game asks for it.",
      NULL,
      "video_filters",
      {
         { "enabled", NULL },
         { "disabled", NULL },
         { NULL, NULL },
      },
      "enabled"
   },
   {
      "parallel-n64-parallel-rdp-divot-filter",
      "Divot Filter",
      NULL,
      "The console's cleanup of single-pixel gaps left by its edge smoothing. Used only where the game asks for it.",
      NULL,
      "video_filters",
      {
         { "enabled", NULL },
         { "disabled", NULL },
         { NULL, NULL },
      },
      "enabled"
   },
   {
      "parallel-n64-parallel-rdp-dither-filter",
      "Dither Filter",
      NULL,
      "The console's smoothing of the dot pattern 16-bit colour leaves. Used only where the game asks for it.",
      NULL,
      "video_filters",
      {
         { "enabled", NULL },
         { "disabled", NULL },
         { NULL, NULL },
      },
      "enabled"
   },
   {
      "parallel-n64-parallel-rdp-vi-bilinear",
      "Bilinear Scaling",
      NULL,
      "The console's smoothing when it stretches the picture to TV size. Off is sharper and blockier. Used only where the game asks for it.",
      NULL,
      "video_filters",
      {
         { "enabled", NULL },
         { "disabled", NULL },
         { NULL, NULL },
      },
      "enabled"
   },
   {
      "parallel-n64-parallel-rdp-gamma-dither",
      "Gamma Dither",
      NULL,
      "The faint noise the console adds in games that use its gamma correction. Used only where the game asks for it.",
      NULL,
      "video_filters",
      {
         { "enabled", NULL },
         { "disabled", NULL },
         { NULL, NULL },
      },
      "enabled"
   },
   {
      "parallel-n64-parallel-rdp-downscaling",
      "Downsampling",
      NULL,
      "Shrinks the upscaled picture again, which smooths edges at the cost of sharpness. Does nothing at 1x.",
      NULL,
      "video_filters",
      {
         { "disable", "Off" },
         { "1/2", NULL },
         { "1/4", NULL },
         { "1/8", NULL },
         { NULL, NULL },
      },
      "disable"
   },
   {
      "parallel-n64-parallel-rdp-native-texture-lod",
      "Original Texture Detail Levels",
      NULL,
      "When upscaling, picks texture detail levels by distance as the console would, so effects built on them look right.",
      NULL,
      "video_filters",
      {
         { "enabled", NULL },
         { "disabled", NULL },
         { NULL, NULL },
      },
      "enabled"
   },
   {
      "parallel-n64-parallel-rdp-native-tex-rect",
      "Original Resolution 2D",
      NULL,
      "When upscaling, draws text, menus and HUDs at the console's resolution. Off can add halos or seams around them.",
      NULL,
      "video_filters",
      {
         { "enabled", NULL },
         { "disabled", NULL },
         { NULL, NULL },
      },
      "enabled"
   },
#endif
   {
      "parallel-n64-cpucore",
      "CPU Emulation Method (Restart)",
      NULL,
      "How the N64's CPU is emulated. The interpreters are much slower and are for troubleshooting.",
      NULL,
      "advanced",
      {
         { "block_jit", "Block JIT" },
#ifdef NEW_DYNAREC
         { "dynamic_recompiler", "Dynamic Recompiler" },
#endif
         { "cached_interpreter", "Cached Interpreter" },
         { "pure_interpreter", "Pure Interpreter" },
         { NULL, NULL },
      },
      R4300_ENGINE_DEFAULT
   },
   {
      "parallel-n64-rspplugin",
      "RSP Emulation Method (Restart)",
      NULL,
#ifdef HAVE_PARALLEL_RSP
      "How the N64's graphics and audio processor is emulated. Both methods give the same picture and sound; "
      "Auto uses paraLLEl-RSP, the faster one.",
#else
      "How the N64's graphics and audio processor is emulated. This build has one method, CXD4.",
#endif
      NULL,
      "advanced",
      {
         { "auto", "Auto" },
#ifdef HAVE_PARALLEL_RSP
         { "parallel", "paraLLEl-RSP" },
#endif
         { "cxd4", "CXD4" },
         { NULL, NULL },
      },
      "auto"
   },
#ifdef HAVE_PARALLEL
   {
      "parallel-n64-parallel-rdp-commands",
      "Graphics Command Thread (Restart)",
      NULL,
      "Where drawing commands are prepared. A separate thread is faster on most machines.",
      NULL,
      "advanced",
      {
         { "worker", "Separate Thread" },
         { "emulation", "Emulation Thread" },
         { NULL, NULL },
      },
      "worker"
   },
#endif
   { NULL, NULL, NULL, NULL, NULL, NULL, {{ NULL, NULL }}, NULL },
};

/* A v0 list shows raw values ("disabled", "enabled"), which say nothing for
 * the speed choice: name what turning it on gives instead. */
static inline const char *core_option_v0_desc(const struct retro_core_option_v2_definition *def)
{
   if (!strcmp(def->key, "parallel-n64-accurate-timing"))
      return "N64 speed (restart, about twice the CPU work)";
   return def->desc;
}

/* The table as SET_VARIABLES strings, "Label; default|other|other", for
 * frontends without core options v2: a v0 frontend takes the first value as
 * the default. vars receives at most max entries including the closing NULL
 * one, and points into text. Returns false when either is too small. */
static inline bool core_options_to_v0(const struct retro_core_option_v2_definition *defs,
      struct retro_variable *vars, size_t max, char *text, size_t size)
{
   size_t count = 0;
   for (; defs->key; defs++)
   {
      size_t i;
      int n;
      if (count + 1 >= max)
         return false;
      vars[count].key   = defs->key;
      vars[count].value = text;
      count++;
      n = snprintf(text, size, "%s; %s", core_option_v0_desc(defs), defs->default_value);
      if (n < 0 || (size_t)n >= size)
         return false;
      text += n;
      size -= (size_t)n;
      for (i = 0; i < RETRO_NUM_CORE_OPTION_VALUES_MAX && defs->values[i].value; i++)
      {
         if (!strcmp(defs->values[i].value, defs->default_value))
            continue;
         n = snprintf(text, size, "|%s", defs->values[i].value);
         if (n < 0 || (size_t)n >= size)
            return false;
         text += n;
         size -= (size_t)n;
      }
      /* Keep the terminator of this string. */
      if (size < 2)
         return false;
      text++;
      size--;
   }
   if (count >= max)
      return false;
   vars[count].key   = NULL;
   vars[count].value = NULL;
   return true;
}

/* Hands the options to the frontend: v2 where it is supported, else v0.
 * static storage, because a v0 frontend may keep the pointers. */
static inline void core_options_set(retro_environment_t env)
{
   static struct retro_variable vars[CORE_OPTIONS_MAX];
   static char text[CORE_OPTIONS_V0_TEXT_MAX];
   unsigned version = 0;

   if (env(RETRO_ENVIRONMENT_GET_CORE_OPTIONS_VERSION, &version) && version >= 2)
   {
      struct retro_core_options_v2 options = { core_option_categories, core_option_definitions };
      /* The result only says whether categories are shown. */
      env(RETRO_ENVIRONMENT_SET_CORE_OPTIONS_V2, &options);
      return;
   }
   if (core_options_to_v0(core_option_definitions, vars, CORE_OPTIONS_MAX, text, sizeof(text)))
      env(RETRO_ENVIRONMENT_SET_VARIABLES, vars);
}

#endif

#include "pak_choice.h"

#include <stdio.h>
#include <string.h>

#include "api/m64p_plugin.h"
#include "main/rom.h"
#include "si/game_controller.h"

/* `pak` is what Automatic has plugged in; only valid while it is chosen. */
static struct { bool automatic; int pak; } slots[4];

static void plug_automatic(unsigned port, int pak, const char *reason)
{
   slots[port].pak = pak;
   pak_choice_plug(port, pak);
   pak_choice_log(port, pak, reason);
}

/* A pak that holds saves stays plugged in, also where the title would get
 * another one. Otherwise only controller 1 gets a Memory Pak: Kiratto Kaiketsu!
 * 64 Tanteidan crashes at full speed while it looks through four of them. */
static int title_choice(unsigned port)
{
   if (pak_choice_holds_saves(port))
      return PLUGIN_MEMPAK;
   if (ROM_PARAMS.title_pak == TITLE_PAK_MEMORY)
      return port == 0 ? PLUGIN_MEMPAK : PLUGIN_NONE;
   return ROM_PARAMS.title_pak == TITLE_PAK_RUMBLE ? PLUGIN_RAW : PLUGIN_NONE;
}

static void choose(unsigned port)
{
   plug_automatic(port, title_choice(port),
         pak_choice_holds_saves(port) ? "it holds saves" :
         port > 0 && ROM_PARAMS.title_pak == TITLE_PAK_MEMORY ? "this game saves to controller 1" :
         "for this game");
}

void pak_choice_option(unsigned port, const char *option, bool running)
{
   const bool was_automatic = slots[port].automatic;

   slots[port].automatic = !strcmp(option, "auto");
   if (!slots[port].automatic)
      pak_choice_plug(port, !strcmp(option, "rumble") ? PLUGIN_RAW : !strcmp(option, "memory") ? PLUGIN_MEMPAK :
            !strcmp(option, "transfer") ? PLUGIN_TRANSFER_PAK : PLUGIN_NONE);
   else if (running && !was_automatic)
      choose(port);
}

void pak_choice_start(void)
{
   unsigned port;

   for (port = 0; port < 4; ++port)
      if (slots[port].automatic)
         choose(port);
}

/* A loaded state goes on with the paks it was made with: a game may not look
 * for one that comes, and may lose a save to one that goes. States of cores
 * that did not save the paks count as made without, which was the default,
 * unless the pak holds saves. A Memory Pak that goes although a reset would plug
 * it in is worth a warning. */
void pak_choice_state_loaded(const struct game_controller *controllers)
{
   char gone[8] = "", text[64];
   unsigned port;

   for (port = 0; port < 4; ++port)
   {
      const struct game_controller *cont = &controllers[port];
      const int pak = !cont->pak_known ? (pak_choice_holds_saves(port) ? PLUGIN_MEMPAK : PLUGIN_NONE) :
         cont->slot == PAK_MEM ? PLUGIN_MEMPAK : cont->slot == PAK_RUMBLE ? PLUGIN_RAW : PLUGIN_NONE;

      if (!slots[port].automatic || pak == slots[port].pak)
         continue;
      if (slots[port].pak == PLUGIN_MEMPAK && title_choice(port) == PLUGIN_MEMPAK)
         snprintf(gone + strlen(gone), sizeof(gone) - strlen(gone), "%s%u", *gone ? "," : "", port + 1);
      plug_automatic(port, pak, "as in the savestate");
   }
   if (*gone)
   {
      snprintf(text, sizeof(text), "No Memory Pak in controller %s: reset to plug it back in", gone);
      pak_choice_warn(text);
   }
}

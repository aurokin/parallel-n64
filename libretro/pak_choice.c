#include "pak_choice.h"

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
static void choose(unsigned port)
{
   if (pak_choice_holds_saves(port))
      plug_automatic(port, PLUGIN_MEMPAK, "it holds saves");
   else if (port > 0 && ROM_PARAMS.title_pak == TITLE_PAK_MEMORY)
      plug_automatic(port, PLUGIN_NONE, "this game saves to controller 1");
   else
      plug_automatic(port, ROM_PARAMS.title_pak == TITLE_PAK_MEMORY ? PLUGIN_MEMPAK :
            ROM_PARAMS.title_pak == TITLE_PAK_RUMBLE ? PLUGIN_RAW : PLUGIN_NONE, "for this game");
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
 * unless the pak holds saves. */
void pak_choice_state_loaded(const struct game_controller *controllers)
{
   bool lost_saves = false;
   unsigned port;

   for (port = 0; port < 4; ++port)
   {
      const struct game_controller *cont = &controllers[port];
      const int pak = !cont->pak_known ? (pak_choice_holds_saves(port) ? PLUGIN_MEMPAK : PLUGIN_NONE) :
         cont->slot == PAK_MEM ? PLUGIN_MEMPAK : cont->slot == PAK_RUMBLE ? PLUGIN_RAW : PLUGIN_NONE;

      if (!slots[port].automatic || pak == slots[port].pak)
         continue;
      if (slots[port].pak == PLUGIN_MEMPAK && ROM_PARAMS.title_pak == TITLE_PAK_MEMORY)
         lost_saves = true;
      plug_automatic(port, pak, "as in the savestate");
   }
   if (lost_saves)
      pak_choice_warn("No Controller Pak in this state: reset the game to save to one");
}

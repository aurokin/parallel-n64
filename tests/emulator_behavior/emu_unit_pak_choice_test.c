/* The paks a game finds in its controllers: the player's choice, or what
 * Automatic picks at the start, at a reset, and after a savestate. */
#undef NDEBUG
#include <assert.h>
#include <string.h>

#include "api/m64p_plugin.h"
#include "main/rom.h"
#include "pak_choice.h"
#include "si/game_controller.h"
#include "si/pif.h"

rom_params ROM_PARAMS;
static struct game_controller pads[4];
static uint8_t storage[4][MEMPAK_SIZE];
static int plugged[4];
static bool saves_in[4];
static unsigned ports[4] = {0, 1, 2, 3}, plugs, warnings;
static char warning[64];

void DebugMessage(int level, const char *message, ...) { (void)level; (void)message; }
void transferpak_read_command(struct transferpak *pak, uint16_t address, uint8_t *data, size_t size)
{ (void)pak; (void)address; (void)data; (void)size; assert(0); }
void transferpak_write_command(struct transferpak *pak, uint16_t address, const uint8_t *data, size_t size)
{ (void)pak; (void)address; (void)data; (void)size; assert(0); }
void poweron_transferpak(struct transferpak *pak) { (void)pak; }

void pak_choice_plug(unsigned port, int pak) { plugged[port] = pak; ++plugs; }
bool pak_choice_holds_saves(unsigned port) { return saves_in[port]; }
void pak_choice_log(unsigned port, int pak, const char *reason) { (void)port; (void)pak; (void)reason; }
void pak_choice_warn(const char *text)
{
   /* RetroArch's plain text display fits 62 characters. */
   assert(strlen(text) <= 62);
   strcpy(warning, text);
   ++warnings;
}

static int is_connected(void *port, enum pak_type *pak)
{
   const int plug = plugged[*(unsigned *)port];
   *pak = plug == PLUGIN_MEMPAK ? PAK_MEM : plug == PLUGIN_RAW ? PAK_RUMBLE : PAK_NONE;
   return CONT_JOYPAD;
}

static void options(const char *option, bool running)
{
   unsigned i;
   for (i = 0; i < 4; ++i) pak_choice_option(i, option, running);
}

static void start(const char *option, enum title_pak title)
{
   unsigned i;
   ROM_PARAMS.title_pak = title;
   memset(saves_in, 0, sizeof(saves_in));
   warnings = 0;
   options(option, false);
   pak_choice_start();
   for (i = 0; i < 4; ++i)
   {
      init_game_controller(&pads[i], &ports[i], is_connected, NULL, NULL, NULL, storage[i], NULL, NULL);
      poweron_game_controller(&pads[i]);
   }
}

static void save_state(struct game_controller *state)
{
   unsigned i;
   for (i = 0; i < 4; ++i) game_controller_look(&pads[i]);
   memcpy(state, pads, sizeof(pads));
}

static void load_state(const struct game_controller *state)
{
   memcpy(pads, state, sizeof(pads));
   pak_choice_state_loaded(pads);
}

int main(void)
{
   struct game_controller empty[4], old[4], now[4];

   start("auto", TITLE_PAK_MEMORY);
   assert(plugged[0] == PLUGIN_MEMPAK);
   /* The other controllers get none, unless theirs holds saves. */
   assert(plugged[1] == PLUGIN_NONE && plugged[2] == PLUGIN_NONE && plugged[3] == PLUGIN_NONE);
   saves_in[2] = true;
   pak_choice_start();
   assert(plugged[0] == PLUGIN_MEMPAK && plugged[1] == PLUGIN_NONE && plugged[2] == PLUGIN_MEMPAK);
   start("auto", TITLE_PAK_RUMBLE);
   assert(plugged[0] == PLUGIN_RAW && plugged[3] == PLUGIN_RAW);
   /* The player's own choice holds on every controller, whatever the title
    * wants and whichever pak holds saves. */
   for (unsigned title = TITLE_PAK_NONE; title <= TITLE_PAK_RUMBLE; ++title)
   {
      static const struct { const char *option; int pak; } own[] = {
         { "memory", PLUGIN_MEMPAK }, { "rumble", PLUGIN_RAW }, { "empty", PLUGIN_NONE } };
      for (unsigned i = 0; i < 3; ++i)
      {
         start(own[i].option, (enum title_pak)title);
         saves_in[0] = saves_in[3] = true;
         pak_choice_start();
         for (unsigned port = 0; port < 4; ++port)
            assert(plugged[port] == own[i].pak);
      }
   }
   /* A pak with saves is never swapped for the title's. */
   start("auto", TITLE_PAK_RUMBLE);
   saves_in[1] = true;
   pak_choice_start();
   assert(plugged[0] == PLUGIN_RAW && plugged[1] == PLUGIN_MEMPAK);
   start("auto", TITLE_PAK_NONE);
   assert(plugged[0] == PLUGIN_NONE);
   save_state(empty);

   /* A state keeps the paks it was made with, and says so once if the game
    * cannot save then. Run-ahead saves and loads every frame. */
   start("auto", TITLE_PAK_MEMORY);
   load_state(empty);
   assert(plugged[0] == PLUGIN_NONE && warnings == 1);
   plugs = 0;
   save_state(now);
   load_state(now);
   assert(plugged[0] == PLUGIN_NONE && warnings == 1 && plugs == 0);
   pak_choice_start();
   assert(plugged[0] == PLUGIN_MEMPAK);

   /* A state that does not say was made without paks, unless one has saves. */
   memcpy(old, empty, sizeof(old));
   old[0].pak_known = old[1].pak_known = 0;
   saves_in[1] = true;
   load_state(old);
   assert(plugged[0] == PLUGIN_NONE && plugged[1] == PLUGIN_MEMPAK);

   /* The warning names each controller whose pak a reset brings back, also in
    * a game that has another save. A pak that stays is not named. */
   start("auto", TITLE_PAK_MEMORY);
   save_state(now);
   saves_in[1] = true;
   pak_choice_start();
   load_state(now);
   assert(plugged[0] == PLUGIN_MEMPAK && plugged[1] == PLUGIN_NONE && warnings == 1);
   assert(!strcmp(warning, "No Memory Pak in controller 2: reset to plug it back in"));
   start("auto", TITLE_PAK_RUMBLE);
   save_state(now);
   memset(saves_in, true, sizeof(saves_in));
   pak_choice_start();
   load_state(now);
   assert(plugged[0] == PLUGIN_RAW && warnings == 1 && strstr(warning, "controller 1,2,3,4:"));
   pak_choice_start();
   assert(plugged[0] == PLUGIN_MEMPAK && plugged[3] == PLUGIN_MEMPAK);

   /* No state changes the player's own choice. A change to Automatic during
    * the game brings the title's pak after a load as well, and stays when a
    * state is saved and loaded before the game's next joybus command. */
   start("rumble", TITLE_PAK_MEMORY);
   load_state(empty);
   assert(plugged[0] == PLUGIN_RAW);
   start("empty", TITLE_PAK_MEMORY);
   save_state(now);
   load_state(now);
   assert(plugged[0] == PLUGIN_NONE && warnings == 0);
   options("auto", true);
   assert(plugged[0] == PLUGIN_MEMPAK);
   save_state(now);
   load_state(now);
   assert(plugged[0] == PLUGIN_MEMPAK && warnings == 0);
   /* An unrelated option change leaves the slot alone. */
   load_state(empty);
   options("auto", true);
   assert(plugged[0] == PLUGIN_NONE);

   options("transfer", true);
   assert(plugged[0] == PLUGIN_TRANSFER_PAK);
   return 0;
}

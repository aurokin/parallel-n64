/* Which pak is in each controller's slot: the one the player chose, or the
 * one Automatic picks for the game. */
#ifndef PAK_CHOICE_H
#define PAK_CHOICE_H

#include <boolean.h>

struct game_controller;

/* The option's value for a port. While a game runs, a change takes effect at
 * once; before that, Automatic waits for pak_choice_start(). */
void pak_choice_option(unsigned port, const char *option, bool running);

/* A game starts or is reset, with its save file loaded. */
void pak_choice_start(void);

/* A savestate was loaded into these four controllers. */
void pak_choice_state_loaded(const struct game_controller *controllers);

/* Provided by libretro.c. `pak` is a PLUGIN_ value of m64p_plugin.h. */
void pak_choice_plug(unsigned port, int pak);
bool pak_choice_holds_saves(unsigned port);
void pak_choice_log(unsigned port, int pak, const char *reason);
void pak_choice_warn(const char *text);

#endif

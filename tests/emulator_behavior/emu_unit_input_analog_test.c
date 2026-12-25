#include "plugin/emulate_game_controller_via_input_plugin.h"
#include "api/m64p_plugin.h"
#include <libretro.h>
#include <stdio.h>
#include <stdlib.h>

static bool environment(unsigned command, void *data)
{
   (void)command;
   (void)data;
   return false;
}

retro_environment_t environ_cb = environment;
struct retro_rumble_interface rumble;
int pad_pak_types[4];
int pad_present[4];
int astick_deadzone;
int astick_sensitivity = 100;
int astick_snap_active;
int astick_snap_max_angle;
int astick_snap_min_displacement_percent;
m64p_rom_header ROM_HEADER;
bool alternate_mapping;
CONTROL Controls[4];
void CALL inputInitiateControllers(CONTROL_INFO info);
void inputSetPresent(unsigned port, int present);
void input_collect_mouse_motion(void);
void input_set_motor(unsigned port, bool on);
void input_motor_loaded(unsigned port, bool on);

static int16_t stick_x, stick_y;
static int16_t mouse_x;
static unsigned held; /* bit n: RetroPad button n */

static int16_t input_state(unsigned port, unsigned device, unsigned index, unsigned id)
{
   (void)port;
   if (device == RETRO_DEVICE_MOUSE)
      return id == RETRO_DEVICE_ID_MOUSE_X ? mouse_x : 0;
   if (device == RETRO_DEVICE_JOYPAD)
      return held >> id & 1;
   if (device != RETRO_DEVICE_ANALOG || index != RETRO_DEVICE_INDEX_ANALOG_LEFT)
      return 0;
   return id == RETRO_DEVICE_ID_ANALOG_X ? stick_x : stick_y;
}

retro_input_state_t input_cb = input_state;

static void check_axes(int16_t x, int16_t y, int expected_x, int expected_y)
{
   int channel = 0;
   BUTTONS keys;
   stick_x = x;
   stick_y = y;
   keys.Value = egcvip_get_input(&channel);
   if (keys.X_AXIS != expected_x || keys.Y_AXIS != expected_y)
   {
      fprintf(stderr, "stick (%d,%d): expected (%d,%d), got (%d,%d)\n",
            x, y, expected_x, expected_y, keys.X_AXIS, keys.Y_AXIS);
      exit(1);
   }
}

static BUTTONS hold(unsigned buttons)
{
   int channel = 0;
   BUTTONS keys;
   held = buttons;
   keys.Value = egcvip_get_input(&channel);
   held = 0;
   return keys;
}

static void expect(int condition, const char *what)
{
   if (condition)
      return;
   fprintf(stderr, "%s\n", what);
   exit(1);
}

/* Buttons that a hand cannot hold together on the hardware, or that the
 * controller itself acts on. */
static void check_buttons(void)
{
   const unsigned l = 1u << RETRO_DEVICE_ID_JOYPAD_L, r = 1u << RETRO_DEVICE_ID_JOYPAD_R;
   const unsigned start = 1u << RETRO_DEVICE_ID_JOYPAD_START, left = 1u << RETRO_DEVICE_ID_JOYPAD_LEFT;
   const unsigned right = 1u << RETRO_DEVICE_ID_JOYPAD_RIGHT, up = 1u << RETRO_DEVICE_ID_JOYPAD_UP;
   BUTTONS keys = hold(left | right | up);

   expect(!keys.L_DPAD && !keys.R_DPAD && keys.U_DPAD, "left and right together are neither");

   stick_x = INT16_MAX;
   keys = hold(l | start);
   expect(keys.L_TRIG && keys.START_BUTTON && !keys.Reserved2 && keys.X_AXIS == 80, "L and Start are buttons");
   keys = hold(l | r | start);
   expect(keys.L_TRIG && keys.R_TRIG && !keys.START_BUTTON && keys.Reserved2 && keys.X_AXIS == 0,
         "L, R and Start reset the controller");
   stick_x = 0;
}

/* Every frame's motion reaches the game once, however often it reads. */
static void check_mouse(void)
{
   Controls[0].Present = 2;
   mouse_x = 5;
   input_collect_mouse_motion();
   input_collect_mouse_motion();
   expect(hold(0).X_AXIS == 10, "two frames of motion in one read");
   expect(hold(0).X_AXIS == 0, "a second read in the same frame sees no motion");
   mouse_x = 200;
   input_collect_mouse_motion();
   expect(hold(0).X_AXIS == 127, "fast motion stops at the largest value");
   Controls[0].Present = 1;
}

static unsigned motor_calls;
static uint16_t strong[4], weak[4];

static bool set_rumble(unsigned port, enum retro_rumble_effect effect, uint16_t strength)
{
   ++motor_calls;
   *(effect == RETRO_RUMBLE_STRONG ? &strong[port] : &weak[port]) = strength;
   return true;
}

/* A loaded state changes a motor only where it runs and should not, or the
 * other way round: Run-Ahead loads one in every frame. */
static void check_motor(void)
{
   unsigned i, before;

   rumble.set_rumble_state = set_rumble;
   Controls[1].Plugin = PLUGIN_RAW;
   input_set_motor(1, true);
   expect(strong[1] == 0xffff && weak[1] == 0xffff, "the game starts the motor");
   before = motor_calls;
   for (i = 0; i < 60; ++i)
      input_motor_loaded(1, true);
   expect(motor_calls == before, "a motor that goes on is left alone");
   input_motor_loaded(1, false);
   expect(strong[1] == 0 && weak[1] == 0, "a state from a quiet moment stops it");
   input_motor_loaded(1, true);
   expect(strong[1] == 0xffff, "a state from a rumble starts it");
   Controls[1].Plugin = PLUGIN_MEMPAK;
   input_motor_loaded(1, true);
   expect(strong[1] == 0, "but not without a Rumble Pak");
   expect(strong[0] == 0 && strong[2] == 0, "the other controllers stay quiet");
   rumble.set_rumble_state = NULL;
}

int main(void)
{
   CONTROL_INFO info = {0};
   pad_present[0] = pad_present[1] = 1;
   info.Controls = Controls;
   inputInitiateControllers(info);
   /* A port emptied for the next game is still empty once that game starts. */
   inputSetPresent(1, 0);
   expect(!Controls[1].Present, "the port is empty now");
   inputInitiateControllers(info);
   expect(!Controls[1].Present && Controls[0].Present == 1, "and in the next game");

   /* Exercise the production callback-to-N64 conversion, including the one
    * corner whose squared int16 axes overflow a signed 32-bit sum. */
   check_axes(INT16_MIN, INT16_MIN, -80, 80);
   check_axes(INT16_MIN, INT16_MAX, -80, -80);
   check_axes(INT16_MAX, INT16_MIN, 80, 80);
   check_axes(INT16_MAX, INT16_MAX, 80, -80);
   check_axes(INT16_MIN, 0, -80, 0);
   check_axes(0, INT16_MIN, 0, 80);
   check_axes(INT16_MAX, 0, 80, 0);
   check_axes(0, INT16_MAX, 0, -80);
   check_axes(0, 0, 0, 0);
   check_axes(-23000, -23000, -56, 56);

   check_buttons();
   check_mouse();
   check_motor();

   astick_sensitivity = 200;
   check_axes(INT16_MAX, 0, 127, 0);
   check_axes(INT16_MIN, 0, -127, 0);
   check_axes(0, INT16_MIN, 0, 127);
   astick_sensitivity = 100;

   astick_deadzone = 4096;
   check_axes(-1024, -1024, 0, 0);
   check_axes(4096, 0, 0, 0);
   check_axes(INT16_MIN, 0, -80, 0);
   check_axes(INT16_MIN, INT16_MIN, -83, 83);
   puts("production analog conversion passed");
   return 0;
}

/* Exercise the libretro entry points with a small stand-in for the machine
 * state. Every save here happens at the same emulated clock. */
#undef NDEBUG
#include <assert.h>
#include "../../libretro/libretro.c"

struct device g_dev;
struct save_writes save_writes;
static int context;
static unsigned char machine;
static unsigned char a[128], b[128];

static bool environment(unsigned command, void *data)
{
   if (command == (72 | RETRO_ENVIRONMENT_EXPERIMENTAL) && context >= 0)
      *(int *)data = context;
   else if (command == RETRO_ENVIRONMENT_GET_AUDIO_VIDEO_ENABLE)
      *(int *)data = 4; /* Fast states, including netplay on older RetroArch. */
   else
      return false;
   return true;
}

size_t savestates_get_m64p_size(void) { return sizeof(a); }
int savestates_save_m64p(unsigned char *data, size_t size)
{
   memset(data, 0, size);
   data[0] = machine;
   return 1;
}
int savestates_load_m64p(const unsigned char *data, size_t size)
{
   if (size < sizeof(a))
      return 0;
   machine = data[0];
   return 1;
}
mclock_t master_clock_now(void) { return 4646; }
void game_controller_look(struct game_controller *c) { (void)c; }
void audio_state_loaded_libretro(void) {}
void audio_record(char t, uint32_t x, uint32_t y, const int16_t *s, size_t n)
{ (void)t; (void)x; (void)y; (void)s; (void)n; }
void pak_choice_state_loaded(const struct game_controller *c) { (void)c; }
void input_motor_loaded(unsigned port, bool on) { (void)port; (void)on; }

static void peer_load(int mode)
{
   context = mode;
   machine = 1;
   saved_memory.sram[0] = 0xa1;
   assert(retro_serialize(a, sizeof(a)));
   saved_memory.sram[0] = 0xb2;
   a[0] = 2; /* A peer resync replaces the local state in its original slot. */
   assert(retro_unserialize(a, sizeof(a)));
   assert(machine == 2 && saved_memory.sram[0] == 0xb2);
}

int main(void)
{
   initializing = false;
   environ_cb = environment;
   peer_load(-1); /* No context query, fast flag set, Run-Ahead off. */
   peer_load(3);  /* Explicit netplay context. */

   context = 1;
   saved_memory.sram[0] = 0xa1;
   assert(retro_serialize(a, sizeof(a)));
   saved_memory.sram[0] = 0xb2;
   assert(retro_unserialize(a, sizeof(a)));
   assert(saved_memory.sram[0] == 0xa1);

   /* Identical machine states, different saves. B now occupies A's slot. */
   saved_memory.sram[0] = 0xb2;
   assert(retro_serialize(b, sizeof(b)));
   memcpy(a, b, sizeof(a));
   saved_memory.sram[0] = 0xc3;
   assert(retro_unserialize(a, sizeof(a)));
   assert(saved_memory.sram[0] == 0xb2);

   context = 0;
   assert(retro_serialize(a, sizeof(a)));
   context = 1;
   saved_memory.sram[0] = 0xc3;
   assert(retro_unserialize(a, sizeof(a)));
   assert(saved_memory.sram[0] == 0xc3);
   ahead_saves_clear();
   return 0;
}

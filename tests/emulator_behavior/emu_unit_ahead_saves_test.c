/* The save memory that accompanies RetroArch's internal states. */
#undef NDEBUG
#include <assert.h>
#include <string.h>
#include <time.h>

#include "ahead_saves.h"
#include "libretro_memory.h"
#include "main/device.h"
#include "main/main.h"
#include "main/savestates.h"

struct device g_dev;
struct save_writes save_writes;
save_memory_data saved_memory;

void DebugMessage(int level, const char *format, ...) { (void)level; (void)format; }

static int context = 1, legacy_flags;
static unsigned char buffers[12][SAVESTATE_REPLAY_TAG_OFFSET + sizeof(uint32_t)];

static bool environment(unsigned command, void *data)
{
   if (command == (72 | RETRO_ENVIRONMENT_EXPERIMENTAL) && context >= 0)
      *(int *)data = context;
   else if (command == RETRO_ENVIRONMENT_GET_AUDIO_VIDEO_ENABLE)
      *(int *)data = legacy_flags;
   else
      return false;
   return true;
}

static void keep(unsigned i, int64_t t)
{
   assert(ahead_saves_keep(environment, buffers[i], t));
}

static void back(unsigned i, int64_t t)
{
   ahead_saves_back(environment, buffers[i], t);
}

/* A game picks the first free directory entry. Running the frame again
 * must find the same free entry, even with a note already on the pak. */
static void make_note(void)
{
   uint8_t *directory = saved_memory.mempack[0] + 0x300;
   unsigned i;
   for (i = 0; i < 16; ++i)
      if (!directory[i * 32 + 7])
      {
         directory[i * 32 + 7] = 6;
         ++save_writes.paks[0];
         return;
      }
   assert(0);
}

static void run_ahead(void)
{
   uint8_t *directory = saved_memory.mempack[0] + 0x300;
   directory[7] = 5;
   keep(0, 100);
   make_note();
   back(0, 100);
   make_note();
   assert(directory[7] == 5 && directory[39] == 6 && directory[71] == 0);
   assert(save_writes.paks[0] == 1);
   keep(0, 200);
   saved_memory.mempack[3][0x7fff] = 1;
   saved_memory.eeprom[0x7ff] = 1;
   saved_memory.sram[0x7fff] = 1;
   saved_memory.flashram[0x1ffff] = 1;
   back(0, 200);
   assert(!saved_memory.mempack[3][0x7fff] && !saved_memory.eeprom[0x7ff]);
   assert(!saved_memory.sram[0x7fff] && !saved_memory.flashram[0x1ffff]);
   assert(directory[39] == 6);
}

static const struct tm *host_time(void *unused)
{
   static struct tm now;
   (void)unused;
   now.tm_year = 126;
   now.tm_mday = 1;
   return &now;
}

static void devices(void)
{
   static uint8_t rom[32768], gb[GB_CART_MAX_SAVE];
   struct gb_cart *cart = &g_dev.si.pif.controllers[0].transferpak.gb_cart;
   struct af_rtc *rtc = &g_dev.si.pif.af_rtc;
   uint8_t stop[13] = { 10, 1, 8, 0, 0, 4 };
   uint8_t start[13] = { 10, 1, 8, 0, 3, 0 };
   int64_t stopped;

   rom[0x147] = 0x10; /* MBC3 with RAM and clock */
   rom[0x149] = 3;
   assert(!init_gb_cart(cart, rom, sizeof(rom), gb));
   init_af_rtc(rtc, NULL, host_time);
   rtc->saved_offset = saved_memory.sram;
   af_rtc_write_command(rtc, stop);
   stopped = rtc->stopped_at;
   g_dev.pi.flashram.page_buf[127] = 9;
   keep(0, 300);
   af_rtc_write_command(rtc, start);
   rtc->stopped_at = 0;
   cart->ram[0] = cart->clock[GB_CLOCK_SIZE - 1] = 1;
   /* A load normally rebuilds the page from its source in RDRAM, which
    * the game was free to reuse after the page DMA. */
   g_dev.pi.flashram.page_buf[127] = 0;
   back(0, 300);
   assert(rtc->control[0] == 0 && rtc->control[1] == 4);
   assert(stopped && rtc->stopped_at == stopped);
   assert(!cart->ram[0] && !cart->clock[GB_CLOCK_SIZE - 1]);
   assert(g_dev.pi.flashram.page_buf[127] == 9);
}

/* Input changes on successive frames. Replay the last twelve frames,
 * replacing their states with new ones at the same emulated times. */
static void preemptive_frames(void)
{
   unsigned i, j;
   for (i = 0; i < 12; ++i)
   {
      saved_memory.eeprom[0] = i;
      keep(i, i);
   }
   for (i = 0; i < 36; ++i)
   {
      back(i % 12, i);
      assert(saved_memory.eeprom[0] == i * 2);
      for (j = 1; j <= 12; ++j)
      {
         saved_memory.eeprom[0] = i + j + i + 1;
         keep((i + j) % 12, i + j);
      }
   }
}

static void other_states(void)
{
   int other;
   for (other = 0; other <= 3; ++other)
   {
      if (other == 1)
         continue;
      context = 1;
      keep(0, 400);
      saved_memory.sram[0] = 2;
      back(1, 400); /* another buffer */
      back(0, 401); /* another time */
      assert(saved_memory.sram[0] == 2);
      context = other; /* player, rewind, second instance or netplay */
      legacy_flags = 4;
      keep(0, 400);
      saved_memory.sram[0] = 3;
      back(0, 400);
      assert(saved_memory.sram[0] == 3);
      context = 1;
      back(0, 400);
      assert(saved_memory.sram[0] == 3);
   }
   context = -1; /* no GET_SAVESTATE_CONTEXT */
   legacy_flags = 4;
   keep(0, 500);
   saved_memory.sram[0] = 4;
   back(0, 500);
   assert(saved_memory.sram[0] == 4);
   context = 1;
   keep(0, 500);
   ahead_saves_clear();
   saved_memory.sram[0] = 5;
   back(0, 500);
   assert(saved_memory.sram[0] == 5);
}

int main(void)
{
   run_ahead();
   devices();
   preemptive_frames();
   other_states();
   return 0;
}

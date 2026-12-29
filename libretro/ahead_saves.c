#include "ahead_saves.h"

#include <stddef.h>
#include <stdlib.h>
#include <string.h>

#include "libretro_memory.h"
#include "main/device.h"
#include "main/main.h"
#include "main/savestates.h"

#ifndef RETRO_ENVIRONMENT_GET_SAVESTATE_CONTEXT
/* Not in the bundled libretro.h yet. */
#define RETRO_ENVIRONMENT_GET_SAVESTATE_CONTEXT (72 | RETRO_ENVIRONMENT_EXPERIMENTAL)
#endif

static bool same_instance(retro_environment_t environment)
{
   enum { RUNAHEAD_SAME_INSTANCE = 1 };
   int context = 0;

   /* The older fast-savestate flag also covers netplay. A peer can
    * replace a local state in the same buffer at the same clock. */
   return environment(RETRO_ENVIRONMENT_GET_SAVESTATE_CONTEXT, &context)
         && context == RUNAHEAD_SAME_INSTANCE;
}

/* RetroArch reuses one buffer for Run-Ahead, up to twelve for Preemptive
 * Frames. Keep a copy per buffer, most recently saved first. No pointers or
 * save memory go into the state itself. The 64DD disk is too large to copy
 * every frame. */
enum { BUFFERS = 12 };
struct snapshot
{
   uintptr_t buffer;
   uint32_t tag;
   int64_t time;
   struct save_writes writes;
   uint8_t memory[offsetof(save_memory_data, disk)];
   uint8_t page[FLASHRAM_PAGE_SIZE];
   uint8_t control[2];
   int64_t stopped_at;
   uint8_t gb[GB_CART_MAX_SAVE];
};
static struct snapshot *copies[BUFFERS];
static uint32_t last_tag;

void ahead_saves_clear(void)
{
   unsigned i;
   for (i = 0; i < BUFFERS; ++i)
   {
      free(copies[i]);
      copies[i] = NULL;
   }
}

bool ahead_saves_keep(retro_environment_t environment, void *buffer, int64_t time)
{
   const struct af_rtc *rtc = &g_dev.si.pif.af_rtc;
   const struct gb_cart *cart = &g_dev.si.pif.controllers[0].transferpak.gb_cart;
   struct snapshot *copy;
   unsigned i;

   if (!same_instance(environment))
      return true;

   for (i = 0; i < BUFFERS - 1 && copies[i] && copies[i]->buffer != (uintptr_t)buffer; ++i)
      ;
   copy = copies[i];
   if (!copy && !(copy = (struct snapshot *)malloc(sizeof(*copy))))
      return false; /* No speculative frames without a way back. */
   memmove(copies + 1, copies, i * sizeof(*copies));
   copies[0] = copy;
   copy->buffer = (uintptr_t)buffer;
   /* A frontend may move a state to another buffer. Match the contents
    * on load, using the address only to reuse storage on save. Zero is
    * reserved for ordinary states. */
   if (++last_tag == 0)
      ++last_tag;
   copy->tag = last_tag;
   memcpy((uint8_t *)buffer + SAVESTATE_REPLAY_TAG_OFFSET, &copy->tag, sizeof(copy->tag));
   copy->time = time;
   copy->writes = save_writes;
   memcpy(copy->memory, &saved_memory, sizeof(copy->memory));
   /* The chip may still hold a page whose source in RDRAM has changed. */
   memcpy(copy->page, g_dev.pi.flashram.page_buf, sizeof(copy->page));
   /* Animal Forest's clock offset is in SRAM, its stop and protection
    * registers are on the device. */
   memcpy(copy->control, rtc->control, sizeof(copy->control));
   copy->stopped_at = rtc->stopped_at;
   if (cart->ram)
      memcpy(copy->gb, cart->ram, gb_cart_save_size(cart));
   return true;
}

void ahead_saves_back(retro_environment_t environment, const void *buffer, int64_t time)
{
   struct af_rtc *rtc = &g_dev.si.pif.af_rtc;
   struct gb_cart *cart = &g_dev.si.pif.controllers[0].transferpak.gb_cart;
   uint32_t tag;
   unsigned i;

   if (!same_instance(environment))
   {
      /* A player load or rewind starts a new timeline. */
      ahead_saves_clear();
      return;
   }
   memcpy(&tag, (const uint8_t *)buffer + SAVESTATE_REPLAY_TAG_OFFSET, sizeof(tag));
   for (i = 0; i < BUFFERS && copies[i]; ++i)
   {
      const struct snapshot *copy = copies[i];
      if (copy->tag != tag || copy->time != time)
         continue;
      save_writes = copy->writes;
      memcpy(&saved_memory, copy->memory, sizeof(copy->memory));
      memcpy(g_dev.pi.flashram.page_buf, copy->page, sizeof(copy->page));
      memcpy(rtc->control, copy->control, sizeof(copy->control));
      rtc->stopped_at = copy->stopped_at;
      if (cart->ram)
         memcpy(cart->ram, copy->gb, gb_cart_save_size(cart));
      return;
   }
}

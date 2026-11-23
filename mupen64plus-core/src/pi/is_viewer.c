/* * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * *
 *   ParaLLEish - is_viewer.c                                              *
 *                                                                         *
 *   This program is free software; you can redistribute it and/or modify  *
 *   it under the terms of the GNU General Public License as published by  *
 *   the Free Software Foundation; either version 2 of the License, or     *
 *   (at your option) any later version.                                   *
 * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * */

#include "is_viewer.h"

#include <stdlib.h>
#include <string.h>

#include "pi_controller.h"
#include "../api/callbacks.h"
#include "../api/m64p_types.h"
#include "../r4300/cp0.h"
#include "../r4300/interrupt.h"

int is_viewer_requested(size_t rom_size)
{
   const char *env = getenv("PARALLEL_N64_ISVIEWER");

   if (env == NULL || env[0] == '\0' || strcmp(env, "0") == 0)
      return 0;
   /* Cartridge ROM starts at PI address 0x10000000. */
   return rom_size <= IS_VIEWER_ADDR - UINT32_C(0x10000000);
}

void poweron_is_viewer(struct is_viewer* viewer)
{
   memset(viewer, 0, sizeof(*viewer));
}

static void flush_line(struct is_viewer* viewer, const char* prefix)
{
   viewer->line[viewer->line_length] = '\0';
   DebugMessage(M64MSG_INFO, "%s %s", prefix, viewer->line);
   viewer->line_length = 0;
}

static void emit(struct is_viewer* viewer, uint32_t length)
{
   uint32_t i;

   if (length > IS_VIEWER_SIZE - IS_VIEWER_TEXT)
      length = IS_VIEWER_SIZE - IS_VIEWER_TEXT;

   for (i = 0; i < length; ++i)
   {
      uint32_t offset = IS_VIEWER_TEXT + i;
      char c = (char)(viewer->buffer[offset >> 2] >> (24 - 8 * (offset & 3)));

      if (c == '\n')
      {
         flush_line(viewer, "isviewer:");
         continue;
      }
      /* Only printable ASCII and tabs reach the log. */
      if (((unsigned char)c < 0x20 || (unsigned char)c > 0x7e) && c != '\t')
         c = '?';
      viewer->line[viewer->line_length++] = c;
      if (viewer->line_length == IS_VIEWER_LINE_MAX)
         flush_line(viewer, "isviewer+");
   }
}

int read_is_viewer(void* opaque, uint32_t address, uint32_t* value)
{
   struct pi_controller* pi = (struct pi_controller*)opaque;

   /* While a CPU write is in flight the PI bus echoes it, as for the ROM. */
   if ((pi->regs[PI_STATUS_REG] & (PI_STATUS_IO_BUSY | PI_STATUS_DMA_BUSY)) == PI_STATUS_IO_BUSY)
      *value = pi->cart_rom.last_write;
   else
      *value = pi->is_viewer.buffer[(address & (IS_VIEWER_SIZE - 1)) >> 2];

   return 0;
}

int write_is_viewer(void* opaque, uint32_t address, uint32_t value, uint32_t mask)
{
   struct pi_controller* pi = (struct pi_controller*)opaque;
   struct is_viewer* viewer = &pi->is_viewer;
   uint32_t offset          = address & (IS_VIEWER_SIZE - 1) & ~UINT32_C(3);

   pi->cart_rom.last_write = value & mask;
   if (!validate_pi_request(pi))
      return 0;

   /* The same IO timing as a cartridge ROM write, so PI polling behaves alike. */
   pi->regs[PI_STATUS_REG] |= PI_STATUS_IO_BUSY;
   cp0_update_count();
   add_interrupt_event(PI_INT, 0x1000);

   if (offset == IS_VIEWER_LENGTH_REG)
   {
      /* libdragon writes a byte count here. libultra treats the word as a
       * write pointer and reads the one at +0x04 as a read pointer; keeping
       * both at zero makes each of its prints start at the buffer again. */
      emit(viewer, value & mask);
      viewer->buffer[1] = 0;
      return 0;
   }

   viewer->buffer[offset >> 2] = (viewer->buffer[offset >> 2] & ~mask) | (value & mask);
   return 0;
}

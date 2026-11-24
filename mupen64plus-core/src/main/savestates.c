/* * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * *
 *   Mupen64plus - savestates.c                                            *
 *   Mupen64Plus homepage: http://code.google.com/p/mupen64plus/           *
 *   Copyright (C) 2012 CasualJames                                        *
 *   Copyright (C) 2009 Olejl Tillin9                                      *
 *   Copyright (C) 2008 Richard42 Tillin9                                  *
 *   Copyright (C) 2002 Hacktarux                                          *
 *                                                                         *
 *   This program is free software; you can redistribute it and/or modify  *
 *   it under the terms of the GNU General Public License as published by  *
 *   the Free Software Foundation; either version 2 of the License, or     *
 *   (at your option) any later version.                                   *
 *                                                                         *
 *   This program is distributed in the hope that it will be useful,       *
 *   but WITHOUT ANY WARRANTY; without even the implied warranty of        *
 *   MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the         *
 *   GNU General Public License for more details.                          *
 *                                                                         *
 *   You should have received a copy of the GNU General Public License     *
 *   along with this program; if not, write to the                         *
 *   Free Software Foundation, Inc.,                                       *
 *   51 Franklin Street, Fifth Floor, Boston, MA 02110-1301, USA.          *
 * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * */

#include <stdlib.h>
#include <string.h>
#include <stdint.h>

#define M64P_CORE_PROTOTYPES 1
#include "api/m64p_types.h"
#include "api/callbacks.h"
#include "api/m64p_config.h"
#include "api/config.h"

#include "savestates.h"
#include "device.h"
#include "main.h"
#include "rom.h"
#include "util.h"

#include "../ai/ai_controller.h"
#include "../memory/memory.h"
#include "../r4300/cp1.h"
#include "../r4300/interrupt.h"
#include "../pi/pi_controller.h"
#include "../plugin/plugin.h"
#include "../r4300/r4300_core.h"
#include "../rdp/rdp_core.h"
#include "../ri/ri_controller.h"
#include "../rsp/rsp_core.h"
#include "../rsp/rsp_state.h"
#include "../si/si_controller.h"
#include "../vi/vi_controller.h"
#include "osal/preproc.h"

static const char* savestate_magic = "M64+SAVE";
static const int savestate_latest_version = 0x00010000;  /* 1.0 */

#define GETARRAY(buff, type, count) \
    (to_little_endian_buffer(buff, sizeof(type),count), \
     buff += count*sizeof(type), \
     (type *)(buff-count*sizeof(type)))
#define COPYARRAY(dst, buff, type, count) \
    memcpy(dst, GETARRAY(buff, type, count), sizeof(type)*count)
#define GETDATA(buff, type) *GETARRAY(buff, type, 1)

#define PUTARRAY(src, buff, type, count) \
    memcpy(buff, src, sizeof(type)*count); \
    to_little_endian_buffer(buff, sizeof(type), count); \
    buff += count*sizeof(type);

#define PUTDATA(buff, type, value) \
    do { type x = value; PUTARRAY(&x, buff, type, 1); } while(0)

typedef struct savestate_writer
{
   unsigned char *data;
   size_t offset;
   size_t capacity;
} savestate_writer;

static int savestate_writer_put_array(savestate_writer *writer,
      const void *src, size_t type_size, size_t count)
{
   size_t bytes;

   if (count != 0 && type_size > SIZE_MAX / count)
      return 0;

   bytes = type_size * count;

   if (writer->offset > writer->capacity || bytes > writer->capacity - writer->offset)
      return 0;

   if (writer->data != NULL && bytes != 0)
   {
      unsigned char *dst = writer->data + writer->offset;
      memcpy(dst, src, bytes);
      to_little_endian_buffer(dst, type_size, count);
   }

   writer->offset += bytes;
   return 1;
}

#define WRITEARRAY(writer, src, type, count) \
   do { \
      if (!savestate_writer_put_array(writer, src, sizeof(type), count)) \
         return 0; \
   } while (0)

#define WRITEDATA(writer, type, value) \
   do { \
      type x = value; \
      WRITEARRAY(writer, &x, type, 1); \
   } while (0)

uint32_t (*savestate_rdp_noise_get)(void) = NULL;
void (*savestate_rdp_noise_set)(uint32_t) = NULL;

static const char rdp_trailer_magic[4] = { 'P', 'R', 'D', 'P' };
#define RDP_TRAILER_VERSION 1u
#define RDP_TRAILER_SIZE 12u

/* The queue already contains the next slice deadline. PRTS preserves the
 * position within that interval and the fractional issue clock. */
#define SLICE_CHUNK_SIZE 24u
void (*savestate_live_rdp_get)(unsigned char *) = NULL;
void (*savestate_live_rdp_set)(const unsigned char *) = NULL;
static size_t slice_chunk_size(void)
{
   if (!g_dev.sp.timeslice) return 0;
   return SLICE_CHUNK_SIZE + (savestate_live_rdp_get ? 12u + SAVESTATE_LIVE_RDP_PAYLOAD : 0);
}

static size_t rdp_trailer_size(void)
{
   return savestate_rdp_noise_get ? RDP_TRAILER_SIZE : 0;
}

void (*savestate_vi_state_get)(unsigned char *payload) = NULL;
void (*savestate_vi_state_set)(const unsigned char *payload) = NULL;

static const char vi_chunk_magic[4] = { 'P', 'R', 'V', 'I' };
#define VI_CHUNK_VERSION 1u
#define VI_CHUNK_SIZE (12u + SAVESTATE_VI_PAYLOAD)

static size_t vi_chunk_size(void)
{
   return savestate_vi_state_get ? VI_CHUNK_SIZE : 0;
}

void (*savestate_renderer_sync)(void) = NULL;
int (*savestate_dp_ingest_get)(unsigned char *payload) = NULL;
void (*savestate_dp_ingest_set)(const unsigned char *payload) = NULL;
void (*savestate_hidden_rdram_get)(unsigned char *packed, size_t size) = NULL;
void (*savestate_hidden_rdram_set)(const unsigned char *packed, size_t size) = NULL;

static const char dp_chunk_magic[4] = { 'P', 'R', 'D', 'C' };
#define DP_CHUNK_VERSION 1u
#define DP_CHUNK_SIZE (12u + SAVESTATE_DP_INGEST_PAYLOAD)
static const char hidden_chunk_magic[4] = { 'P', 'R', 'H', 'R' };
#define HIDDEN_CHUNK_VERSION 1u

static size_t dp_chunk_size(void)
{
   return savestate_dp_ingest_get ? DP_CHUNK_SIZE : 0;
}

size_t savestate_rdram_size = 0;

/* Fixed for a configuration: two hidden bits per halfword of the RDRAM in use
 * (the device's, or before it exists the configured size). */
static size_t hidden_payload_size(void)
{
   return (g_dev.ri.rdram.dram_size ? g_dev.ri.rdram.dram_size : savestate_rdram_size) / 8;
}

static size_t hidden_chunk_size(void)
{
   return savestate_hidden_rdram_get ? 12 + hidden_payload_size() : 0;
}

/* Trailer fields are little-endian on every host. */
static uint32_t read_le32(const unsigned char *p)
{
   return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static void write_le32(unsigned char *p, uint32_t v)
{
   p[0] = v & 0xff; p[1] = (v >> 8) & 0xff; p[2] = (v >> 16) & 0xff; p[3] = (v >> 24) & 0xff;
}

/* Trailers follow the event queue's terminator: first the fixed-size "PRDP"
 * noise seed (when the renderer provides one), then self-describing chunks
 * (tag, version, payload length, payload): "PRSP", then "PRVI", "PRDC" and
 * "PRHR" when the renderer provides them. Returns the offset of the first chunk after the queue
 * that starts at `queue`. */
static int all_zero(const unsigned char *p, size_t n)
{
   while (n--)
      if (*p++)
         return 0;
   return 1;
}

static size_t load_rdp_trailer(const unsigned char *queue, size_t remaining)
{
   size_t offset = 0;
   uint32_t version, value;
   while (offset + 4 <= remaining && memcmp(queue + offset, "\xff\xff\xff\xff", 4) != 0)
      offset += 8; /* event entries are (type, count) pairs */
   offset += 4;
   /* The queue section has a fixed size (EVENT_QUEUE_SAVE_SIZE): zeros follow
    * the terminator up to its end. States saved before that have their
    * trailers (or nothing) right after the terminator, never zeros. */
   if (offset < EVENT_QUEUE_SAVE_SIZE && EVENT_QUEUE_SAVE_SIZE <= remaining &&
         all_zero(queue + offset, EVENT_QUEUE_SAVE_SIZE - offset))
      offset = EVENT_QUEUE_SAVE_SIZE;
   if (offset + RDP_TRAILER_SIZE > remaining || memcmp(queue + offset, rdp_trailer_magic, 4) != 0)
      return offset;
   version = read_le32(queue + offset + 4);
   value = read_le32(queue + offset + 8);
   if (version == RDP_TRAILER_VERSION && savestate_rdp_noise_set)
      savestate_rdp_noise_set(value);
   return offset + RDP_TRAILER_SIZE;
}

/* The payload of the chunk with this tag, version and payload size among
 * `length` bytes of chunks, or NULL. Chunks with another tag, version or size
 * are skipped by their length; a length past the end ends the search, as
 * anything that is not a chunk (mupen64plus-next pads its queue) does. */
static const unsigned char *find_chunk_sized(const unsigned char *chunks, size_t length,
      const char tag[4], uint32_t version, uint32_t max_payload, uint32_t *payload_size)
{
   size_t offset = 0;
   while (offset + 12 <= length)
   {
      uint32_t size = read_le32(chunks + offset + 8);
      if (size > length - offset - 12)
         return NULL;
      if (memcmp(chunks + offset, tag, 4) == 0 &&
            read_le32(chunks + offset + 4) == version && size != 0 && size <= max_payload)
      {
         *payload_size = size;
         return chunks + offset + 12;
      }
      offset += 12 + size;
   }
   return NULL;
}

static const unsigned char *find_chunk(const unsigned char *chunks, size_t length,
      const char tag[4], uint32_t version, uint32_t payload_size)
{
   uint32_t size = 0;
   const unsigned char *payload = find_chunk_sized(chunks, length, tag, version, payload_size, &size);
   return payload && size == payload_size ? payload : NULL;
}

int savestates_load_m64p(const unsigned char *data, size_t size)
{
   char queue[1024];
   size_t remaining, chunks;
   int version;
   int i;
   uint32_t FCR31;
   uint32_t* cp0_regs = r4300_cp0_regs();
   unsigned char *curr = (unsigned char*)data; // < HACK

   /* Every section before the event queue is fixed-length; the queue
    * section is EVENT_QUEUE_SAVE_SIZE bytes, or in states saved before it
    * was fixed a variable tail ended by its terminator. No well-formed
    * state is therefore smaller than the fixed prefix plus the 4-byte
    * terminator. One entry gate bounds every read below — the magic
    * strncmp, the MD5 memcmp and the fixed-section GETDATA/COPYARRAY
    * reads never consult `size` — and the queue copy clamps its own
    * tail. Derive the minimum from the live writer rather than a
    * hardcoded constant so it tracks the format. */
   {
      size_t full = savestates_get_m64p_size();
      size_t qlen = EVENT_QUEUE_SAVE_SIZE + rdp_trailer_size() + RSP_TRAILER_SIZE +
         vi_chunk_size() + dp_chunk_size() + hidden_chunk_size() + slice_chunk_size();
      if (!data || full == 0 || qlen > full || size < full - qlen + 4)
         return 0;
      /* A legacy engine cannot resume a slice event. Check before touching
       * machine state. Idle prototype states have no such dependency. */
      size_t prefix = full - qlen;
      size_t offset = 0;
      while (offset + 8 <= size - prefix) {
         uint32_t type = read_le32(data + prefix + offset);
         if (type == UINT32_MAX) break;
         if (type == RSP_SLICE_INT && !g_dev.sp.timeslice) return 0;
         offset += 8;
      }
   }

   /* Read and check Mupen64Plus magic number. */
   if(strncmp((char *)curr, savestate_magic, 8)!=0)
      return 0;

   curr += 8;

   version = *curr++;
   version = (version << 8) | *curr++;
   version = (version << 8) | *curr++;
   version = (version << 8) | *curr++;

   if(version != 0x00010000)
      return 0;

   if (savestate_renderer_sync)
      savestate_renderer_sync();

   if(memcmp((char *)curr, ROM_SETTINGS.MD5, 32))
      return 0;

   curr += 32;

   /* Parse savestate */
   g_dev.ri.rdram.regs[RDRAM_CONFIG_REG] = GETDATA(curr, uint32_t);
   g_dev.ri.rdram.regs[RDRAM_DEVICE_ID_REG] = GETDATA(curr, uint32_t);
   g_dev.ri.rdram.regs[RDRAM_DELAY_REG] = GETDATA(curr, uint32_t);
   g_dev.ri.rdram.regs[RDRAM_MODE_REG] = GETDATA(curr, uint32_t);
   g_dev.ri.rdram.regs[RDRAM_REF_INTERVAL_REG] = GETDATA(curr, uint32_t);
   g_dev.ri.rdram.regs[RDRAM_REF_ROW_REG] = GETDATA(curr, uint32_t);
   g_dev.ri.rdram.regs[RDRAM_RAS_INTERVAL_REG] = GETDATA(curr, uint32_t);
   g_dev.ri.rdram.regs[RDRAM_MIN_INTERVAL_REG] = GETDATA(curr, uint32_t);
   g_dev.ri.rdram.regs[RDRAM_ADDR_SELECT_REG] = GETDATA(curr, uint32_t);
   g_dev.ri.rdram.regs[RDRAM_DEVICE_MANUF_REG] = GETDATA(curr, uint32_t);

   curr += 4; /* Padding from old implementation */
   g_dev.r4300.mi.regs[MI_INIT_MODE_REG] = GETDATA(curr, uint32_t);
   curr += 4; // Duplicate MI init mode flags from old implementation
   g_dev.r4300.mi.regs[MI_VERSION_REG] = GETDATA(curr, uint32_t);
   g_dev.r4300.mi.regs[MI_INTR_REG] = GETDATA(curr, uint32_t);
   g_dev.r4300.mi.regs[MI_INTR_MASK_REG] = GETDATA(curr, uint32_t);
   curr += 4; /* Padding from old implementation. */
   curr += 8; // Duplicated MI intr flags and padding from old implementation

   g_dev.pi.regs[PI_DRAM_ADDR_REG] = GETDATA(curr, uint32_t);
   g_dev.pi.regs[PI_CART_ADDR_REG] = GETDATA(curr, uint32_t);
   g_dev.pi.regs[PI_RD_LEN_REG] = GETDATA(curr, uint32_t);
   g_dev.pi.regs[PI_WR_LEN_REG] = GETDATA(curr, uint32_t);
   g_dev.pi.regs[PI_STATUS_REG] = GETDATA(curr, uint32_t);
   g_dev.pi.regs[PI_BSD_DOM1_LAT_REG] = GETDATA(curr, uint32_t);
   g_dev.pi.regs[PI_BSD_DOM1_PWD_REG] = GETDATA(curr, uint32_t);
   g_dev.pi.regs[PI_BSD_DOM1_PGS_REG] = GETDATA(curr, uint32_t);
   g_dev.pi.regs[PI_BSD_DOM1_RLS_REG] = GETDATA(curr, uint32_t);
   g_dev.pi.regs[PI_BSD_DOM2_LAT_REG] = GETDATA(curr, uint32_t);
   g_dev.pi.regs[PI_BSD_DOM2_PWD_REG] = GETDATA(curr, uint32_t);
   g_dev.pi.regs[PI_BSD_DOM2_PGS_REG] = GETDATA(curr, uint32_t);
   g_dev.pi.regs[PI_BSD_DOM2_RLS_REG] = GETDATA(curr, uint32_t);

   g_dev.sp.regs[SP_MEM_ADDR_REG] = GETDATA(curr, uint32_t);
   g_dev.sp.regs[SP_DRAM_ADDR_REG] = GETDATA(curr, uint32_t);
   g_dev.sp.regs[SP_RD_LEN_REG] = GETDATA(curr, uint32_t);
   g_dev.sp.regs[SP_WR_LEN_REG] = GETDATA(curr, uint32_t);
   curr += 4; /* Padding from old implementation. */
   g_dev.sp.regs[SP_STATUS_REG] = GETDATA(curr, uint32_t);
   curr += 16; // Duplicated SP flags and padding from old implementation
   g_dev.sp.regs[SP_DMA_FULL_REG] = GETDATA(curr, uint32_t);
   g_dev.sp.regs[SP_DMA_BUSY_REG] = GETDATA(curr, uint32_t);
   g_dev.sp.regs[SP_SEMAPHORE_REG] = GETDATA(curr, uint32_t);

   g_dev.sp.regs2[SP_PC_REG] = GETDATA(curr, uint32_t);
   g_dev.sp.regs2[SP_IBIST_REG] = GETDATA(curr, uint32_t);

   g_dev.si.regs[SI_DRAM_ADDR_REG]      = GETDATA(curr, uint32_t);
   g_dev.si.regs[SI_PIF_ADDR_RD64B_REG] = GETDATA(curr, uint32_t);
   g_dev.si.regs[SI_PIF_ADDR_WR64B_REG] = GETDATA(curr, uint32_t);
   g_dev.si.regs[SI_STATUS_REG]         = GETDATA(curr, uint32_t);

   g_dev.vi.regs[VI_STATUS_REG] = GETDATA(curr, uint32_t);
   g_dev.vi.regs[VI_ORIGIN_REG] = GETDATA(curr, uint32_t);
   g_dev.vi.regs[VI_WIDTH_REG] = GETDATA(curr, uint32_t);
   g_dev.vi.regs[VI_V_INTR_REG] = GETDATA(curr, uint32_t);
   g_dev.vi.regs[VI_CURRENT_REG] = GETDATA(curr, uint32_t);
   g_dev.vi.regs[VI_BURST_REG] = GETDATA(curr, uint32_t);
   g_dev.vi.regs[VI_V_SYNC_REG] = GETDATA(curr, uint32_t);
   g_dev.vi.regs[VI_H_SYNC_REG] = GETDATA(curr, uint32_t);
   g_dev.vi.regs[VI_LEAP_REG] = GETDATA(curr, uint32_t);
   g_dev.vi.regs[VI_H_START_REG] = GETDATA(curr, uint32_t);
   g_dev.vi.regs[VI_V_START_REG] = GETDATA(curr, uint32_t);
   g_dev.vi.regs[VI_V_BURST_REG] = GETDATA(curr, uint32_t);
   g_dev.vi.regs[VI_X_SCALE_REG] = GETDATA(curr, uint32_t);
   g_dev.vi.regs[VI_Y_SCALE_REG] = GETDATA(curr, uint32_t);
   g_dev.vi.delay = GETDATA(curr, unsigned int);

   gfx.viStatusChanged();
   gfx.viWidthChanged();

   g_dev.ri.regs[RI_MODE_REG]         = GETDATA(curr, uint32_t);
   g_dev.ri.regs[RI_CONFIG_REG]       = GETDATA(curr, uint32_t);
   g_dev.ri.regs[RI_CURRENT_LOAD_REG] = GETDATA(curr, uint32_t);
   g_dev.ri.regs[RI_SELECT_REG]       = GETDATA(curr, uint32_t);
   g_dev.ri.regs[RI_REFRESH_REG]      = GETDATA(curr, uint32_t);
   g_dev.ri.regs[RI_LATENCY_REG]      = GETDATA(curr, uint32_t);
   g_dev.ri.regs[RI_ERROR_REG]        = GETDATA(curr, uint32_t);
   g_dev.ri.regs[RI_WERROR_REG]       = GETDATA(curr, uint32_t);

   g_dev.ai.regs[AI_DRAM_ADDR_REG] = GETDATA(curr, uint32_t);
   g_dev.ai.regs[AI_LEN_REG] = GETDATA(curr, uint32_t);
   g_dev.ai.regs[AI_CONTROL_REG] = GETDATA(curr, uint32_t);
   g_dev.ai.regs[AI_STATUS_REG] = GETDATA(curr, uint32_t);
   g_dev.ai.regs[AI_DACRATE_REG] = GETDATA(curr, uint32_t);
   g_dev.ai.regs[AI_BITRATE_REG] = GETDATA(curr, uint32_t);
   g_dev.ai.fifo[1].duration     = GETDATA(curr, unsigned int);
   g_dev.ai.fifo[1].length       = GETDATA(curr, uint32_t);
   g_dev.ai.fifo[0].duration     = GETDATA(curr, unsigned int);
   g_dev.ai.fifo[0].length       = GETDATA(curr, uint32_t);
   g_dev.ai.last_read       = GETDATA(curr, uint32_t);

   /* best effort initialization of fifo addresses...
    * You might get a small sound "pop" because address might be wrong.
    * Proper initialization requires changes to savestate format
    */
   g_dev.ai.fifo[0].address = g_dev.ai.regs[AI_DRAM_ADDR_REG];
   g_dev.ai.fifo[1].address = g_dev.ai.regs[AI_DRAM_ADDR_REG];
   g_dev.ai.samples_format_changed = 1;

   g_dev.dp.dpc_regs[DPC_START_REG] = GETDATA(curr, uint32_t);
   g_dev.dp.dpc_regs[DPC_END_REG]   = GETDATA(curr, uint32_t);
   g_dev.dp.dpc_regs[DPC_CURRENT_REG] = GETDATA(curr, uint32_t);
   curr += 4; /* Padding from old implementation. */
   g_dev.dp.dpc_regs[DPC_STATUS_REG] = GETDATA(curr, uint32_t);
   curr += 12; // Duplicated DPC flags and padding from old implementation
   g_dev.dp.dpc_regs[DPC_CLOCK_REG] = GETDATA(curr, uint32_t);
   g_dev.dp.dpc_regs[DPC_BUFBUSY_REG] = GETDATA(curr, uint32_t);
   g_dev.dp.dpc_regs[DPC_PIPEBUSY_REG] = GETDATA(curr, uint32_t);
   g_dev.dp.dpc_regs[DPC_TMEM_REG] = GETDATA(curr, uint32_t);

   g_dev.dp.dps_regs[DPS_TBIST_REG] = GETDATA(curr, uint32_t);
   g_dev.dp.dps_regs[DPS_TEST_MODE_REG] = GETDATA(curr, uint32_t);
   g_dev.dp.dps_regs[DPS_BUFTEST_ADDR_REG] = GETDATA(curr, uint32_t);
   g_dev.dp.dps_regs[DPS_BUFTEST_DATA_REG] = GETDATA(curr, uint32_t);

   COPYARRAY(g_dev.ri.rdram.dram, curr, uint32_t, RDRAM_MAX_SIZE/4);
   COPYARRAY(g_dev.sp.mem, curr, uint32_t, SP_MEM_SIZE/4);
   if (g_dev.sp.timeslice && rsp.imemChanged) rsp.imemChanged();
   COPYARRAY(g_dev.si.pif.ram, curr, uint8_t, PIF_RAM_SIZE);

   g_dev.pi.use_flashram = GETDATA(curr, int);
   g_dev.pi.flashram.mode = GETDATA(curr, int);
   g_dev.pi.flashram.status = GETDATA(curr, unsigned long long);
   g_dev.pi.flashram.erase_offset = GETDATA(curr, unsigned int);
   g_dev.pi.flashram.write_pointer = GETDATA(curr, unsigned int);

   COPYARRAY(tlb_LUT_r, curr, unsigned int, 0x100000);
   COPYARRAY(tlb_LUT_w, curr, unsigned int, 0x100000);

   *r4300_llbit() = GETDATA(curr, unsigned int);
   COPYARRAY(r4300_regs(), curr, int64_t, 32);
   COPYARRAY(cp0_regs, curr, uint32_t, 32);
   set_fpr_pointers(cp0_regs[CP0_STATUS_REG]);
   *r4300_mult_lo() = GETDATA(curr, int64_t);
   *r4300_mult_hi() = GETDATA(curr, int64_t);
   COPYARRAY(r4300_cp1_regs(), curr, int64_t, 32);

   /* 32-bit FPR mode requires data shuffling because 
    * 64-bit layout is always stored in savestate file */
   if ((cp0_regs[CP0_STATUS_REG] & UINT32_C(0x04000000)) == 0)  
      shuffle_fpr_data(UINT32_C(0x04000000), 0);
   *r4300_cp1_fcr0() = GETDATA(curr, uint32_t);
   FCR31 = GETDATA(curr, uint32_t);
   *r4300_cp1_fcr31() = FCR31;
   update_x86_rounding_mode(FCR31);

   for (i = 0; i < 32; i++)
   {
      tlb_e[i].mask       = GETDATA(curr, short);
      curr += 2;

      tlb_e[i].vpn2       = GETDATA(curr, unsigned int);
      tlb_e[i].g          = GETDATA(curr, char);
      tlb_e[i].asid       = GETDATA(curr, unsigned char);
      curr += 2;

      tlb_e[i].pfn_even   = GETDATA(curr, unsigned int);
      tlb_e[i].c_even     = GETDATA(curr, char);
      tlb_e[i].d_even     = GETDATA(curr, char);
      tlb_e[i].v_even     = GETDATA(curr, char);
      curr++;

      tlb_e[i].pfn_odd    = GETDATA(curr, unsigned int);
      tlb_e[i].c_odd      = GETDATA(curr, char);
      tlb_e[i].d_odd      = GETDATA(curr, char);
      tlb_e[i].v_odd      = GETDATA(curr, char);
      tlb_e[i].r          = GETDATA(curr, char);

      tlb_e[i].start_even = GETDATA(curr, unsigned int);
      tlb_e[i].end_even   = GETDATA(curr, unsigned int);
      tlb_e[i].phys_even  = GETDATA(curr, unsigned int);
      tlb_e[i].start_odd  = GETDATA(curr, unsigned int);
      tlb_e[i].end_odd    = GETDATA(curr, unsigned int);
      tlb_e[i].phys_odd   = GETDATA(curr, unsigned int);
   }

   savestates_load_set_pc(GETDATA(curr, uint32_t));

   *r4300_next_interrupt() = GETDATA(curr, unsigned int);
   g_dev.vi.next_vi  = GETDATA(curr, unsigned int);
   g_dev.vi.field    = GETDATA(curr, unsigned int);

   /* The event queue is the final, variable-length section of the
    * serialized state (terminator included); a fixed 1024-byte copy
    * reads past the end of the caller's buffer. Clamp to the bytes
    * actually remaining. */
   remaining = size - (size_t)(curr - data);
   memset(queue, 0xFF, sizeof(queue));      /* 0xFFFFFFFF = terminator */
   memcpy(queue, curr, remaining < sizeof(queue) ? remaining : sizeof(queue));
   to_little_endian_buffer(queue, 4, 256);
   load_eventqueue_infos(queue);
   chunks = load_rdp_trailer(curr, remaining);

   *r4300_last_addr() = *r4300_pc();
   /* A state with a PRSP trailer restores the RSP task lock and register file.
    * One without it (saved before the trailer existed) loads as it always
    * has: the lock is dropped and the live RSP registers are kept. */
   if (chunks > remaining || !rsp_trailer_apply(&g_dev.sp, curr + chunks, remaining - chunks))
      g_dev.sp.rsp_task_locked = 0;
   g_dev.sp.active = 0;
   if (g_dev.sp.timeslice) {
      const unsigned char *slice = chunks > remaining ? NULL :
         find_chunk(curr + chunks, remaining - chunks, "PRTS", 1, 12);
      if (slice && has_interrupt_event(RSP_SLICE_INT)) {
         g_dev.sp.active = 1;
         g_dev.sp.last_count = cp0_regs[CP0_COUNT_REG] - read_le32(slice);
         g_dev.sp.phase = read_le32(slice + 4);
         g_dev.sp.graphics = read_le32(slice + 8);
      } else if (!slice && g_dev.sp.rsp_task_locked) {
         /* Import a legacy polling yield as a live instruction stream. */
         remove_event(SP_INT);
         g_dev.sp.rsp_task_locked = 0;
         if (!(g_dev.sp.regs[SP_STATUS_REG] & SP_STATUS_HALT))
            do_SP_Task(&g_dev.sp);
      }
   }
   if (g_dev.sp.timeslice && savestate_live_rdp_set)
      savestate_live_rdp_set(chunks > remaining ? NULL :
            find_chunk(curr + chunks, remaining - chunks, "PRRG", 1, SAVESTATE_LIVE_RDP_PAYLOAD));
   /* Without a PRVI chunk the VI restarts from a fresh renderer's state rather
    * than keeping whatever this process last scanned out. */
   if (savestate_vi_state_set)
      savestate_vi_state_set(chunks > remaining ? NULL :
            find_chunk(curr + chunks, remaining - chunks, vi_chunk_magic,
               VI_CHUNK_VERSION, SAVESTATE_VI_PAYLOAD));
   /* Without a PRDC chunk nothing is pending in the ingest; without a PRHR
    * chunk hidden RDRAM is all 3s, as in a fresh process. A PRHR payload for
    * another RDRAM size is accepted (fewer halfwords: the rest become 3). */
   if (savestate_dp_ingest_set)
      savestate_dp_ingest_set(chunks > remaining ? NULL :
            find_chunk(curr + chunks, remaining - chunks, dp_chunk_magic,
               DP_CHUNK_VERSION, SAVESTATE_DP_INGEST_PAYLOAD));
   if (savestate_hidden_rdram_set)
   {
      uint32_t hidden_size = 0;
      const unsigned char *hidden = chunks > remaining ? NULL :
            find_chunk_sized(curr + chunks, remaining - chunks, hidden_chunk_magic,
               HIDDEN_CHUNK_VERSION, RDRAM_MAX_SIZE / 8, &hidden_size);
      savestate_hidden_rdram_set(hidden, hidden ? hidden_size : 0);
   }

   /* deliver callback to indicate 
    * completion of state loading operation */
   StateChanged(M64CORE_STATE_LOADCOMPLETE, 1);

   return 1;
}

/* Reserves `bytes` at the writer's position and returns where they go, or
 * NULL when only measuring; *ok is cleared if they do not fit. */
static unsigned char *savestate_writer_reserve(savestate_writer *writer, size_t bytes, int *ok)
{
   unsigned char *at;
   if (writer->offset > writer->capacity || bytes > writer->capacity - writer->offset)
   {
      *ok = 0;
      return NULL;
   }
   at = writer->data ? writer->data + writer->offset : NULL;
   writer->offset += bytes;
   return at;
}

/* A self-describing chunk whose payload `fill` writes in place; only the
 * header is written when measuring, so measuring calls no renderer hook. */
static int write_chunk(savestate_writer *writer, const char tag[4], uint32_t version, size_t payload,
      int (*fill)(unsigned char *payload, size_t size))
{
   int ok = 1;
   unsigned char *at = savestate_writer_reserve(writer, 12 + payload, &ok);
   if (!ok)
      return 0;
   if (!at)
      return 1;
   memcpy(at, tag, 4);
   write_le32(at + 4, version);
   write_le32(at + 8, (uint32_t)payload);
   return fill(at + 12, payload);
}

static int fill_dp_ingest(unsigned char *payload, size_t size)
{
   (void)size;
   return savestate_dp_ingest_get(payload);
}

static int fill_hidden_rdram(unsigned char *payload, size_t size)
{
   savestate_hidden_rdram_get(payload, size);
   return 1;
}

static int savestates_write_m64p(savestate_writer *writer)
{
   unsigned char outbuf[4];
   int i, queuelength;
   char queue[1024];
   uint32_t* cp0_regs = r4300_cp0_regs();

   /* Before RDRAM is written; the later renderer chunks then describe the
    * same moment. */
   if (writer->data && savestate_renderer_sync)
      savestate_renderer_sync();

   queuelength = save_eventqueue_infos(queue);

   // Write the save state data to memory
   WRITEARRAY(writer, savestate_magic, unsigned char, 8);

   outbuf[0] = (savestate_latest_version >> 24) & 0xff;
   outbuf[1] = (savestate_latest_version >> 16) & 0xff;
   outbuf[2] = (savestate_latest_version >>  8) & 0xff;
   outbuf[3] = (savestate_latest_version >>  0) & 0xff;
   WRITEARRAY(writer, outbuf, unsigned char, 4);

   WRITEARRAY(writer, ROM_SETTINGS.MD5, char, 32);

   WRITEDATA(writer, uint32_t, g_dev.ri.rdram.regs[RDRAM_CONFIG_REG]);
   WRITEDATA(writer, uint32_t, g_dev.ri.rdram.regs[RDRAM_DEVICE_ID_REG]);
   WRITEDATA(writer, uint32_t, g_dev.ri.rdram.regs[RDRAM_DELAY_REG]);
   WRITEDATA(writer, uint32_t, g_dev.ri.rdram.regs[RDRAM_MODE_REG]);
   WRITEDATA(writer, uint32_t, g_dev.ri.rdram.regs[RDRAM_REF_INTERVAL_REG]);
   WRITEDATA(writer, uint32_t, g_dev.ri.rdram.regs[RDRAM_REF_ROW_REG]);
   WRITEDATA(writer, uint32_t, g_dev.ri.rdram.regs[RDRAM_RAS_INTERVAL_REG]);
   WRITEDATA(writer, uint32_t, g_dev.ri.rdram.regs[RDRAM_MIN_INTERVAL_REG]);
   WRITEDATA(writer, uint32_t, g_dev.ri.rdram.regs[RDRAM_ADDR_SELECT_REG]);
   WRITEDATA(writer, uint32_t, g_dev.ri.rdram.regs[RDRAM_DEVICE_MANUF_REG]);

   WRITEDATA(writer, uint32_t, 0);
   WRITEDATA(writer, uint32_t, g_dev.r4300.mi.regs[MI_INIT_MODE_REG]);
   WRITEDATA(writer, uint8_t, g_dev.r4300.mi.regs[MI_INIT_MODE_REG] & 0x7F);
   WRITEDATA(writer, uint8_t, (g_dev.r4300.mi.regs[MI_INIT_MODE_REG] & 0x80) != 0);
   WRITEDATA(writer, uint8_t, (g_dev.r4300.mi.regs[MI_INIT_MODE_REG] & 0x100) != 0);
   WRITEDATA(writer, uint8_t, (g_dev.r4300.mi.regs[MI_INIT_MODE_REG] & 0x200) != 0);
   WRITEDATA(writer, uint32_t, g_dev.r4300.mi.regs[MI_VERSION_REG]);
   WRITEDATA(writer, uint32_t, g_dev.r4300.mi.regs[MI_INTR_REG]);
   WRITEDATA(writer, uint32_t, g_dev.r4300.mi.regs[MI_INTR_MASK_REG]);
   WRITEDATA(writer, uint32_t, 0); /* Padding from old implementation */
   WRITEDATA(writer, uint8_t, (g_dev.r4300.mi.regs[MI_INTR_MASK_REG] & 0x1) != 0);
   WRITEDATA(writer, uint8_t, (g_dev.r4300.mi.regs[MI_INTR_MASK_REG] & 0x2) != 0);
   WRITEDATA(writer, uint8_t, (g_dev.r4300.mi.regs[MI_INTR_MASK_REG] & 0x4) != 0);
   WRITEDATA(writer, uint8_t, (g_dev.r4300.mi.regs[MI_INTR_MASK_REG] & 0x8) != 0);
   WRITEDATA(writer, uint8_t, (g_dev.r4300.mi.regs[MI_INTR_MASK_REG] & 0x10) != 0);
   WRITEDATA(writer, uint8_t, (g_dev.r4300.mi.regs[MI_INTR_MASK_REG] & 0x20) != 0);
   WRITEDATA(writer, uint16_t, 0); // Padding from old implementation

   WRITEDATA(writer, uint32_t, g_dev.pi.regs[PI_DRAM_ADDR_REG]);
   WRITEDATA(writer, uint32_t, g_dev.pi.regs[PI_CART_ADDR_REG]);
   WRITEDATA(writer, uint32_t, g_dev.pi.regs[PI_RD_LEN_REG]);
   WRITEDATA(writer, uint32_t, g_dev.pi.regs[PI_WR_LEN_REG]);
   WRITEDATA(writer, uint32_t, g_dev.pi.regs[PI_STATUS_REG]);
   WRITEDATA(writer, uint32_t, g_dev.pi.regs[PI_BSD_DOM1_LAT_REG]);
   WRITEDATA(writer, uint32_t, g_dev.pi.regs[PI_BSD_DOM1_PWD_REG]);
   WRITEDATA(writer, uint32_t, g_dev.pi.regs[PI_BSD_DOM1_PGS_REG]);
   WRITEDATA(writer, uint32_t, g_dev.pi.regs[PI_BSD_DOM1_RLS_REG]);
   WRITEDATA(writer, uint32_t, g_dev.pi.regs[PI_BSD_DOM1_LAT_REG]);
   WRITEDATA(writer, uint32_t, g_dev.pi.regs[PI_BSD_DOM1_PWD_REG]);
   WRITEDATA(writer, uint32_t, g_dev.pi.regs[PI_BSD_DOM1_PGS_REG]);
   WRITEDATA(writer, uint32_t, g_dev.pi.regs[PI_BSD_DOM1_RLS_REG]);

   WRITEDATA(writer, uint32_t, g_dev.sp.regs[SP_MEM_ADDR_REG]);
   WRITEDATA(writer, uint32_t, g_dev.sp.regs[SP_DRAM_ADDR_REG]);
   WRITEDATA(writer, uint32_t, g_dev.sp.regs[SP_RD_LEN_REG]);
   WRITEDATA(writer, uint32_t, g_dev.sp.regs[SP_WR_LEN_REG]);
   WRITEDATA(writer, uint32_t, 0); /* Padding from old implementation */
   WRITEDATA(writer, uint32_t, g_dev.sp.regs[SP_STATUS_REG]);
   WRITEDATA(writer, uint8_t, (g_dev.sp.regs[SP_STATUS_REG] & 0x1) != 0);
   WRITEDATA(writer, uint8_t, (g_dev.sp.regs[SP_STATUS_REG] & 0x2) != 0);
   WRITEDATA(writer, uint8_t, (g_dev.sp.regs[SP_STATUS_REG] & 0x4) != 0);
   WRITEDATA(writer, uint8_t, (g_dev.sp.regs[SP_STATUS_REG] & 0x8) != 0);
   WRITEDATA(writer, uint8_t, (g_dev.sp.regs[SP_STATUS_REG] & 0x10) != 0);
   WRITEDATA(writer, uint8_t, (g_dev.sp.regs[SP_STATUS_REG] & 0x20) != 0);
   WRITEDATA(writer, uint8_t, (g_dev.sp.regs[SP_STATUS_REG] & 0x40) != 0);
   WRITEDATA(writer, uint8_t, (g_dev.sp.regs[SP_STATUS_REG] & 0x80) != 0);
   WRITEDATA(writer, uint8_t, (g_dev.sp.regs[SP_STATUS_REG] & 0x100) != 0);
   WRITEDATA(writer, uint8_t, (g_dev.sp.regs[SP_STATUS_REG] & 0x200) != 0);
   WRITEDATA(writer, uint8_t, (g_dev.sp.regs[SP_STATUS_REG] & 0x400) != 0);
   WRITEDATA(writer, uint8_t, (g_dev.sp.regs[SP_STATUS_REG] & 0x800) != 0);
   WRITEDATA(writer, uint8_t, (g_dev.sp.regs[SP_STATUS_REG] & 0x1000) != 0);
   WRITEDATA(writer, uint8_t, (g_dev.sp.regs[SP_STATUS_REG] & 0x2000) != 0);
   WRITEDATA(writer, uint8_t, (g_dev.sp.regs[SP_STATUS_REG] & 0x4000) != 0);
   WRITEDATA(writer, uint8_t, 0);
   WRITEDATA(writer, uint32_t, g_dev.sp.regs[SP_DMA_FULL_REG]);
   WRITEDATA(writer, uint32_t, g_dev.sp.regs[SP_DMA_BUSY_REG]);
   WRITEDATA(writer, uint32_t, g_dev.sp.regs[SP_SEMAPHORE_REG]);

   WRITEDATA(writer, uint32_t, g_dev.sp.regs2[SP_PC_REG]);
   WRITEDATA(writer, uint32_t, g_dev.sp.regs2[SP_IBIST_REG]);

   WRITEDATA(writer, uint32_t, g_dev.si.regs[SI_DRAM_ADDR_REG]);
   WRITEDATA(writer, uint32_t, g_dev.si.regs[SI_PIF_ADDR_RD64B_REG]);
   WRITEDATA(writer, uint32_t, g_dev.si.regs[SI_PIF_ADDR_WR64B_REG]);
   WRITEDATA(writer, uint32_t, g_dev.si.regs[SI_STATUS_REG]);

   WRITEDATA(writer, uint32_t, g_dev.vi.regs[VI_STATUS_REG]);
   WRITEDATA(writer, uint32_t, g_dev.vi.regs[VI_ORIGIN_REG]);
   WRITEDATA(writer, uint32_t, g_dev.vi.regs[VI_WIDTH_REG]);
   WRITEDATA(writer, uint32_t, g_dev.vi.regs[VI_V_INTR_REG]);
   WRITEDATA(writer, uint32_t, g_dev.vi.regs[VI_CURRENT_REG]);
   WRITEDATA(writer, uint32_t, g_dev.vi.regs[VI_BURST_REG]);
   WRITEDATA(writer, uint32_t, g_dev.vi.regs[VI_V_SYNC_REG]);
   WRITEDATA(writer, uint32_t, g_dev.vi.regs[VI_H_SYNC_REG]);
   WRITEDATA(writer, uint32_t, g_dev.vi.regs[VI_LEAP_REG]);
   WRITEDATA(writer, uint32_t, g_dev.vi.regs[VI_H_START_REG]);
   WRITEDATA(writer, uint32_t, g_dev.vi.regs[VI_V_START_REG]);
   WRITEDATA(writer, uint32_t, g_dev.vi.regs[VI_V_BURST_REG]);
   WRITEDATA(writer, uint32_t, g_dev.vi.regs[VI_X_SCALE_REG]);
   WRITEDATA(writer, uint32_t, g_dev.vi.regs[VI_Y_SCALE_REG]);
   WRITEDATA(writer, unsigned int, g_dev.vi.delay);

   WRITEDATA(writer, uint32_t, g_dev.ri.regs[RI_MODE_REG]);
   WRITEDATA(writer, uint32_t, g_dev.ri.regs[RI_CONFIG_REG]);
   WRITEDATA(writer, uint32_t, g_dev.ri.regs[RI_CURRENT_LOAD_REG]);
   WRITEDATA(writer, uint32_t, g_dev.ri.regs[RI_SELECT_REG]);
   WRITEDATA(writer, uint32_t, g_dev.ri.regs[RI_REFRESH_REG]);
   WRITEDATA(writer, uint32_t, g_dev.ri.regs[RI_LATENCY_REG]);
   WRITEDATA(writer, uint32_t, g_dev.ri.regs[RI_ERROR_REG]);
   WRITEDATA(writer, uint32_t, g_dev.ri.regs[RI_WERROR_REG]);

   WRITEDATA(writer, uint32_t, g_dev.ai.regs[AI_DRAM_ADDR_REG]);
   WRITEDATA(writer, uint32_t, g_dev.ai.regs[AI_LEN_REG]);
   WRITEDATA(writer, uint32_t, g_dev.ai.regs[AI_CONTROL_REG]);
   WRITEDATA(writer, uint32_t, g_dev.ai.regs[AI_STATUS_REG]);
   WRITEDATA(writer, uint32_t, g_dev.ai.regs[AI_DACRATE_REG]);
   WRITEDATA(writer, uint32_t, g_dev.ai.regs[AI_BITRATE_REG]);
   WRITEDATA(writer, unsigned int, g_dev.ai.fifo[1].duration);
   WRITEDATA(writer, uint32_t, g_dev.ai.fifo[1].length);
   WRITEDATA(writer, unsigned int, g_dev.ai.fifo[0].duration);
   WRITEDATA(writer, uint32_t, g_dev.ai.fifo[0].length);
   WRITEDATA(writer, uint32_t, g_dev.ai.last_read);

   WRITEDATA(writer, uint32_t, g_dev.dp.dpc_regs[DPC_START_REG]);
   WRITEDATA(writer, uint32_t, g_dev.dp.dpc_regs[DPC_END_REG]);
   WRITEDATA(writer, uint32_t, g_dev.dp.dpc_regs[DPC_CURRENT_REG]);
   WRITEDATA(writer, uint32_t, 0); /* Padding from oold implementation */
   WRITEDATA(writer, uint32_t, g_dev.dp.dpc_regs[DPC_STATUS_REG]);
   WRITEDATA(writer, uint8_t, (g_dev.dp.dpc_regs[DPC_STATUS_REG] & 0x1) != 0);
   WRITEDATA(writer, uint8_t, (g_dev.dp.dpc_regs[DPC_STATUS_REG] & 0x2) != 0);
   WRITEDATA(writer, uint8_t, (g_dev.dp.dpc_regs[DPC_STATUS_REG] & 0x4) != 0);
   WRITEDATA(writer, uint8_t, (g_dev.dp.dpc_regs[DPC_STATUS_REG] & 0x8) != 0);
   WRITEDATA(writer, uint8_t, (g_dev.dp.dpc_regs[DPC_STATUS_REG] & 0x10) != 0);
   WRITEDATA(writer, uint8_t, (g_dev.dp.dpc_regs[DPC_STATUS_REG] & 0x20) != 0);
   WRITEDATA(writer, uint8_t, (g_dev.dp.dpc_regs[DPC_STATUS_REG] & 0x40) != 0);
   WRITEDATA(writer, uint8_t, (g_dev.dp.dpc_regs[DPC_STATUS_REG] & 0x80) != 0);
   WRITEDATA(writer, uint8_t, (g_dev.dp.dpc_regs[DPC_STATUS_REG] & 0x100) != 0);
   WRITEDATA(writer, uint8_t, (g_dev.dp.dpc_regs[DPC_STATUS_REG] & 0x200) != 0);
   WRITEDATA(writer, uint8_t, (g_dev.dp.dpc_regs[DPC_STATUS_REG] & 0x400) != 0);
   WRITEDATA(writer, uint8_t, 0);
   WRITEDATA(writer, uint32_t, g_dev.dp.dpc_regs[DPC_CLOCK_REG]);
   WRITEDATA(writer, uint32_t, g_dev.dp.dpc_regs[DPC_BUFBUSY_REG]);
   WRITEDATA(writer, uint32_t, g_dev.dp.dpc_regs[DPC_PIPEBUSY_REG]);
   WRITEDATA(writer, uint32_t, g_dev.dp.dpc_regs[DPC_TMEM_REG]);

   WRITEDATA(writer, uint32_t, g_dev.dp.dps_regs[DPS_TBIST_REG]);
   WRITEDATA(writer, uint32_t, g_dev.dp.dps_regs[DPS_TEST_MODE_REG]);
   WRITEDATA(writer, uint32_t, g_dev.dp.dps_regs[DPS_BUFTEST_ADDR_REG]);
   WRITEDATA(writer, uint32_t, g_dev.dp.dps_regs[DPS_BUFTEST_DATA_REG]);

   WRITEARRAY(writer, g_dev.ri.rdram.dram, uint32_t, RDRAM_MAX_SIZE/4);
   WRITEARRAY(writer, g_dev.sp.mem, uint32_t, SP_MEM_SIZE/4);
   WRITEARRAY(writer, g_dev.si.pif.ram, uint8_t, PIF_RAM_SIZE);

   WRITEDATA(writer, int, g_dev.pi.use_flashram);
   WRITEDATA(writer, int, g_dev.pi.flashram.mode);
   WRITEDATA(writer, unsigned long long, g_dev.pi.flashram.status);
   WRITEDATA(writer, unsigned int, g_dev.pi.flashram.erase_offset);
   WRITEDATA(writer, unsigned int, g_dev.pi.flashram.write_pointer);

   WRITEARRAY(writer, tlb_LUT_r, unsigned int, 0x100000);
   WRITEARRAY(writer, tlb_LUT_w, unsigned int, 0x100000);

   WRITEDATA(writer, unsigned int, *r4300_llbit());
   WRITEARRAY(writer, r4300_regs(), int64_t, 32);
   WRITEARRAY(writer, cp0_regs, uint32_t, 32);
   WRITEDATA(writer, int64_t, *r4300_mult_lo());
   WRITEDATA(writer, int64_t, *r4300_mult_hi());

   /* Measuring reads no machine state: retro_serialize_size is answered from
    * content load on, before the CPU, the RSP plugin or the device exist. */
   if (writer->data && (cp0_regs[CP0_STATUS_REG] & UINT32_C(0x04000000)) == 0) // FR bit == 0 means 32-bit (MIPS I) FGR mode
      shuffle_fpr_data(0, UINT32_C(0x04000000));  // shuffle data into 64-bit register format for storage
   WRITEARRAY(writer, r4300_cp1_regs(), int64_t, 32);
   if (writer->data && (cp0_regs[CP0_STATUS_REG] & UINT32_C(0x04000000)) == 0)
      shuffle_fpr_data(UINT32_C(0x04000000), 0);  // put it back in 32-bit mode

   WRITEDATA(writer, uint32_t, *r4300_cp1_fcr0());
   WRITEDATA(writer, uint32_t, *r4300_cp1_fcr31());

   for (i = 0; i < 32; i++)
   {
      WRITEDATA(writer, short, tlb_e[i].mask);
      WRITEDATA(writer, short, 0);
      WRITEDATA(writer, unsigned int, tlb_e[i].vpn2);
      WRITEDATA(writer, char, tlb_e[i].g);
      WRITEDATA(writer, unsigned char, tlb_e[i].asid);
      WRITEDATA(writer, short, 0);
      WRITEDATA(writer, unsigned int, tlb_e[i].pfn_even);
      WRITEDATA(writer, char, tlb_e[i].c_even);
      WRITEDATA(writer, char, tlb_e[i].d_even);
      WRITEDATA(writer, char, tlb_e[i].v_even);
      WRITEDATA(writer, char, 0);
      WRITEDATA(writer, unsigned int, tlb_e[i].pfn_odd);
      WRITEDATA(writer, char, tlb_e[i].c_odd);
      WRITEDATA(writer, char, tlb_e[i].d_odd);
      WRITEDATA(writer, char, tlb_e[i].v_odd);
      WRITEDATA(writer, char, tlb_e[i].r);

      WRITEDATA(writer, unsigned int, tlb_e[i].start_even);
      WRITEDATA(writer, unsigned int, tlb_e[i].end_even);
      WRITEDATA(writer, unsigned int, tlb_e[i].phys_even);
      WRITEDATA(writer, unsigned int, tlb_e[i].start_odd);
      WRITEDATA(writer, unsigned int, tlb_e[i].end_odd);
      WRITEDATA(writer, unsigned int, tlb_e[i].phys_odd);
   }
   WRITEDATA(writer, uint32_t, writer->data ? *r4300_pc() : 0);   /* PC is set by r4300_init */

   WRITEDATA(writer, unsigned int, *r4300_next_interrupt());
   WRITEDATA(writer, unsigned int, g_dev.vi.next_vi);
   WRITEDATA(writer, unsigned int, g_dev.vi.field);

   /* A fixed-size section, so every state of a configuration has the same
    * size (retro_serialize_size is asked once for rewind and netplay buffers)
    * and equal machine states give equal bytes. */
   if (queuelength > EVENT_QUEUE_SAVE_SIZE)
      return 0;
   memset(queue + queuelength, 0, EVENT_QUEUE_SAVE_SIZE - queuelength);
   to_little_endian_buffer(queue, 4, EVENT_QUEUE_SAVE_SIZE/4);
   WRITEARRAY(writer, queue, char, EVENT_QUEUE_SAVE_SIZE);

   if (savestate_rdp_noise_get)
   {
      unsigned char trailer[RDP_TRAILER_SIZE];
      memcpy(trailer, rdp_trailer_magic, 4);
      write_le32(trailer + 4, RDP_TRAILER_VERSION);
      /* Measuring needs only the size; the value would drain the renderer. */
      write_le32(trailer + 8, writer->data ? savestate_rdp_noise_get() : 0);
      WRITEARRAY(writer, trailer, unsigned char, RDP_TRAILER_SIZE);
   }

   {
      /* Always present, so identical moments give identical files; the
       * plugin refuses if its state is not architectural at this point. */
      unsigned char trailer[RSP_TRAILER_SIZE];
      if (writer->data && !rsp_trailer_write(&g_dev.sp, trailer))
         return 0;
      WRITEARRAY(writer, trailer, unsigned char, RSP_TRAILER_SIZE);
   }

   if (g_dev.sp.timeslice) {
      unsigned char chunk[SLICE_CHUNK_SIZE] = { 'P', 'R', 'T', 'S' };
      write_le32(chunk + 4, 1);
      write_le32(chunk + 8, 12);
      if (writer->data && g_dev.sp.active) {
         write_le32(chunk + 12, r4300_cp0_regs()[CP0_COUNT_REG] - g_dev.sp.last_count);
         write_le32(chunk + 16, g_dev.sp.phase);
         write_le32(chunk + 20, g_dev.sp.graphics);
      }
      WRITEARRAY(writer, chunk, unsigned char, SLICE_CHUNK_SIZE);
      if (savestate_live_rdp_get) {
         unsigned char render[12u + SAVESTATE_LIVE_RDP_PAYLOAD] = { 'P', 'R', 'R', 'G' };
         write_le32(render + 4, 1);
         write_le32(render + 8, SAVESTATE_LIVE_RDP_PAYLOAD);
         if (writer->data)
            savestate_live_rdp_get(render + 12);
         WRITEARRAY(writer, render, unsigned char, sizeof(render));
      }
   }

   if (savestate_vi_state_get)
   {
      unsigned char chunk[VI_CHUNK_SIZE];
      memcpy(chunk, vi_chunk_magic, 4);
      write_le32(chunk + 4, VI_CHUNK_VERSION);
      write_le32(chunk + 8, SAVESTATE_VI_PAYLOAD);
      if (writer->data)
         savestate_vi_state_get(chunk + 12);
      else
         memset(chunk + 12, 0, SAVESTATE_VI_PAYLOAD);
      WRITEARRAY(writer, chunk, unsigned char, VI_CHUNK_SIZE);
   }

   if (savestate_dp_ingest_get &&
         !write_chunk(writer, dp_chunk_magic, DP_CHUNK_VERSION, SAVESTATE_DP_INGEST_PAYLOAD, fill_dp_ingest))
      return 0;

   if (savestate_hidden_rdram_get &&
         !write_chunk(writer, hidden_chunk_magic, HIDDEN_CHUNK_VERSION, hidden_payload_size(), fill_hidden_rdram))
      return 0;

   return 1;
}

size_t savestates_get_m64p_size(void)
{
   savestate_writer writer = { NULL, 0, SIZE_MAX };

   if (!savestates_write_m64p(&writer))
      return 0;

   return writer.offset;
}

int savestates_save_m64p(unsigned char *data, size_t size)
{
   savestate_writer writer;

   if (!data)
      return 0;

   writer.data = data;
   writer.offset = 0;
   writer.capacity = size;

   /* Credit the instructions run since Count was last brought up to date.
    * A frame end deferred until an instruction finished (MTC0 Status inside
    * an exception return) arrives with last_addr still at that instruction;
    * writing Count as it stands, and then resuming from the saved PC below,
    * would drop those cycles from the saving run and from every load of the
    * state. Bringing Count up to date first gives the run without the save
    * the same total. */
   cp0_update_count();

   if (!savestates_write_m64p(&writer))
      return 0;

   /* Resume exactly as a load of this state does: jump to the saved PC and drop
    * recompiled code. Otherwise the saving run keeps executing blocks compiled
    * from earlier entry points, whose cycle-count updates fall elsewhere than
    * those of blocks recompiled from the load PC, and a fresh-process load of
    * the state diverges in interrupt timing (dynamic recompiler only). */
   savestates_load_set_pc(*r4300_pc());
   *r4300_last_addr() = *r4300_pc();

   /* The load rebuilds the event queue from the saved list, and with it
    * next_interrupt (the saved next_interrupt is overwritten). Rebuild it the
    * same way here: after an MTC0 Count the live next_interrupt is the
    * untranslated value until the queue head changes, and a saving run that
    * kept it would take its next event at a different Count than the load. */
   {
      char queue[1024];
      save_eventqueue_infos(queue);
      load_eventqueue_infos(queue);
   }

   /* Deliver callback to indicate completion
    * of state saving operation */
   StateChanged(M64CORE_STATE_SAVECOMPLETE, 1);

   return 1;
}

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

#include <stdio.h>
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
 * position within that interval and the fractional issue clock, and with
 * stall timing (version 2) the RSP's pipeline history. */
#define SLICE_PAYLOAD 12u
#define SLICE_CHUNK_SIZE (12u + SLICE_PAYLOAD + (g_dev.sp.stalls ? RSP_PIPELINE_PAYLOAD : 0u))
void (*savestate_live_rdp_get)(unsigned char *) = NULL;
void (*savestate_live_rdp_set)(const unsigned char *, const unsigned char *) = NULL;
void (*savestate_texture_loads_get)(unsigned char *) = NULL;
static size_t slice_chunk_size(void)
{
   if (!g_dev.sp.timeslice) return 0;
   return SLICE_CHUNK_SIZE;
}

static size_t live_rdp_chunk_size(void)
{
   return (savestate_live_rdp_get ? 12u + SAVESTATE_LIVE_RDP_PAYLOAD : 0) +
      (savestate_texture_loads_get ? 12u + SAVESTATE_TEXTURE_LOADS_PAYLOAD : 0);
}

void (*savestate_cpu_time_get)(unsigned char *) = NULL;
void (*savestate_cpu_time_set)(const unsigned char *) = NULL;
static const char cpu_time_chunk_magic[4] = { 'P', 'R', 'C', 'T' };
#define CPU_TIME_CHUNK_VERSION 1u
static size_t cpu_time_chunk_size(void)
{
   return savestate_cpu_time_get ? 12u + SAVESTATE_CPU_TIME_PAYLOAD : 0;
}

/* "PRRB": the RDRAM bus (ri/rdram_bus.h), after "PRCT": where the RSP's DMA is
 * and, for the CPU cost model, the CPU's place beside it. */
#define RDRAM_BUS_CHUNK_VERSION 2u
static size_t rdram_bus_chunk_size(void)
{
   return savestate_cpu_time_get || g_dev.sp.timeslice ? 12u + RDRAM_BUS_SAVE_SIZE : 0;
}

/* Its times count from where the RSP's own clock stands. Between two slices
 * that is behind the machine's, and a DMA that is over for the machine still
 * runs for the RSP. A Count earlier, since Count drops what is left of one. */
static mclock_t rdram_bus_chunk_time(void)
{
   const struct rsp_core *sp = &g_dev.sp;
   const mclock_t now = master_clock_now();

   return !sp->active ? now :
         now - mclock_from_count((uint32_t)(r4300_cp0_regs()[CP0_COUNT_REG] - sp->last_count) + 1u) - sp->phase;
}

static size_t rdp_trailer_size(void)
{
   return savestate_rdp_noise_get ? RDP_TRAILER_SIZE : 0;
}

/* PI_STATUS has 4 bits; an RDRAM address (24 bits) fits above them. */
#define PI_STATUS_MASK UINT32_C(0xff)
#define PI_CACHED_LOAD_SHIFT 8

static const char pi_chunk_magic[4] = { 'P', 'R', 'P', 'I' };
#define PI_CHUNK_VERSION 1u

/* A CPU write to the PI bus is in flight; pi_finish_io_write's condition. */
static int pi_write_pending(void)
{
   return (g_dev.pi.regs[PI_STATUS_REG] & (PI_STATUS_DMA_BUSY | PI_STATUS_IO_BUSY)) == PI_STATUS_IO_BUSY;
}

static const char si_chunk_magic[4] = { 'P', 'R', 'S', 'I' };
#define SI_CHUNK_VERSION 1u
static const char vi_timing_chunk_magic[4] = { 'P', 'R', 'V', 'T' };
#define VI_TIMING_CHUNK_VERSION 1u
static const char ai_chunk_magic[4] = { 'P', 'R', 'A', 'I' };
#define AI_CHUNK_VERSION 1u
static const char pi_load_chunk_magic[4] = { 'P', 'R', 'P', 'L' };
#define PI_LOAD_CHUNK_VERSION 1u

/* In the chunk's last word, beside the carry: this core saved the state, so
 * the end time and the carry are current. Cores that raised the interrupt at a
 * buffer's end kept neither (unless they ran with the AI's development switch):
 * they load both, leave them as they are while buffers play, and save them
 * again, but not this bit. */
#define AI_TIMES_CURRENT UINT32_C(2)

/* A pak other than the one the game knew when the state was saved is a new
 * one to it, as after a swap on a console. Port 1 is never 0 in a state that
 * has the paks; see save_paks. */
static void load_paks(unsigned paks)
{
   const int recorded = (paks & 7) != 0;
   unsigned i;

   for (i = 0; i < GAME_CONTROLLERS_COUNT; ++i, paks >>= 3)
   {
      struct game_controller* cont = &g_dev.si.pif.controllers[i];
      cont->pak       = (enum pak_type)(paks & 3);
      cont->slot      = cont->pak;
      cont->new_pak   = cont->pak != PAK_NONE && (paks >> 2 & 1);
      cont->pak_known = recorded;
   }
}

/* Whether the motor of a Rumble Pak runs, a bit for each port. "PRSI" has no
 * room left beside the paks, so the bits are in the last word of "PRAI". */
#define MOTORS_SHIFT 8
static unsigned save_motors(void)
{
   unsigned i, motors = 0;

   for (i = 0; i < GAME_CONTROLLERS_COUNT; ++i)
      motors |= (unsigned)(g_dev.si.pif.controllers[i].rumblepak.motor != 0) << i;
   return motors;
}

static void load_motors(unsigned motors)
{
   unsigned i;

   for (i = 0; i < GAME_CONTROLLERS_COUNT; ++i)
      g_dev.si.pif.controllers[i].rumblepak.motor = motors >> i & 1;
}

/* The Transfer Pak and the mapper of its Game Boy cartridge, in sessions that
 * have one. Its RAM is battery-backed like the cartridge saves, which no
 * state holds either. */
static const char transferpak_chunk_magic[4] = { 'P', 'R', 'T', 'P' };
#define TRANSFERPAK_CHUNK_VERSION 1u
#define TRANSFERPAK_PAYLOAD 12u
static struct transferpak *plugged_transferpak(void)
{
   struct transferpak *tpk = &g_dev.si.pif.controllers[0].transferpak;
   return tpk->gb_cart.rom ? tpk : NULL;
}

static size_t transferpak_chunk_size(void)
{
   return plugged_transferpak() ? 12u + TRANSFERPAK_PAYLOAD : 0;
}

static const char dd_chunk_magic[4] = { 'P', 'R', 'D', 'D' };
#define DD_CHUNK_VERSION 1u
void (*savestate_dd_get)(unsigned char *payload) = NULL;
void (*savestate_dd_set)(const unsigned char *payload) = NULL;

static size_t dd_chunk_size(void)
{
   return savestate_dd_get ? 12u + SAVESTATE_DD_PAYLOAD : 0;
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

/* See savestates.h. */
void (*savestate_rdram_saved)(unsigned char *rdram) = NULL;
void (*savestate_rdram_loaded)(void) = NULL;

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

static const char accurate_chunk_magic[4] = { 'P', 'R', 'A', 'T' };
#define ACCURATE_CHUNK_VERSION 1u
uint32_t savestate_accurate_timing = 0;
void (*savestate_warning)(const char *log, const char *player) = NULL;

static size_t accurate_chunk_size(void)
{
   return savestate_accurate_timing ? SAVESTATE_ACCURATE_CHUNK_SIZE : 0;
}

/* "PRDT": RDP work in progress (rdp/rdp_time.h), written with RDP device time
 * on, after "PRAT". */
static const char rdp_time_chunk_magic[4] = { 'P', 'R', 'D', 'T' };
#define RDP_TIME_CHUNK_VERSION 3u

static size_t rdp_time_chunk_size(void)
{
   return g_dev.dp.device_time ? 12u + RDP_TIME_SAVE_SIZE : 0;
}

/* "PRDZ": roughly what the depth image holds (rdp/rdp_depth.h), written at
 * N64 speed, after "PRDT". */
static const char rdp_depth_chunk_magic[4] = { 'P', 'R', 'D', 'Z' };
#define RDP_DEPTH_CHUNK_VERSION 1u

static size_t rdp_depth_chunk_size(void)
{
   return g_dev.dp.device_time && g_dev.sp.timeslice ? 12u + RDP_DEPTH_SAVE_SIZE : 0;
}

/* "PRMC": the master clock and each pending event's master time, written in
 * every state after "PRCP". The queue section before the trailers keeps
 * listing the events in order as (type, Count). */
static const char clock_chunk_magic[4] = { 'P', 'R', 'M', 'C' };
#define CLOCK_CHUNK_VERSION 1u
#define CLOCK_CHUNK_SIZE (12u + SCHEDULER_SAVE_SIZE)

/* Written in every state, the first chunk. */
static const char cpu_chunk_magic[4] = { 'P', 'R', 'C', 'P' };
#define CPU_CHUNK_VERSION 1u
#define CPU_CHUNK_SIZE (12u + CP0_SAVESTATE_PAYLOAD)

/* Trailer fields are little-endian on every host. */
static uint32_t read_le32(const unsigned char *p)
{
   return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static void write_le32(unsigned char *p, uint32_t v)
{
   p[0] = v & 0xff; p[1] = (v >> 8) & 0xff; p[2] = (v >> 16) & 0xff; p[3] = (v >> 24) & 0xff;
}

/* A machine time (main/master_clock.h), as a little-endian i64. */
static mclock_t read_le_time(const unsigned char *p)
{
   return (mclock_t)((uint64_t)read_le32(p) | ((uint64_t)read_le32(p + 4) << 32));
}

static void write_le_time(unsigned char *p, mclock_t time)
{
   write_le32(p, (uint32_t)(uint64_t)time);
   write_le32(p + 4, (uint32_t)((uint64_t)time >> 32));
}

static int all_zero(const unsigned char *p, size_t n)
{
   while (n--)
      if (*p++)
         return 0;
   return 1;
}

/* Trailers follow the event queue section: first the fixed-size "PRDP"
 * noise seed (when the renderer provides one), then self-describing chunks
 * (tag, version, payload length, payload): "PRCP", "PRMC", "PRPI", "PRSI",
 * "PRVT", "PRAI", "PRPL", "PRSP", then "PRTS" with the RSP time slice on, "PRRG"
 * and "PRTL" when the renderer provides them, "PRAT" with the accurate-timing option on, "PRDT" with RDP device time on,
 * "PRDZ" with it and the RSP time slice on, then "PRVI", "PRDC" and "PRHR"
 * when the renderer provides them. Returns the
 * offset, from the queue section at `queue`, of its end (where PRDP would be). */
static size_t queue_section_end(const unsigned char *queue, size_t remaining)
{
   size_t offset = 0;
   while (offset + 4 <= remaining && memcmp(queue + offset, "\xff\xff\xff\xff", 4) != 0)
      offset += 8; /* event entries are (type, count) pairs */
   offset += 4;
   /* The queue section has a fixed size (EVENT_QUEUE_SAVE_SIZE): zeros follow
    * the terminator up to its end. States saved before that have their
    * trailers (or nothing) right after the terminator, never zeros. */
   if (offset < EVENT_QUEUE_SAVE_SIZE && EVENT_QUEUE_SAVE_SIZE <= remaining &&
         all_zero(queue + offset, EVENT_QUEUE_SAVE_SIZE - offset))
      offset = EVENT_QUEUE_SAVE_SIZE;
   return offset;
}

static int has_rdp_trailer(const unsigned char *queue, size_t remaining, size_t at)
{
   return at + RDP_TRAILER_SIZE <= remaining && memcmp(queue + at, rdp_trailer_magic, 4) == 0;
}

/* The offset of the first chunk after the queue section at `queue`. */
static size_t trailer_chunks_offset(const unsigned char *queue, size_t remaining)
{
   const size_t end = queue_section_end(queue, remaining);
   return has_rdp_trailer(queue, remaining, end) ? end + RDP_TRAILER_SIZE : end;
}

/* Applies the PRDP noise seed, a fresh renderer's 0 without one; returns
 * trailer_chunks_offset. */
static size_t load_rdp_trailer(const unsigned char *queue, size_t remaining)
{
   const size_t end = queue_section_end(queue, remaining);
   const int present = has_rdp_trailer(queue, remaining, end);
   if (savestate_rdp_noise_set)
      savestate_rdp_noise_set(present && read_le32(queue + end + 4) == RDP_TRAILER_VERSION ?
            read_le32(queue + end + 8) : 0);
   return present ? end + RDP_TRAILER_SIZE : end;
}

/* The payload of the chunk with this tag, version and payload size among
 * `length` bytes of chunks, or NULL. Chunks with another tag, version or size
 * are skipped by their length; a length past the end ends the search, as
 * anything that is not a chunk (mupen64plus-next pads its queue) does. */
/* The CPU clock occupies an old padding word. Keep the original clock slot
 * for the synchronous RSP plugins that access it through the legacy ABI. */
#define CPU_DPC_CLOCK_STATE_TAG UINT32_C(0xa5000000)
/* DPC_STATUS has 11 bits; an end address (bits 23:3) fits above them. */
#define DPC_STATUS_MASK UINT32_C(0x7ff)
#define DPC_UNREAD_END_SHIFT 8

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

/* The accurate-timing members a state was made with (its "PRAT" chunk; 0
 * without one), from the queue section at `queue`. */
static uint32_t state_accurate_timing(const unsigned char *queue, size_t remaining)
{
   const size_t at = trailer_chunks_offset(queue, remaining);
   const unsigned char *payload = at > remaining ? NULL :
         find_chunk(queue + at, remaining - at, accurate_chunk_magic,
            ACCURATE_CHUNK_VERSION, SAVESTATE_ACCURATE_PAYLOAD);
   return payload ? read_le32(payload) : 0;
}

/* One line for a load whose accurate-timing setting is not the running one.
 * The running setting is kept either way: it was chosen before content
 * loaded and takes a restart to change. */
static void warn_accurate_timing(uint32_t state, uint32_t running, int refused)
{
   char line[256];
   const char *player = NULL;
   if (!savestate_warning)
      return;
   /* RetroArch's plain text display neither wraps nor scrolls, so a player's
    * line fits a 1280-pixel window at its default size: 62 characters. */
   if (refused)
      player = "This state needs N64 speed. Set Game Speed and restart.";
   else if (!state)
      player = "State saved at Full speed may misbehave. Use an in-game save.";
   else if (!running)
      player = "State saved at N64 speed may misbehave. Use an in-game save.";
   if (refused)
      snprintf(line, sizeof(line), "Savestate: made with accurate timing enabled; it cannot load with "
            "the option disabled while its RSP time slice is due. Enable the option and restart to load it.");
   else if (state && running)
      snprintf(line, sizeof(line), "Savestate: made with accurate timing members 0x%x, loaded with members "
            "0x%x; the running setting is kept, so timing may differ from the run that saved it.",
            (unsigned)state, (unsigned)running);
   else
      snprintf(line, sizeof(line), "Savestate: made with accurate timing %s, loaded with it %s; the option "
            "stays %s, so timing may differ from the run that saved it.",
            state ? "enabled" : "disabled", running ? "enabled" : "disabled",
            running ? "enabled" : "disabled");
   savestate_warning(line, player);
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
   uint32_t made_accurate = 0;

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
      size_t qlen = EVENT_QUEUE_SAVE_SIZE + rdp_trailer_size() + SAVESTATE_PI_CHUNK_SIZE +
         SAVESTATE_DEVICE_CHUNKS_SIZE + RSP_TRAILER_SIZE +
         slice_chunk_size() + live_rdp_chunk_size() + accurate_chunk_size() + rdp_time_chunk_size() + rdp_depth_chunk_size() + vi_chunk_size() + dp_chunk_size() +
         hidden_chunk_size() + CPU_CHUNK_SIZE + SAVESTATE_IRQ_CHUNK_SIZE + CLOCK_CHUNK_SIZE +
         cpu_time_chunk_size() + rdram_bus_chunk_size() + transferpak_chunk_size() + dd_chunk_size();
      if (!data || full == 0 || qlen > full || size < full - qlen + 4)
         return 0;
      /* A legacy engine cannot resume a slice event. Check before touching
       * machine state. Idle prototype states have no such dependency. */
      size_t prefix = full - qlen;
      size_t offset = 0;
      made_accurate = state_accurate_timing(data + prefix, size - prefix);
      while (offset + 8 <= size - prefix) {
         uint32_t type = read_le32(data + prefix + offset);
         if (type == UINT32_MAX) break;
         if (type == RSP_SLICE_INT && !g_dev.sp.timeslice) {
            if (made_accurate != savestate_accurate_timing)
               warn_accurate_timing(made_accurate, savestate_accurate_timing, 1);
            return 0;
         }
         offset += 8;
      }
   }

   /* Read and check Mupen64Plus magic number. */
   if(strncmp((char *)curr, savestate_magic, 8)!=0)
      return 0;

   rsp_settle();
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
   /* MI_MODE carries repeat mode and its count; derive the store gates. */
   mi_repeat_mode_changed(&g_dev.r4300);
   curr += 4; /* Padding from old implementation. */
   curr += 8; // Duplicated MI intr flags and padding from old implementation

   g_dev.pi.regs[PI_DRAM_ADDR_REG] = GETDATA(curr, uint32_t);
   g_dev.pi.regs[PI_CART_ADDR_REG] = GETDATA(curr, uint32_t);
   g_dev.pi.regs[PI_RD_LEN_REG] = GETDATA(curr, uint32_t);
   g_dev.pi.regs[PI_WR_LEN_REG] = GETDATA(curr, uint32_t);
   const uint32_t pi_status = GETDATA(curr, uint32_t);
   g_dev.pi.regs[PI_STATUS_REG] = pi_status & PI_STATUS_MASK;
   g_dev.r4300.cached_load = pi_status >> PI_CACHED_LOAD_SHIFT;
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
   g_dev.ri.cold = 0;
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

   /* The body has no slot for the buffers' addresses; PRAI (read below)
    * carries them. A state without PRAI gets both from AI_DRAM_ADDR, which is
    * the waiting buffer's when two are queued. */
   g_dev.ai.fifo[0].address = g_dev.ai.regs[AI_DRAM_ADDR_REG];
   g_dev.ai.fifo[1].address = g_dev.ai.regs[AI_DRAM_ADDR_REG];
   ai_format_after_load(&g_dev.ai);

   g_dev.dp.dpc_regs[DPC_START_REG] = GETDATA(curr, uint32_t);
   g_dev.dp.dpc_regs[DPC_END_REG]   = GETDATA(curr, uint32_t);
   g_dev.dp.dpc_regs[DPC_CURRENT_REG] = GETDATA(curr, uint32_t);
   const uint32_t cpu_dpc_clock = GETDATA(curr, uint32_t); /* Former padding. */
   uint32_t dpc_status = GETDATA(curr, uint32_t);
   /* Lists wait only behind a freeze, and a second one only with its START held
    * (write_dpc_end). Version 0.4.0 does not know these bits: once it has loaded
    * such a state, they stay in the ones it saves. */
   if (!(dpc_status & DPC_STATUS_FREEZE))
      dpc_status &= ~DPC_STATUS_DMA_BUSY;
   if ((dpc_status & (DPC_STATUS_FREEZE | DPC_STATUS_START_VALID)) != (DPC_STATUS_FREEZE | DPC_STATUS_START_VALID))
      dpc_status &= DPC_STATUS_MASK & ~DPC_STATUS_END_VALID;
   g_dev.dp.dpc_regs[DPC_STATUS_REG] = dpc_status & DPC_STATUS_MASK;
   g_dev.dp.unread_end = (dpc_status & ~DPC_STATUS_MASK) >> DPC_UNREAD_END_SHIFT;
   curr += 11; /* Duplicated DPC status flags. */
   g_dev.dp.dpc_clock_phase = GETDATA(curr, uint8_t);
   if (g_dev.dp.dpc_clock_phase >= 3)
      g_dev.dp.dpc_clock_phase = 0;
   g_dev.dp.dpc_regs[DPC_CLOCK_REG] = GETDATA(curr, uint32_t);
   g_dev.dp.dpc_cpu_clock = ((cpu_dpc_clock & ~DPC_CLOCK_MASK) == CPU_DPC_CLOCK_STATE_TAG
         ? cpu_dpc_clock : g_dev.dp.dpc_regs[DPC_CLOCK_REG]) & DPC_CLOCK_MASK;
   g_dev.dp.dpc_regs[DPC_BUFBUSY_REG] = GETDATA(curr, uint32_t);
   g_dev.dp.dpc_regs[DPC_PIPEBUSY_REG] = GETDATA(curr, uint32_t);
   g_dev.dp.dpc_regs[DPC_TMEM_REG] = GETDATA(curr, uint32_t);

   g_dev.dp.dps_regs[DPS_TBIST_REG] = GETDATA(curr, uint32_t);
   g_dev.dp.dps_regs[DPS_TEST_MODE_REG] = GETDATA(curr, uint32_t);
   g_dev.dp.dps_regs[DPS_BUFTEST_ADDR_REG] = GETDATA(curr, uint32_t);
   g_dev.dp.dps_regs[DPS_BUFTEST_DATA_REG] = GETDATA(curr, uint32_t);

   COPYARRAY(g_dev.ri.rdram.dram, curr, uint32_t, RDRAM_MAX_SIZE/4);
   /* Before savestates_load_set_pc, which drops all decoded code. */
   if (savestate_rdram_loaded)
      savestate_rdram_loaded();
   COPYARRAY(g_dev.sp.mem, curr, uint32_t, SP_MEM_SIZE/4);
   if (g_dev.sp.timeslice && rsp.imemChanged) rsp.imemChanged();
   COPYARRAY(g_dev.si.pif.ram, curr, uint8_t, PIF_RAM_SIZE);

   g_dev.pi.use_flashram = GETDATA(curr, int);
   g_dev.pi.flashram.mode = GETDATA(curr, int);
   g_dev.pi.flashram.status = GETDATA(curr, unsigned long long);
   g_dev.pi.flashram.erase_offset = GETDATA(curr, unsigned int);
   g_dev.pi.flashram.write_pointer = GETDATA(curr, unsigned int);
   flashram_after_load(&g_dev.pi);

   COPYARRAY(tlb_LUT_r, curr, unsigned int, 0x100000);
   COPYARRAY(tlb_LUT_w, curr, unsigned int, 0x100000);

   *r4300_llbit() = GETDATA(curr, unsigned int);
   COPYARRAY(r4300_regs(), curr, int64_t, 32);
   COPYARRAY(cp0_regs, curr, uint32_t, 32);
   g_dev.dp.dpc_clock_last_count = cp0_regs[CP0_COUNT_REG];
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
   /* The PRCP chunk holds the rest of the COP0 state and marks the TLB
    * entries as complete. It is read here, from the trailers after the
    * queue, because setting PC below goes through the TLB. The queue section
    * follows PC, next_interrupt, next_vi and field (the entry gate keeps it
    * in bounds). */
   {
      const unsigned char *queue_at = curr + 16;
      const size_t left = size - (size_t)(queue_at - data);
      const size_t at = trailer_chunks_offset(queue_at, left);
      const unsigned char *cpu = at > left ? NULL :
            find_chunk(queue_at + at, left - at, cpu_chunk_magic, CPU_CHUNK_VERSION, CP0_SAVESTATE_PAYLOAD);
      cp0_savestate_load(cpu);
      tlb_complete_loaded_entries(cpu != NULL);
   }

   savestates_load_set_pc(GETDATA(curr, uint32_t));

   *r4300_next_interrupt() = GETDATA(curr, unsigned int);
   g_dev.vi.next_vi  = GETDATA(curr, unsigned int);
   g_dev.vi.raster.field = GETDATA(curr, unsigned int) & 1;

   /* The event queue is the final, variable-length section of the
    * serialized state (terminator included); a fixed 1024-byte copy
    * reads past the end of the caller's buffer. Clamp to the bytes
    * actually remaining. */
   remaining = size - (size_t)(curr - data);
   memset(queue, 0xFF, sizeof(queue));      /* 0xFFFFFFFF = terminator */
   memcpy(queue, curr, remaining < sizeof(queue) ? remaining : sizeof(queue));
   to_little_endian_buffer(queue, 4, 256);
   chunks = load_rdp_trailer(curr, remaining);
   {
      const unsigned char *phase = chunks > remaining ? NULL :
         find_chunk(curr + chunks, remaining - chunks, "PRIQ", 1, 1);
      /* A state without PRMC (saved before the master clock) gets its clock
       * and event times from Count. */
      const unsigned char *clock = chunks > remaining ? NULL :
         find_chunk(curr + chunks, remaining - chunks, clock_chunk_magic,
            CLOCK_CHUNK_VERSION, SCHEDULER_SAVE_SIZE);
      load_eventqueue_infos(queue, phase && *phase <= 1 ? *phase : -1, clock);
   }

   *r4300_last_addr() = *r4300_pc();
   /* The bus value of a CPU write in flight (its deadline came with the
    * queue). Without the chunk the value is unknown, so the write is
    * finished here: the state loads with no write in flight. */
   {
      const unsigned char *pi_bus = chunks > remaining ? NULL :
            find_chunk(curr + chunks, remaining - chunks, pi_chunk_magic,
               PI_CHUNK_VERSION, SAVESTATE_PI_PAYLOAD);
      uint32_t unknown;
      g_dev.pi.cart_rom.last_write = pi_bus ? read_le32(pi_bus) : 0;
      if (!pi_bus)
         pi_finish_io_write(&g_dev.pi, &unknown);
   }
   /* Without the chunk nothing of a load is still to come: its bytes are in
    * the state's RDRAM. */
   {
      const unsigned char *load = chunks > remaining ? NULL :
            find_chunk(curr + chunks, remaining - chunks, pi_load_chunk_magic,
               PI_LOAD_CHUNK_VERSION, SAVESTATE_PI_LOAD_PAYLOAD);
      const uint32_t left = load ? read_le32(load + 8) : 0;

      memset(&g_dev.pi.load, 0, sizeof(g_dev.pi.load));
      /* The next piece lands at the PI event, so there is no load without one. */
      if (left & 0x1FFFFFF && has_interrupt_event(PI_INT) &&
            (g_dev.pi.regs[PI_STATUS_REG] & PI_STATUS_DMA_BUSY))
      {
         g_dev.pi.load.cart  = read_le32(load) & ~UINT32_C(1);
         g_dev.pi.load.dram  = read_le32(load + 4) & 0xFFFFFE;
         g_dev.pi.load.left  = left & 0x1FFFFFF;
         g_dev.pi.load.first = left >> 31;
         g_dev.pi.load.due   = read_le_time(load + 12);
      }
   }
   /* Without the chunk no read is in flight: cores that did not write it
    * put a read's bytes in RDRAM when it was requested. */
   {
      const unsigned char *si_state = chunks > remaining ? NULL :
            find_chunk(curr + chunks, remaining - chunks, si_chunk_magic,
               SI_CHUNK_VERSION, SAVESTATE_SI_PAYLOAD);
      g_dev.si.read_pending = si_state ? si_state[0] & 1 : 0;
      g_dev.si.pif.cic_challenge = si_state ? si_state[1] & 1 : 0;
      g_dev.si.frame_parsed = si_state ? master_clock_now() +
            ((si_state[1] | (mclock_t)si_state[2] << 8 | (mclock_t)(si_state[3] & 0x07) << 16) >> 1) : 0;
      if (si_state)
         load_paks(si_state[0] >> 1 | (unsigned)(si_state[3] >> 3) << 7);
      else
         load_paks(0);
   }
   /* A state made without device time has no raster (no chunk, or one at its
    * idle values: a raster's next event is never at time zero) and one
    * pending VI event, the vertical interrupt of a machine that had none.
    * With device time a field starts there: the other field of an interlaced
    * picture, which that interrupt would have turned over to. */
   {
      const unsigned char *raster = chunks > remaining ? NULL :
            find_chunk(curr + chunks, remaining - chunks, vi_timing_chunk_magic,
               VI_TIMING_CHUNK_VERSION, SAVESTATE_VI_TIMING_PAYLOAD);
      mclock_t field_start = 0;
      uint32_t flags;

      if (g_dev.vi.device_time && (!raster || read_le_time(raster + 16) == 0))
      {
         raster = NULL;
         if (!scheduled_event_time(VI_INT, &field_start))
            field_start = 0;
         g_dev.vi.raster.field ^= (g_dev.vi.regs[VI_STATUS_REG] >> 6) & 1;
      }
      flags = raster ? read_le32(raster + 24) : 0;
      g_dev.vi.raster.line       = raster ? read_le32(raster) : 0;
      g_dev.vi.raster.remainder  = raster ? read_le32(raster + 4) : 0;
      g_dev.vi.raster.line_start = raster ? read_le_time(raster + 8) : field_start;
      g_dev.vi.next_event        = raster ? read_le_time(raster + 16) : field_start;
      g_dev.vi.field_ended       = flags & 1;
      g_dev.vi.frame_due         = (flags >> 1) & 1;
      g_dev.vi.origin_written    = 0;
      g_dev.vi.raster.leap       = ((flags >> 8) & 7) % 5;
      g_dev.vi.cut_lines         = (flags >> 16) & 0xfff;
      g_dev.vi.line_until        = 0;
      /* Without device time each frame end is queued a field after next_vi,
       * which a machine with it leaves at its first field. Left there, every
       * field since power-on would end before the game goes on. The field's
       * length, which such a machine never sets either, gives VI_CURRENT and
       * the time a sound buffer plays. At full speed next_vi is the queued
       * frame end, and the length stays: the registers may be the next
       * field's by now. */
      if (!g_dev.vi.device_time && has_interrupt_event(VI_INT)
            && g_dev.vi.next_vi != get_event(VI_INT))
      {
         g_dev.vi.next_vi = get_event(VI_INT);
         g_dev.vi.delay   = vi_field_count(&g_dev.vi);
      }
   }
   /* The buffers' own addresses, with or without device time: from
    * AI_DRAM_ADDR alone, a load with two buffers queued would hand over the
    * waiting buffer in place of the rest of the one playing. */
   {
      const unsigned char *ai = chunks > remaining ? NULL :
            find_chunk(curr + chunks, remaining - chunks, ai_chunk_magic,
               AI_CHUNK_VERSION, SAVESTATE_AI_PAYLOAD);
      const uint32_t flags = ai ? read_le32(ai + 20) : 0;
      mclock_t end;

      if (ai)
      {
         g_dev.ai.fifo[0].address = read_le32(ai);
         g_dev.ai.fifo[1].address = read_le32(ai + 4);
      }
      /* Idle time counts on from the loaded clock. */
      g_dev.ai.idle_from  = master_clock_now();
      g_dev.ai.idle_known = 1;
      g_dev.ai.dma_end   = ai ? read_le_time(ai + 8) : 0;
      g_dev.ai.remainder = ai ? read_le32(ai + 16) : 0;
      g_dev.ai.carry     = (flags & AI_TIMES_CURRENT) && (flags & 1);
      load_motors(flags >> MOTORS_SHIFT);

      if (!(flags & AI_TIMES_CURRENT))
      {
         struct ai_dma *fifo = g_dev.ai.fifo;
         const uint32_t status = g_dev.ai.regs[AI_STATUS_REG];
         /* The buffer after this one starts 8 KiB further on (take_carry). */
         const int carry = fifo[0].length != 0
            && ((fifo[0].address + fifo[0].length) & 0x1fff) == 0;

         /* 0.4.0 and older gave every buffer of Twisted Edge the first one's
          * address, also the one waiting, which the game had written 8 KiB
          * lower for the carry. Only the title can tell: with 8 KiB buffers
          * that follow each other the same address twice is right. */
         if (g_dev.r4300.special_rom == TWISTED_EDGE && carry
               && (status & UINT32_C(0x80000000)) && fifo[1].address == fifo[0].address)
            fifo[1].address = (fifo[1].address - 0x2000) & UINT32_C(0x00fffff8);
         /* With the AI idle the last buffer's carry still waits. Only 0.4.0
          * saved it; the buffer is in every state. */
         if (!(status & UINT32_C(0x40000000)))
            g_dev.ai.carry = fifo[0].length != 0 ? carry : flags & 1;
      }

      /* A buffer in flight that an earlier core started has no end time, or
       * that of a buffer long over. It ends at its AI event, and the body's
       * duration for it is in Count: the buffers behind it are timed from that
       * end. That core gave its interrupt at the end of a buffer and not at
       * the start. With one waiting, its start gives the interrupt; without,
       * the game is still owed the one that asks for the next buffer, and gets
       * it now. When the end time is the event's, this core started the buffer
       * and an earlier one only saved it again: nothing is owed. */
      if (!(flags & AI_TIMES_CURRENT) && scheduled_event_time(AI_INT, &end)
            && g_dev.ai.dma_end != end)
      {
         const uint64_t duration = (uint64_t)mclock_from_count(g_dev.ai.fifo[0].duration);
         g_dev.ai.dma_end = end;
         g_dev.ai.fifo[0].duration = duration < UINT32_MAX ? (uint32_t)duration : UINT32_MAX;
         if (!(g_dev.ai.regs[AI_STATUS_REG] & UINT32_C(0x80000000)))
            signal_rcp_interrupt(&g_dev.r4300, MI_INTR_AI);
      }
   }
   /* Without the chunk the pak is off, as a game finds it before it starts
    * an exchange. */
   if (plugged_transferpak())
   {
      struct transferpak *tpk = plugged_transferpak();
      struct gb_cart *cart = &tpk->gb_cart;
      const unsigned char *pak = chunks > remaining ? NULL :
            find_chunk(curr + chunks, remaining - chunks, transferpak_chunk_magic,
               TRANSFERPAK_CHUNK_VERSION, TRANSFERPAK_PAYLOAD);

      tpk->enabled      = pak ? pak[0] & 1 : 0;
      tpk->bank         = pak ? pak[1] & 3 : 0;
      tpk->cart_enabled = pak ? pak[2] & 1 : 0;
      tpk->reset_state  = pak ? pak[3] & 3 : 3;
      cart->rom_bank    = pak ? (pak[4] | pak[5] << 8) & 0x1ff : 1;
      cart->ram_bank    = pak ? pak[6] & 0x0f : 0;
      cart->ram_enabled = pak ? pak[7] & 1 : 0;
      cart->mode        = pak ? pak[8] & 0x0f : 0;
      /* The clock's registers end there. */
      if (cart->mapper == GB_MBC3 && cart->ram_bank > 0x0c)
         cart->ram_bank = 0;
   }
   if (savestate_dd_set)
   {
      const unsigned char *drive = chunks > remaining ? NULL :
            find_chunk(curr + chunks, remaining - chunks, dd_chunk_magic, DD_CHUNK_VERSION, SAVESTATE_DD_PAYLOAD);
      if (drive)
         savestate_dd_set(drive);
   }
   /* A state with a PRSP trailer restores the RSP task lock and register file.
    * One without it (saved before the trailer existed) drops the lock and gets
    * the registers of a powered-on RSP. With the live ones the game would run
    * on differently depending on what the RSP ran before the load. */
   const int rsp_known = chunks <= remaining && rsp_trailer_apply(&g_dev.sp, curr + chunks, remaining - chunks);
   if (!rsp_known)
   {
      struct rsp_arch_state power_on;
      g_dev.sp.rsp_task_locked = 0;
      rsp_state_power_on(&power_on);
      if (rsp.setState)
         rsp.setState(&power_on);
   }
   g_dev.sp.active = 0;
   if (g_dev.sp.timeslice) {
      /* Either version's first three fields are the same. Version 1 has no
       * pipeline history; the RSP then resumes with an idle pipeline. */
      const unsigned char *slice = chunks > remaining ? NULL :
         find_chunk(curr + chunks, remaining - chunks, "PRTS", 2, SLICE_PAYLOAD + RSP_PIPELINE_PAYLOAD);
      if (g_dev.sp.stalls)
         rsp_pipeline_apply(slice ? slice + SLICE_PAYLOAD : NULL);
      if (!slice && chunks <= remaining)
         slice = find_chunk(curr + chunks, remaining - chunks, "PRTS", 1, SLICE_PAYLOAD);
      if (slice && has_interrupt_event(RSP_SLICE_INT)) {
         g_dev.sp.active = 1;
         /* The RSP runs what it is behind by in one go; a damaged state must
          * not make that minutes. */
         const uint32_t behind = read_le32(slice), phase = read_le32(slice + 4);
         g_dev.sp.last_count = cp0_regs[CP0_COUNT_REG] - (behind < 0x100000 ? behind : 0);
         g_dev.sp.phase = phase < 0x100000 ? phase : 0;
         g_dev.sp.graphics = read_le32(slice + 8);
      } else if (!slice) {
         /* Made at full speed. A task that yielded goes on as a live instruction
          * stream. So does one that has not begun: up to 0.4.0 a graphics task
          * started while the RDP was frozen waited for the end of the freeze, with
          * nothing in the state but a running RSP, and nothing else would start it
          * now. Its SP_INT, if any, is the task's before it. In a state without the
          * RSP's registers it may be a yielded task's, which cannot go on. */
         const int yielded = g_dev.sp.rsp_task_locked != 0;
         const int waits = (g_dev.dp.dpc_regs[DPC_STATUS_REG] & DPC_STATUS_FREEZE) &&
                           g_dev.sp.mem[0xfc0/4] == 1 && (rsp_known || !has_interrupt_event(SP_INT));
         if (yielded)
            remove_event(SP_INT);
         g_dev.sp.rsp_task_locked = 0;
         if (!(g_dev.sp.regs[SP_STATUS_REG] & SP_STATUS_HALT) && (yielded || waits))
            do_SP_Task(&g_dev.sp);
      }
   }
   if (savestate_live_rdp_set)
   {
      const unsigned char *live = chunks > remaining ? NULL :
            find_chunk(curr + chunks, remaining - chunks, "PRRG", 1, SAVESTATE_LIVE_RDP_PAYLOAD);
      /* States made at full speed by 0.4.0 and older have no such chunk, and one
       * saved while no renderer ran holds no registers. Loaded at full speed they
       * keep the registers and TMEM of the session, which games that set some of
       * them only at boot need. */
      if ((live && live[SAVESTATE_LIVE_RDP_GIVEN] == 1) || g_dev.sp.timeslice)
         savestate_live_rdp_set(live, chunks > remaining ? NULL :
               find_chunk(curr + chunks, remaining - chunks, "PRTL", 1, SAVESTATE_TEXTURE_LOADS_PAYLOAD));
   }
   /* A state without a PRDT chunk was made with the RDP immediate, so it has
    * no work in progress. */
   if (g_dev.dp.device_time)
   {
      const unsigned char *work = chunks > remaining ? NULL :
            find_chunk(curr + chunks, remaining - chunks, rdp_time_chunk_magic,
               RDP_TIME_CHUNK_VERSION, RDP_TIME_SAVE_SIZE);
      const unsigned char *second = work || chunks > remaining ? NULL :
            find_chunk(curr + chunks, remaining - chunks, rdp_time_chunk_magic, 2u, RDP_TIME_SAVE_SIZE_2);
      const unsigned char *first = work || second || chunks > remaining ? NULL :
            find_chunk(curr + chunks, remaining - chunks, rdp_time_chunk_magic, 1u, RDP_TIME_SAVE_SIZE_1);
      unsigned char padded[RDP_TIME_SAVE_SIZE] = { 0 };

      /* Each version is the start of the next. With the rest zero, the work in
       * progress ends when it did, whatever takes the bus; in version 2 whatever
       * the CPU takes. */
      if (first)
         memcpy(padded, first, RDP_TIME_SAVE_SIZE_1);
      else if (second)
         memcpy(padded, second, RDP_TIME_SAVE_SIZE_2);
      rdp_time_load_state(&g_dev.dp.time, master_clock_now(), first || second ? padded : work);
      if (rdp_depth_followed())
         rdp_depth_load(rdp_depth_followed(), chunks > remaining ? NULL :
               find_chunk(curr + chunks, remaining - chunks, rdp_depth_chunk_magic,
                  RDP_DEPTH_CHUNK_VERSION, RDP_DEPTH_SAVE_SIZE));
   }
   else
      /* Made with drawing in progress, for a session where drawing takes no
       * time: nothing would ever end it. */
      g_dev.dp.dpc_regs[DPC_STATUS_REG] &= ~(DPC_STATUS_PIPE_BUSY | DPC_STATUS_CMD_BUSY);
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
   /* Without a PRCT chunk (a state made with the CPU time switch off) the
    * cost model starts from its power-on state. */
   if (savestate_cpu_time_set)
      savestate_cpu_time_set(chunks > remaining ? NULL :
            find_chunk(curr + chunks, remaining - chunks, cpu_time_chunk_magic,
               CPU_TIME_CHUNK_VERSION, SAVESTATE_CPU_TIME_PAYLOAD));
   rdram_bus_load(&g_dev.ri.bus, rdram_bus_chunk_time(), chunks > remaining ? NULL :
         find_chunk(curr + chunks, remaining - chunks, "PRRB", RDRAM_BUS_CHUNK_VERSION, RDRAM_BUS_SAVE_SIZE));
   cp0_random_load(cp0_regs[CP0_RANDOM_REG]);
   vi_ensure_frame_end(&g_dev.vi);

   if (made_accurate != savestate_accurate_timing)
      warn_accurate_timing(made_accurate, savestate_accurate_timing, 0);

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

static int fill_cpu_time(unsigned char *payload, size_t size)
{
   (void)size;
   savestate_cpu_time_get(payload);
   return 1;
}

static int fill_rdram_bus(unsigned char *payload, size_t size)
{
   (void)size;
   rdram_bus_save(&g_dev.ri.bus, rdram_bus_chunk_time(), payload);
   return 1;
}

static int fill_rdp_time(unsigned char *payload, size_t size)
{
   (void)size;
   rdp_time_save(&g_dev.dp.time, payload);
   return 1;
}

static int fill_rdp_depth(unsigned char *payload, size_t size)
{
   const struct rdp_depth *depth = rdp_depth_followed();

   (void)size;
   if (!depth) /* out of memory */
      return 0;
   rdp_depth_save(depth, payload);
   return 1;
}

/* Three bits a port: the pak that was last seen there, and whether the game
 * has yet to be told that it is a new one. 0 for an empty slot, but 4 in port
 * 1: cores that did not save the paks left all bits 0. */
static unsigned save_paks(void)
{
   enum { EMPTY = 4 };
   unsigned i, paks = 0;

   for (i = 0; i < GAME_CONTROLLERS_COUNT; ++i)
   {
      const struct game_controller* cont = &g_dev.si.pif.controllers[i];
      paks |= ((unsigned)cont->slot | (unsigned)cont->new_pak << 2) << (3 * i);
   }
   return paks & 7 ? paks : paks | EMPTY;
}

static int fill_si_state(unsigned char *payload, size_t size)
{
   /* The parse and the write before it are under 2^18 units together. */
   const mclock_t left = g_dev.si.frame_parsed - master_clock_now();
   const uint32_t parsing = left > 0 ? (uint32_t)left << 1 : 0;
   const unsigned paks = save_paks();

   memset(payload, 0, size);
   payload[0] = (unsigned char)((g_dev.si.read_pending != 0) | (paks & 0x7f) << 1);
   payload[1] = (parsing & 0xff) | (g_dev.si.pif.cic_challenge != 0);
   payload[2] = (parsing >> 8) & 0xff;
   payload[3] = (unsigned char)(((parsing >> 16) & 0x07) | (paks >> 7) << 3);
   return 1;
}

static int fill_vi_timing(unsigned char *payload, size_t size)
{
   (void)size;
   write_le32(payload, g_dev.vi.raster.line);
   write_le32(payload + 4, g_dev.vi.raster.remainder);
   write_le_time(payload + 8, g_dev.vi.raster.line_start);
   write_le_time(payload + 16, g_dev.vi.next_event);
   write_le32(payload + 24, (g_dev.vi.field_ended != 0) | ((g_dev.vi.frame_due != 0) << 1) | (g_dev.vi.raster.leap << 8)
         | (g_dev.vi.cut_lines << 16));
   return 1;
}

static int fill_pi_load(unsigned char *payload, size_t size)
{
   memset(payload, 0, size);
   if (g_dev.pi.load.left)
   {
      write_le32(payload, g_dev.pi.load.cart);
      write_le32(payload + 4, g_dev.pi.load.dram);
      write_le32(payload + 8, g_dev.pi.load.left | (uint32_t)(g_dev.pi.load.first != 0) << 31);
      write_le_time(payload + 12, g_dev.pi.load.due);
   }
   return 1;
}

static int fill_ai_state(unsigned char *payload, size_t size)
{
   (void)size;
   write_le32(payload, g_dev.ai.fifo[0].address);
   write_le32(payload + 4, g_dev.ai.fifo[1].address);
   write_le_time(payload + 8, g_dev.ai.dma_end);
   write_le32(payload + 16, g_dev.ai.remainder);
   write_le32(payload + 20, (g_dev.ai.carry != 0) | AI_TIMES_CURRENT | save_motors() << MOTORS_SHIFT);
   return 1;
}

static int fill_transferpak(unsigned char *payload, size_t size)
{
   const struct transferpak *tpk = plugged_transferpak();

   memset(payload, 0, size);
   payload[0] = tpk->enabled;
   payload[1] = tpk->bank;
   payload[2] = tpk->cart_enabled;
   payload[3] = tpk->reset_state;
   payload[4] = (unsigned char)tpk->gb_cart.rom_bank;
   payload[5] = (unsigned char)(tpk->gb_cart.rom_bank >> 8);
   payload[6] = tpk->gb_cart.ram_bank;
   payload[7] = tpk->gb_cart.ram_enabled;
   payload[8] = tpk->gb_cart.mode;
   return 1;
}

static int fill_dd(unsigned char *payload, size_t size)
{
   (void)size;
   savestate_dd_get(payload);
   return 1;
}

static int fill_live_rdp(unsigned char *payload, size_t size)
{
   (void)size;
   savestate_live_rdp_get(payload);
   return 1;
}

static int fill_texture_loads(unsigned char *payload, size_t size)
{
   (void)size;
   savestate_texture_loads_get(payload);
   return 1;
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
   /* The register's unused bits carry an RDRAM address for one title (cached_load);
    * zero otherwise, as in older states. */
   WRITEDATA(writer, uint32_t, g_dev.pi.regs[PI_STATUS_REG] | g_dev.r4300.cached_load << PI_CACHED_LOAD_SHIFT);
   WRITEDATA(writer, uint32_t, g_dev.pi.regs[PI_BSD_DOM1_LAT_REG]);
   WRITEDATA(writer, uint32_t, g_dev.pi.regs[PI_BSD_DOM1_PWD_REG]);
   WRITEDATA(writer, uint32_t, g_dev.pi.regs[PI_BSD_DOM1_PGS_REG]);
   WRITEDATA(writer, uint32_t, g_dev.pi.regs[PI_BSD_DOM1_RLS_REG]);
   WRITEDATA(writer, uint32_t, g_dev.pi.regs[PI_BSD_DOM2_LAT_REG]);
   WRITEDATA(writer, uint32_t, g_dev.pi.regs[PI_BSD_DOM2_PWD_REG]);
   WRITEDATA(writer, uint32_t, g_dev.pi.regs[PI_BSD_DOM2_PGS_REG]);
   WRITEDATA(writer, uint32_t, g_dev.pi.regs[PI_BSD_DOM2_RLS_REG]);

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
   WRITEDATA(writer, uint32_t, CPU_DPC_CLOCK_STATE_TAG | g_dev.dp.dpc_cpu_clock);
   /* The register's unused bits carry the end of a list that waits behind a
    * freeze with another one after it; zero otherwise, as in older states. */
   WRITEDATA(writer, uint32_t, g_dev.dp.dpc_regs[DPC_STATUS_REG] | g_dev.dp.unread_end << DPC_UNREAD_END_SHIFT);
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
   /* Older states write zero here, which is also a valid clock phase. */
   WRITEDATA(writer, uint8_t, g_dev.dp.dpc_clock_phase);
   WRITEDATA(writer, uint32_t, g_dev.dp.dpc_regs[DPC_CLOCK_REG]);
   WRITEDATA(writer, uint32_t, g_dev.dp.dpc_regs[DPC_BUFBUSY_REG]);
   WRITEDATA(writer, uint32_t, g_dev.dp.dpc_regs[DPC_PIPEBUSY_REG]);
   WRITEDATA(writer, uint32_t, g_dev.dp.dpc_regs[DPC_TMEM_REG]);

   WRITEDATA(writer, uint32_t, g_dev.dp.dps_regs[DPS_TBIST_REG]);
   WRITEDATA(writer, uint32_t, g_dev.dp.dps_regs[DPS_TEST_MODE_REG]);
   WRITEDATA(writer, uint32_t, g_dev.dp.dps_regs[DPS_BUFTEST_ADDR_REG]);
   WRITEDATA(writer, uint32_t, g_dev.dp.dps_regs[DPS_BUFTEST_DATA_REG]);

   WRITEARRAY(writer, g_dev.ri.rdram.dram, uint32_t, RDRAM_MAX_SIZE/4);
   if (writer->data && savestate_rdram_saved)
      savestate_rdram_saved(writer->data + writer->offset - RDRAM_MAX_SIZE);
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
   WRITEDATA(writer, unsigned int, g_dev.vi.raster.field);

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
      unsigned char chunk[CPU_CHUNK_SIZE];
      memcpy(chunk, cpu_chunk_magic, 4);
      write_le32(chunk + 4, CPU_CHUNK_VERSION);
      write_le32(chunk + 8, CP0_SAVESTATE_PAYLOAD);
      cp0_savestate_write(chunk + 12);
      WRITEARRAY(writer, chunk, unsigned char, CPU_CHUNK_SIZE);
   }

   {
      unsigned char chunk[CLOCK_CHUNK_SIZE];
      memcpy(chunk, clock_chunk_magic, 4);
      write_le32(chunk + 4, CLOCK_CHUNK_VERSION);
      write_le32(chunk + 8, SCHEDULER_SAVE_SIZE);
      /* Measuring needs only the size and reads no machine state. */
      if (writer->data)
         save_master_clock(chunk + 12);
      else
         memset(chunk + 12, 0, SCHEDULER_SAVE_SIZE);
      WRITEARRAY(writer, chunk, unsigned char, CLOCK_CHUNK_SIZE);
   }

   {
      /* Always present, and 0 without a write in flight (the latch is not
       * observable then), so identical moments give identical files. */
      unsigned char chunk[SAVESTATE_PI_CHUNK_SIZE];
      memcpy(chunk, pi_chunk_magic, 4);
      write_le32(chunk + 4, PI_CHUNK_VERSION);
      write_le32(chunk + 8, SAVESTATE_PI_PAYLOAD);
      write_le32(chunk + 12, writer->data && pi_write_pending() ? g_dev.pi.cart_rom.last_write : 0);
      WRITEARRAY(writer, chunk, unsigned char, SAVESTATE_PI_CHUNK_SIZE);
   }

   if (!write_chunk(writer, si_chunk_magic, SI_CHUNK_VERSION, SAVESTATE_SI_PAYLOAD, fill_si_state))
      return 0;
   if (!write_chunk(writer, vi_timing_chunk_magic, VI_TIMING_CHUNK_VERSION, SAVESTATE_VI_TIMING_PAYLOAD,
            fill_vi_timing))
      return 0;
   if (!write_chunk(writer, ai_chunk_magic, AI_CHUNK_VERSION, SAVESTATE_AI_PAYLOAD, fill_ai_state))
      return 0;
   if (!write_chunk(writer, pi_load_chunk_magic, PI_LOAD_CHUNK_VERSION, SAVESTATE_PI_LOAD_PAYLOAD, fill_pi_load))
      return 0;

   {
      /* Always present, so identical moments give identical files; the
       * plugin refuses if its state is not architectural at this point. */
      unsigned char trailer[RSP_TRAILER_SIZE];
      if (writer->data && !rsp_trailer_write(&g_dev.sp, trailer))
         return 0;
      WRITEARRAY(writer, trailer, unsigned char, RSP_TRAILER_SIZE);
   }

   if (g_dev.sp.timeslice) {
      unsigned char chunk[12u + SLICE_PAYLOAD + RSP_PIPELINE_PAYLOAD] = { 'P', 'R', 'T', 'S' };
      write_le32(chunk + 4, g_dev.sp.stalls ? 2 : 1);
      write_le32(chunk + 8, SLICE_CHUNK_SIZE - 12u);
      if (writer->data && g_dev.sp.active) {
         write_le32(chunk + 12, r4300_cp0_regs()[CP0_COUNT_REG] - g_dev.sp.last_count);
         write_le32(chunk + 16, g_dev.sp.phase);
         write_le32(chunk + 20, g_dev.sp.graphics);
      }
      /* A halted RSP keeps its history too: it resumes from it. */
      if (writer->data && g_dev.sp.stalls && !rsp_pipeline_write(chunk + 12 + SLICE_PAYLOAD))
         return 0;
      WRITEARRAY(writer, chunk, unsigned char, SLICE_CHUNK_SIZE);
   }

   /* The next display list can use registers and textures an earlier one set. */
   if (savestate_live_rdp_get && !write_chunk(writer, "PRRG", 1, SAVESTATE_LIVE_RDP_PAYLOAD, fill_live_rdp))
      return 0;
   if (savestate_texture_loads_get &&
         !write_chunk(writer, "PRTL", 1, SAVESTATE_TEXTURE_LOADS_PAYLOAD, fill_texture_loads))
      return 0;

   if (savestate_accurate_timing) {
      unsigned char chunk[SAVESTATE_ACCURATE_CHUNK_SIZE];
      memcpy(chunk, accurate_chunk_magic, 4);
      write_le32(chunk + 4, ACCURATE_CHUNK_VERSION);
      write_le32(chunk + 8, SAVESTATE_ACCURATE_PAYLOAD);
      write_le32(chunk + 12, savestate_accurate_timing);
      WRITEARRAY(writer, chunk, unsigned char, SAVESTATE_ACCURATE_CHUNK_SIZE);
   }

   if (g_dev.dp.device_time &&
         !write_chunk(writer, rdp_time_chunk_magic, RDP_TIME_CHUNK_VERSION, RDP_TIME_SAVE_SIZE, fill_rdp_time))
      return 0;
   if (rdp_depth_chunk_size() &&
         !write_chunk(writer, rdp_depth_chunk_magic, RDP_DEPTH_CHUNK_VERSION, RDP_DEPTH_SAVE_SIZE, fill_rdp_depth))
      return 0;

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

   if (savestate_cpu_time_get &&
         !write_chunk(writer, cpu_time_chunk_magic, CPU_TIME_CHUNK_VERSION, SAVESTATE_CPU_TIME_PAYLOAD,
            fill_cpu_time))
      return 0;

   if (rdram_bus_chunk_size() &&
         !write_chunk(writer, "PRRB", RDRAM_BUS_CHUNK_VERSION, RDRAM_BUS_SAVE_SIZE, fill_rdram_bus))
      return 0;

   if (plugged_transferpak() &&
         !write_chunk(writer, transferpak_chunk_magic, TRANSFERPAK_CHUNK_VERSION, TRANSFERPAK_PAYLOAD,
            fill_transferpak))
      return 0;

   if (savestate_dd_get &&
         !write_chunk(writer, dd_chunk_magic, DD_CHUNK_VERSION, SAVESTATE_DD_PAYLOAD, fill_dd))
      return 0;

   {
      unsigned char chunk[SAVESTATE_IRQ_CHUNK_SIZE] = { 'P', 'R', 'I', 'Q', 1,0,0,0, 1,0,0,0, 0 };
      if (writer->data)
         chunk[12] = (unsigned char)interrupt_wrap_marker_serviced();
      WRITEARRAY(writer, chunk, unsigned char, SAVESTATE_IRQ_CHUNK_SIZE);
   }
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

   rsp_settle();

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
   r4300_cp0_regs()[CP0_RANDOM_REG] = cp0_random_save();
   rdp_sync_clock(&g_dev.dp, r4300_cp0_regs()[CP0_COUNT_REG]);

   /* The run redispatches after a save as a load would, and goes on with the
    * queue queued again event by event, so a load that queues them again too
    * ends where the saving run does. That happens before the state is
    * written, so the state records that queue, next_interrupt and wrap phase,
    * and a load restores them exactly (PRIQ). A save refused for a short
    * buffer leaves the run as it was. */
   if (size < savestates_get_m64p_size())
      return 0;
   requeue_eventqueue();

   if (!savestates_write_m64p(&writer))
      return 0;

   savestates_load_set_pc(*r4300_pc());
   *r4300_last_addr() = *r4300_pc();

   /* Deliver callback to indicate completion
    * of state saving operation */
   StateChanged(M64CORE_STATE_SAVECOMPLETE, 1);

   return 1;
}

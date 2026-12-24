/* * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * *
 *   Mupen64plus - vi_controller.c                                         *
 *   Mupen64Plus homepage: http://code.google.com/p/mupen64plus/           *
 *   Copyright (C) 2014 Bobby Smiles                                       *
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

#include "vi_controller.h"

#include "main/device_time.h"
#include "main/main.h"
#include "main/rom.h"
#include "memory/memory.h"
#include "plugin/plugin.h"
#include "rdp/rdp_time.h"
#include "r4300/cpu_timing_instrument.h"
#include "r4300/r4300_core.h"
#include "r4300/interrupt.h"
#include "r4300/cp0_private.h"

#include <string.h>

/* XXX: timing hacks */
enum { DEFAULT_CPU_COUNT_PER_SCANLINE = 1500 };
enum { NTSC_VERTICAL_RESOLUTION = 525 };

extern unsigned alternate_vi_timing;

void init_vi(struct vi_controller* vi,
      unsigned int clock, unsigned int expected_refresh_rate,
      /* unsigned int count_per_scanline, unsigned int alternate_timing, */
      struct r4300_core* r4300)
{
   vi->clock = clock;
   vi->expected_refresh_rate = expected_refresh_rate;
#if 0
   vi->count_per_scanline    = count_per_scanline;
   vi->alternate_timing      = alternate_timing;
#endif
   vi->r4300 = r4300;
}

unsigned int vi_clock_from_tv_standard(m64p_system_type tv_standard)
{
   switch(tv_standard)
   {
      case SYSTEM_PAL:
         return 49656530;
      case SYSTEM_MPAL:
         return 48628316;
      case SYSTEM_NTSC:
      default:
         return 48681812;
   }
}

unsigned int vi_expected_refresh_rate_from_tv_standard(m64p_system_type tv_standard)
{
   switch (tv_standard)
   {
      case SYSTEM_PAL:
         return 50;

      case SYSTEM_MPAL:
      case SYSTEM_NTSC:
      default:
         return 60;
   }
}

/* Initializes the VI. */
struct vi_pictures vi_pictures;

static void count_picture(const struct vi_controller* vi)
{
   enum { NEW_PICTURE = 0x2000 }; /* bytes */
   struct vi_pictures *p = &vi_pictures;
   const uint32_t origin = vi->regs[VI_ORIGIN_REG] & 0xffffff;

   p->fields++;
   if ((origin > p->origin ? origin - p->origin : p->origin - origin) >= NEW_PICTURE)
   {
      if (p->count && p->fields - p->last > p->longest)
         p->longest = p->fields - p->last;
      p->count++;
      p->last = p->fields;
   }
   p->origin = origin;
}

void poweron_vi(struct vi_controller* vi)
{
   memset(&vi_pictures, 0, sizeof vi_pictures);
   memset(vi->regs, 0, VI_REGS_COUNT*sizeof(uint32_t));

   memset(&vi->raster, 0, sizeof(vi->raster));
   vi->field_ended = 0;
   vi->cut_lines = 0;
   vi->frame_due = 0;
   vi->poll_due = 0;
   vi->origin_written = 0;
   vi->next_event = 0;
   vi->line_from = vi->line_until = 0;
   vi->delay = vi->next_vi = 5000;
}

/* Device time: the VI as a line counter clocked by the video clock.
 *
 * Without the development switch (main/device_time.h) the VI keeps the main
 * line's model further down: a field every (V_SYNC + 1) x 1500 Count, or what
 * the per-game tables say, with the interrupt at its start.
 *
 * A line lasts H_TOTAL + 1 video clock cycles (VI_H_SYNC bits 11:0). A field
 * has V_TOTAL + 1 half-lines (VI_V_SYNC); VI_V_CURRENT is the half-line, its
 * bit 0 the field, so the counter steps by two and a field has
 * (V_TOTAL - field) / 2 + 1 lines. With V_TOTAL odd (525: progressive) the
 * field bit never changes; with it even (524: interlaced) it flips at each
 * wrap and the two fields differ by a line. One line of each field, its
 * second, takes a leap length instead: LEAP_A or LEAP_B of VI_LEAP, chosen
 * by the bit of VI_H_SYNC's five-bit pattern for that field, which is how
 * PAL gains its extra half chroma period a field. The interrupt is raised
 * when the counter reaches the half-line V_INTR names (interrupt_lines()).
 *
 * The emulated raster is a position (line, the machine time it began at,
 * and the fraction of a master unit carried so that lines do not drift) that
 * moves only when a raster event is handled; a V_CURRENT read computes the
 * line from it without moving it. Raster events are the start of line 0,
 * where the field ends and the frontend takes the frame, and the start of an
 * interrupt line. They are precomputed one at a time in next_event. A line
 * starts at a time that need not be a Count tick; its event is taken at the
 * first tick at or after it, and the next line is timed from the line's
 * start, not from when the event was taken.
 *
 * While the VI is off (VI_CTRL's TYPE is 0, or the raster the registers
 * describe is no television's) the hardware counter does not run: V_CURRENT
 * reads line 0 and no interrupt is raised. Frames still have to end, so the
 * raster then runs with the TV standard's geometry.
 *
 * Not modelled: a leap length below H_TOTAL (it shortens the field's first
 * line on a console, with side effects on sync), which is treated as no
 * leap. */

enum
{
   VI_CTRL_TYPE_MASK = 0x3,
   VI_V_MASK         = 0x3ff,
   VI_H_TOTAL_MASK   = 0xfff,
   CUT_LINES_MAX     = 2000
};

struct vi_geometry
{
   unsigned int v_total;      /* half-lines in a field, less one */
   unsigned int line_cycles;  /* video clock cycles in a line */
   unsigned int leap_cycles;  /* and in the field's second line */
};

/* The TV standard's raster: 625 half-lines at 15625 lines a second, or 525 at
 * 15734. */
static unsigned int standard_v_total(unsigned int refresh_rate)
{
   return refresh_rate == 50 ? 625 : 525;
}

static unsigned int standard_line_cycles(unsigned int clock, unsigned int refresh_rate)
{
   return clock / (refresh_rate == 50 ? 15625 : 15734);
}

double vi_field_rate_from_tv_standard(m64p_system_type tv_standard)
{
   const unsigned int clock = vi_clock_from_tv_standard(tv_standard);
   const unsigned int rate  = vi_expected_refresh_rate_from_tv_standard(tv_standard);

   return (double)clock /
      ((double)standard_line_cycles(clock, rate) * (standard_v_total(rate) / 2 + 1));
}

static unsigned int lines_in_field(unsigned int v_total, unsigned int field)
{
   return v_total >= field ? (v_total - field) / 2 + 1 : 1;
}

/* The hardware counter runs: the VI is on and its registers describe a
 * raster of at most 200 fields a second. A faster one is no television's
 * (and would end a frame every few instructions); what a console's VI does
 * with it is not established. */
static int vi_clocking(const struct vi_controller* vi)
{
   const uint64_t field_cycles = (uint64_t)((vi->regs[VI_H_SYNC_REG] & VI_H_TOTAL_MASK) + 1)
      * lines_in_field(vi->regs[VI_V_SYNC_REG] & VI_V_MASK, 0);

   return (vi->regs[VI_STATUS_REG] & VI_CTRL_TYPE_MASK) != 0
      && field_cycles * 200 >= vi->clock;
}

/* The raster's shape in the field at position `leap` of the leap pattern. */
static void vi_geometry(const struct vi_controller* vi, unsigned int leap, struct vi_geometry* g)
{
   if (vi_clocking(vi))
   {
      const unsigned int h_total = vi->regs[VI_H_SYNC_REG] & VI_H_TOTAL_MASK;
      const unsigned int use_b   = (vi->regs[VI_H_SYNC_REG] >> (16 + leap)) & 1;
      const unsigned int h_leap  = (vi->regs[VI_LEAP_REG] >> (use_b ? 0 : 16)) & VI_H_TOTAL_MASK;

      g->v_total     = vi->regs[VI_V_SYNC_REG] & VI_V_MASK;
      g->line_cycles = h_total + 1;
      g->leap_cycles = (h_leap > h_total ? h_leap : h_total) + 1;
   }
   else
   {
      g->v_total     = standard_v_total(vi->expected_refresh_rate);
      g->line_cycles = standard_line_cycles(vi->clock, vi->expected_refresh_rate);
      g->leap_cycles = g->line_cycles;
   }
}

/* Video clock cycles from the start of line `from` to the start of line
 * `to` of the same field (`to` may be one past its last line). */
static uint64_t cycles_between_lines(const struct vi_geometry* g, unsigned int from, unsigned int to)
{
   uint64_t cycles = (uint64_t)(to - from) * g->line_cycles;

   if (from <= 1 && to > 1)
      cycles += g->leap_cycles - g->line_cycles;
   return cycles;
}

/* The line `cycles` after the start of line `from` falls in. */
static unsigned int line_after_cycles(const struct vi_geometry* g, unsigned int from, uint64_t cycles)
{
   if (from <= 1)
   {
      const uint64_t to_line_2 = cycles_between_lines(g, from, 2);

      if (cycles < to_line_2)
         return (from == 0 && cycles < g->line_cycles) ? 0 : 1;
      cycles -= to_line_2;
      from    = 2;
   }
   return from + (unsigned int)(cycles / g->line_cycles);
}

/* The lines of `field` at whose start the interrupt is raised (at most two).
 *
 * Progressive: line V_INTR / 2. Interlaced with V_INTR odd: the same, in both
 * fields. Interlaced with V_INTR even: that line in field 0 and the line
 * before it in field 1, where the half-line counter is odd and passes V_INTR
 * without equalling it; with V_INTR 0 there is none in field 1 and field 0
 * interrupts on its last line as well as its first. */
static unsigned int interrupt_lines(const struct vi_controller* vi, unsigned int field, unsigned int lines[2])
{
   const unsigned int v_total = vi->regs[VI_V_SYNC_REG] & VI_V_MASK;
   const unsigned int v_intr  = vi->regs[VI_V_INTR_REG] & VI_V_MASK;
   unsigned int count = 0;

   if ((v_total & 1) || (v_intr & 1) || !field)
      lines[count++] = v_intr >> 1;
   else if (v_intr != 0)
      lines[count++] = (v_intr >> 1) - 1;

   if (!(v_total & 1) && v_intr == 0 && !field)
      lines[count++] = v_total >> 1;
   return count;
}

static int interrupt_at(const struct vi_controller* vi, unsigned int field, unsigned int line)
{
   unsigned int lines[2];
   unsigned int count = interrupt_lines(vi, field, lines);

   while (count--)
      if (lines[count] == line)
         return 1;
   return 0;
}

/* Moves the raster to the line that machine time `target` falls in. */
static void raster_advance(const struct vi_controller* vi, struct vi_raster* raster, mclock_t target)
{
   for (;;)
   {
      const mclock_t elapsed = target - raster->line_start;
      uint64_t remainder     = raster->remainder;
      struct vi_geometry g;
      unsigned int in_field, line;
      uint64_t cycles, to_end;

      if (elapsed < 0)
         return;

      vi_geometry(vi, raster->leap, &g);
      in_field = lines_in_field(g.v_total, raster->field);
      cycles   = mclock_to_clock(elapsed, vi->clock, remainder);
      /* A line past the field's end (V_SYNC was lowered under it) is the
       * field's last. */
      to_end   = raster->line < in_field ? cycles_between_lines(&g, raster->line, in_field) : g.line_cycles;

      if (cycles >= to_end)
      {
         raster->line_start += mclock_from_clock(to_end, vi->clock, &remainder);
         raster->remainder   = (unsigned int)remainder;
         raster->line        = 0;
         raster->field      ^= !(g.v_total & 1);
         raster->leap        = (raster->leap + 1) % 5;
         continue;
      }

      line = line_after_cycles(&g, raster->line, cycles);
      raster->line_start += mclock_from_clock(
            cycles_between_lines(&g, raster->line, line), vi->clock, &remainder);
      raster->remainder   = (unsigned int)remainder;
      raster->line        = line;
      return;
   }
}

/* Sets next_event to the next raster event after the raster's line: the next
 * interrupt line still ahead in this field, else the next field. */
static void vi_schedule(struct vi_controller* vi)
{
   const struct vi_raster* raster = &vi->raster;
   uint64_t remainder = raster->remainder;
   struct vi_geometry g;
   unsigned int lines[2];
   unsigned int count, in_field, to;
   mclock_t ahead;

   vi_geometry(vi, raster->leap, &g);
   in_field = lines_in_field(g.v_total, raster->field);
   to       = raster->line < in_field ? in_field : raster->line + 1;

   count = vi_clocking(vi) ? interrupt_lines(vi, raster->field, lines) : 0;
   while (count--)
      if (lines[count] > raster->line && lines[count] < to)
         to = lines[count];

   ahead = mclock_from_clock(cycles_between_lines(&g, raster->line, to), vi->clock, &remainder);
   vi->next_event = raster->line_start + (ahead != 0 ? ahead : 1);
   vi->line_until = 0;
}

/* Handles every raster event up to machine time `now`: usually none or one. */
static void vi_catch_up(struct vi_controller* vi, mclock_t now)
{
   while (now >= vi->next_event)
   {
      raster_advance(vi, &vi->raster, vi->next_event);

      /* next_event is the start of the line the raster then stands on. A
       * loaded state that says otherwise only restarts the schedule. */
      if (vi->raster.line_start == vi->next_event)
      {
         if (vi->raster.line == 0)
         {
            vi->field_ended = 1;
            vi->cut_lines   = 0;
         }
         if (vi_clocking(vi) && interrupt_at(vi, vi->raster.field, vi->raster.line))
            raise_rcp_interrupt(vi->r4300, MI_INTR_VI);
      }
      vi_schedule(vi);
   }
}

/* Queues the VI event: at next_event, or at once when a field's end is
 * waiting to be handed to the frontend. The caller has brought Count up to
 * date. */
static void vi_queue_event(struct vi_controller* vi)
{
   if (has_interrupt_event(VI_INT))
      remove_event(VI_INT);
   if (vi->field_ended)
      schedule_event(VI_INT, 0);
   else
      schedule_event_at(VI_INT, vi->next_event);
}

/* Starts a field now and queues its VI event. */
static void vi_start_field(struct vi_controller* vi)
{
   if (!vi->device_time)
   {
      vi->delay   = vi_field_count(vi);
      vi->next_vi = r4300_cp0_regs()[CP0_COUNT_REG] + vi->delay;
      add_interrupt_event_count(VI_INT, vi->next_vi);
      return;
   }

   vi->raster.line       = 0;
   vi->raster.line_start = master_clock_now();
   vi->raster.remainder  = 0;
   vi->field_ended       = 0;
   vi->cut_lines         = 0;
   vi_schedule(vi);
   vi_queue_event(vi);
}

void vi_restart(struct vi_controller* vi)
{
   if (!vi->device_time)
   {
      vi->delay = vi->next_vi = 5000;
      add_interrupt_event_count(VI_INT, vi->next_vi);
      return;
   }

   /* Frames end whether or not the game has switched the VI on. */
   vi_start_field(vi);
}

/* The raster's times are absolute; one far from now would have vi_catch_up
 * walk every field in between, or wait for a frame that does not come. */
static int raster_is_near(const struct vi_controller* vi, mclock_t now)
{
   /* Unsigned: a damaged time may be anything. */
   const mclock_t line = (mclock_t)((uint64_t)vi->raster.line_start - (uint64_t)now);
   const mclock_t next = (mclock_t)((uint64_t)vi->next_event - (uint64_t)now);

   return !vi->device_time
      || (line >= -MCLOCK_HZ && line <= MCLOCK_HZ && next >= -MCLOCK_HZ && next <= MCLOCK_HZ);
}

void vi_ensure_frame_end(struct vi_controller* vi)
{
   if (loaded_frame_end_is_near() && raster_is_near(vi, master_clock_now()))
      return;
   restart_loaded_events();
   vi_start_field(vi);
}

/* Changes a register the raster depends on. What the raster did up to now
 * it did with the old value; the line in progress and those after it use the
 * new one. A VI switched on starts counting at line 0. */
static void vi_set_raster_reg(struct vi_controller* vi, uint32_t reg, uint32_t value)
{
   int was_clocking;
   mclock_t now;

   if (!vi->device_time)
   {
      vi->regs[reg] = value;
      return;
   }

   was_clocking = vi_clocking(vi);
   cp0_update_count();
   now = master_clock_now();
   vi_catch_up(vi, now);
   raster_advance(vi, &vi->raster, now);

   vi->regs[reg] = value;
   if (!was_clocking && vi_clocking(vi))
   {
      /* Switched off and on more often than once a field, no field would end
       * and the frontend never get control back. It gets a frame about every
       * seven fields of lines then; the game sees nothing of that. */
      vi->cut_lines += 1 + vi->raster.line;
      if (vi->cut_lines > CUT_LINES_MAX)
      {
         vi->field_ended = 1;
         vi->cut_lines   = 0;
      }
      vi->raster.line       = 0;
      vi->raster.line_start = now;
      vi->raster.remainder  = 0;
   }
   vi_schedule(vi);
   vi_queue_event(vi);
}

/* What the reads of one line of the picture take of the bus, in 1/256 RCP
 * cycles; `VI_BUS_ALL / 1024` times that, so that the fraction of lines that
 * fall between two rows of the picture need not be rounded.
 *
 * Accu64 (docs/vi-line-buffer.md there) found on a console which bytes reach
 * the line buffer. The VI reads blocks: 128 bytes of a row with replication,
 * 64 with resampling, 32 with anti-aliasing. Resampling takes the next row too
 * on a line between two rows. Full anti-aliasing takes the rows above and below,
 * and on such a line the one after. Conditional anti-aliasing takes 48 bytes,
 * of two rows on such a line, and all of the above only where a pixel is
 * partly covered, which the registers do not tell: it is charged the 48. */
static uint64_t vi_line_reads(const struct vi_controller* vi)
{
   const unsigned int type   = vi->regs[VI_STATUS_REG] & VI_CTRL_TYPE_MASK;
   const unsigned int mode   = (vi->regs[VI_STATUS_REG] >> 8) & 3;
   const unsigned int start  = (vi->regs[VI_H_START_REG] >> 16) & VI_V_MASK;
   const unsigned int end    = vi->regs[VI_H_START_REG] & VI_V_MASK;
   const unsigned int step   = vi->regs[VI_X_SCALE_REG] & 0xfff;
   const unsigned int y_step = vi->regs[VI_Y_SCALE_REG] & 0x3ff, y_start = (vi->regs[VI_Y_SCALE_REG] >> 16) & 0x3ff;
   static const uint8_t block_bytes[4] = { 32, 32, 64, 128 }, read_bytes[4] = { 32, 48, 64, 128 };
   static const uint8_t rows[4] = { 3, 1, 1, 1 }, more_rows[4] = { 1, 1, 1, 0 };
   unsigned int pixels, ahead, blocks = 1, period, between;

   if (type < 2 || end <= start)
      return 0;
   pixels = block_bytes[mode] >> (type == 3 ? 2 : 1);
   ahead  = step <= 512 ? 2 * pixels : pixels;
   if (start >= ahead && end - start + 2 >= ahead)
      blocks += 1 + (end - start + 2 - ahead) * step / (1024 * pixels);

   /* Of 1024 lines, those between two rows: the row's fraction runs through
    * the multiples of the greatest common divisor of its step and 1024. */
   period  = y_step ? y_step & (0u - y_step) : 1024;
   between = 1024 - (y_start % period ? 0 : period);

   return (uint64_t)blocks * (1024 * rows[mode] + between * more_rows[mode]) *
      (RDP_BUS_READ + read_bytes[mode] / 8 * RDP_BUS_WORD) * (VI_BUS_ALL / 1024);
}

uint32_t vi_bus_share(const struct vi_controller* vi, mclock_t when, mclock_t* until)
{
   const unsigned int first = ((vi->regs[VI_V_START_REG] >> 16) & VI_V_MASK) >> 1;
   const unsigned int last  = (vi->regs[VI_V_START_REG] & VI_V_MASK) >> 1; /* one past it */
   struct vi_raster raster  = vi->raster;
   struct vi_geometry g;
   unsigned int in_field, to;
   uint64_t reads, line, remainder;
   int fetching;

   *until = INT64_C(1) << 62;
   if (!vi_clocking(vi) || first >= last || (reads = vi_line_reads(vi)) == 0)
      return 0;
   vi_geometry(vi, raster.leap, &g);
   line     = (uint64_t)g.line_cycles * (MCLOCK_HZ / MCLOCK_PER_RCP) * 256 / vi->clock; /* 1/256 RCP cycles */
   in_field = lines_in_field(g.v_total, raster.field);
   if (!vi->device_time)
      return (uint32_t)(reads / line * ((last < in_field ? last : in_field) - (first < in_field ? first : in_field)) / in_field);

   raster_advance(vi, &raster, when);
   vi_geometry(vi, raster.leap, &g);
   in_field  = lines_in_field(g.v_total, raster.field);
   fetching  = raster.line >= first && raster.line < last;
   to        = raster.line < first ? first : fetching ? last : in_field;
   if (to > in_field)
      to = in_field;
   if (to <= raster.line)
      to = raster.line + 1;
   remainder = raster.remainder;
   *until    = raster.line_start + mclock_from_clock(cycles_between_lines(&g, raster.line, to), vi->clock, &remainder);
   if (*until <= when)
      *until = when + 1;
   return fetching ? (uint32_t)(reads / line) : 0;
}

mclock_t vi_line_start(struct vi_controller* vi, mclock_t when)
{
   struct vi_raster raster = vi->raster;
   struct vi_geometry g;
   uint64_t remainder;

   if (when >= vi->line_from && when < vi->line_until)
      return vi->line_from;
   if (!vi->device_time || !vi_clocking(vi))
      return -1;
   raster_advance(vi, &raster, when);
   vi_geometry(vi, raster.leap, &g);
   remainder      = raster.remainder;
   vi->line_from  = raster.line_start;
   vi->line_until = raster.line_start + mclock_from_clock(raster.line < lines_in_field(g.v_total, raster.field) ?
         cycles_between_lines(&g, raster.line, raster.line + 1) : g.line_cycles, vi->clock, &remainder);
   return raster.line_start;
}

/* Only opted-in ROMs derive timing from the video clock (upstream 7750219a).
 * Positive user overrides win; unconfigured VI registers keep the boot fallback. */
static unsigned int vi_count_per_scanline(const struct vi_controller* vi)
{
   uint32_t lines = vi->regs[VI_V_SYNC_REG] + 1;
   unsigned int cps;

   if (!g_vi_clock_timing || g_vi_refresh_rate > 0)
      return (unsigned int)g_vi_refresh_rate;
   if (vi->regs[VI_V_SYNC_REG] == 0 || lines == 0 || vi->expected_refresh_rate == 0)
      return DEFAULT_CPU_COUNT_PER_SCANLINE;
   cps = (vi->clock / vi->expected_refresh_rate) / lines;
   return cps != 0 ? cps : DEFAULT_CPU_COUNT_PER_SCANLINE;
}

unsigned int vi_field_count(const struct vi_controller* vi)
{
   /* The register has ten bits. Counting more would put the frame's end, and
    * with it the frontend's turn, up to 23 s away. */
   const uint32_t v_total = vi->regs[VI_V_SYNC_REG] & VI_V_MASK;

   return v_total == 0 ? 500000 : (v_total + 1) * vi_count_per_scanline(vi);
}

/* Reads a word from the VI MMIO register space. */
int read_vi_regs(void* opaque, uint32_t address, uint32_t *word)
{
    struct vi_controller* vi = (struct vi_controller*)opaque;
    uint32_t             reg = VI_REG(address);
    const uint32_t* cp0_regs = r4300_cp0_regs();

    if (reg == VI_CURRENT_REG && vi->device_time)
    {
        struct vi_raster raster = vi->raster;

        cp0_update_count();
        raster_advance(vi, &raster, master_clock_now());
        /* The renderer takes the field from this register at each frame, so
         * it changes only here, as it always has. */
        vi->regs[VI_CURRENT_REG] = (vi_clocking(vi) ? (raster.line << 1) & VI_V_MASK : 0) | raster.field;
    }
    else if (reg == VI_CURRENT_REG)
    {
        cp0_update_count();
        if (alternate_vi_timing)
           vi->regs[VI_CURRENT_REG] = (vi->delay - (vi->next_vi - cp0_regs[CP0_COUNT_REG])) % (NTSC_VERTICAL_RESOLUTION + 1);
        else
           vi->regs[VI_CURRENT_REG] = (vi->delay - (vi->next_vi - cp0_regs[CP0_COUNT_REG])) / vi_count_per_scanline(vi);
        vi->regs[VI_CURRENT_REG] = (vi->regs[VI_CURRENT_REG] & (~1)) | vi->raster.field;
    }

    *word = (reg < VI_REGS_COUNT) ? vi->regs[reg] : 0u;

    return 0;
}

/* Hands the picture the registers describe to the frontend. */
static void present_frame(struct vi_controller* vi)
{
   vi->frame_due = 0;
   vi->poll_due  = 1;
   gfx.updateScreen();
}

/* When a frame is presented.
 *
 * A game changes the picture in its retrace handler: libultra's VI manager
 * writes all the VI registers there, VI_ORIGIN first and VI_CTRL last, and only
 * then wakes the game, which reads the controller and draws. The registers as
 * they stand at the retrace itself are the last field's. Presenting them would
 * show every new picture a whole field after its content was settled.
 *
 * So a field's end only makes a frame due, and the VI_CTRL write that follows
 * a VI_ORIGIN write presents it: a few hundred instructions later in the
 * machine, a field earlier for the player. The frame ends there too, before the
 * game can read the controller, so the input it reads is as fresh as before.
 *
 * A game that programs the VI in another way, or not at all, has its frame
 * presented at the next field's end, with what the registers then say. Either
 * way there is one frame a field. */
static void vi_frame_configured(struct vi_controller* vi)
{
   if (!vi->frame_due || !vi->origin_written || !frame_can_end_after_store())
      return;
   present_frame(vi);
   end_frame_after_store();
}

/* A field has ended. Returns whether a frame was presented. */
static int vi_field_end(struct vi_controller* vi)
{
   int presented = vi->frame_due || vi->present_at_field_end;

   count_picture(vi);
   if (presented)
      present_frame(vi);
   vi->frame_due      = !vi->present_at_field_end;
   vi->origin_written = 0;
   return presented;
}

/* Writes a word to the VI MMIO register space. */
int write_vi_regs(void* opaque, uint32_t address,
      uint32_t word, uint32_t mask)
{
    struct vi_controller* vi = (struct vi_controller*)opaque;
    uint32_t reg             = VI_REG(address);

    switch (reg)
    {
       case VI_STATUS_REG:
          if ((vi->regs[VI_STATUS_REG] & mask) != (word & mask))
          {
             vi_set_raster_reg(vi, reg, MASKED_WRITE(&vi->regs[VI_STATUS_REG], word, mask));
             gfx.viStatusChanged();
          }
          vi_frame_configured(vi);
          return 0;

       /* libultra rewrites these every retrace; only a new value moves the
        * raster's schedule. */
       case VI_V_INTR_REG:
       case VI_V_SYNC_REG:
       case VI_H_SYNC_REG:
       case VI_LEAP_REG:
          if ((vi->regs[reg] & mask) != (word & mask))
             vi_set_raster_reg(vi, reg, MASKED_WRITE(&vi->regs[reg], word, mask));
          return 0;

       case VI_WIDTH_REG:
          if ((vi->regs[VI_WIDTH_REG] & mask) != (word & mask))
          {
             vi->regs[VI_WIDTH_REG] = MASKED_WRITE(&vi->regs[VI_WIDTH_REG], word, mask);
             gfx.viWidthChanged();
          }
          return 0;

       case VI_CURRENT_REG:
          clear_rcp_interrupt(vi->r4300, MI_INTR_VI);
          return 0;
    }

    if (reg == VI_ORIGIN_REG)
        vi->origin_written = 1;
    if (reg < VI_REGS_COUNT)
        vi->regs[reg] = MASKED_WRITE(&vi->regs[reg], word, mask);

    return 0;
}

int vi_vertical_interrupt_event(struct vi_controller* vi)
{
   int presented = 0;

   if (vi->device_time)
   {
      int field_ended;

      vi_catch_up(vi, master_clock_now());
      field_ended     = vi->field_ended;
      vi->field_ended = 0;

      if (field_ended)
      {
         presented = vi_field_end(vi);

         /* allow main module to do things on VI event */
         new_vi();
      }

      vi_queue_event(vi);
      return presented;
   }

   presented = vi_field_end(vi);

   CPU_TIMING_VI();

   /* allow main module to do things on VI event */
   new_vi();

   /* toggle vi field if in interlaced mode */
   vi->raster.field ^= (vi->regs[VI_STATUS_REG] >> 6) & 0x1;

   /* schedule next vertical interrupt */
   vi->delay = vi_field_count(vi);

   vi->next_vi += vi->delay;

   add_interrupt_event_count(VI_INT, vi->next_vi);

   /* trigger interrupt */
   raise_rcp_interrupt(vi->r4300, MI_INTR_VI);
   return presented;
}

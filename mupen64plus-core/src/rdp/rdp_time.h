/* * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * *
 *   Mupen64plus - rdp_time.h                                              *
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


#ifndef M64P_RDP_RDP_TIME_H
#define M64P_RDP_RDP_TIME_H

#include <stdint.h>
#include <string.h>

#include "main/master_clock.h"
#include "rdp_depth.h"

#ifdef __cplusplus
extern "C" {
#endif

struct rdp_core;

/* How long the RDP takes (ADR-0028 decision 5).
 *
 * Commands still take effect when DPC_END is written (ADR-0027). This model
 * only decides when the machine sees them finished: every command accepted
 * adds its cost to the time the RDP is busy until, and a Sync Full raises the
 * DP interrupt and drops the busy bits at that time instead of at once, and
 * the busy counters of the DPC count the same time. The
 * cost is integer arithmetic over the command words, never host or GPU time,
 * so it is the same on every host.
 *
 * It is a coarse model. It knows the geometry, the cycle type, what the
 * modes read and write, which images share an RDRAM bank, and the size of a
 * load. Which pixels fail the depth test it knows roughly at N64 speed
 * (rdp_depth.h), and takes them all to pass elsewhere. It does not know what
 * the PI takes from the bus; the RSP's DMA it knows with the RSP time slice,
 * the CPU's accesses with the CPU cost model, and what the VI fetches from its
 * registers. Each price below says whether it is measured
 * on a console, inferred from such a figure, or a guess; docs/RDP_TIME.md has
 * the sources and, for lines and triangles, every console figure by mode. */

/* Costs are in 1/256 RCP cycle. */
#define RDP_COST_CYCLE 256u

/* RDRAM keeps one row open in each bank of a megabyte. Two buffers in one
 * bank close each other's rows, so where the images lie changes the cost. */
#define RDP_BANK(address) (((address) >> 20) & 15u)
#define RDP_BANKS_VI    1u /* the VI scans out of the colour image's bank */
#define RDP_BANKS_DEPTH 2u /* the depth image is in the colour image's bank */

/* One 16-bit pixel by [depth in the colour bank][cycle type 2][Z update]
 * [Z compare][colour read]. Measured: console timings of a full 320x240 rectangle
 * with the VI off, less a cycle per line. It holds each line's fixed cost
 * below too, spread over the 320 pixels. What the VI takes comes on top. */
static const uint16_t rdp_pixel_cost[2][2][2][2][2] = {
   { /* each in its own bank */
     { { {  268,  544 }, {  583,  775 } }, { {  463,  739 }, {  751,  935 } } },    /* 1-cycle */
     { { {  524,  539 }, {  609,  718 } }, { {  539,  715 }, {  715,  925 } } } },  /* 2-cycle */
   { /* depth in the colour bank */
     { { {  268,  544 }, {  664,  878 } }, { {  624,  906 }, {  915, 1199 } } },    /* 1-cycle */
     { { {  524,  539 }, {  628,  817 } }, { {  639,  923 }, {  929, 1218 } } } }   /* 2-cycle */
};
/* What a 32-bit colour image adds to each colour access of a pixel: another
 * two bytes, at what the colour read costs above. Inferred. */
#define RDP_COST_WIDE_ACCESS 214u

/* What a line costs however few pixels it has: this, and more for each access
 * the modes add. Measured in 1-cycle mode: fitted to 22 console timings of
 * narrow lines (Accu64), most of them met within 10%. With depth compared and
 * updated and no colour read the parts add up to too much: a console takes 52
 * cycles (sm64-lightning's rectangles). The same in 2-cycle mode is a guess,
 * and most lines of the games are in it. */
#define RDP_COST_LINE         (14u * RDP_COST_CYCLE)
#define RDP_COST_LINE_READ    ( 8u * RDP_COST_CYCLE)
#define RDP_COST_LINE_COMPARE (25u * RDP_COST_CYCLE)
#define RDP_COST_LINE_UPDATE  (27u * RDP_COST_CYCLE)
#define RDP_COST_LINE_DEPTH_ONLY (52u * RDP_COST_CYCLE)
#define RDP_TIMED_WIDTH 320u

/* What a pixel that fails the depth test costs, by [depth in the colour bank]
 * [cycle type 2][colour read]; it is only read, whether or not the mode would
 * update the depth. Measured as a share of a passing one, compared and updated,
 * the images in banks of their own (sm64-lightning's lab ROM): 48% and 59% in
 * 1-cycle mode, 71% in 2-cycle mode with colour read. Guesses: 2-cycle mode
 * without colour read, as a pixel without depth, which is as fast as the pipe
 * goes; and in one bank the same share, or without colour read the same time,
 * since only the depth is read there. */
static const uint16_t rdp_failing_pixel_cost[2][2][2] = {
   { { 360, 552 }, { 524, 657 } },
   { { 360, 707 }, { 524, 865 } }
};
/* A line with depth and colour read of which every pixel fails: 44 cycles in
 * place of 72 (the same, 1-cycle mode). In 2-cycle mode a guess. */
#define RDP_COST_LINE_FAILING (44u * RDP_COST_CYCLE)

/* What a line of a triangle above the scissor costs: the RDP steps down the
 * edges from the triangle's top, wherever that is. Inferred: 8.6 cycles fit the
 * times of real frames on a console (sm64-lightning). */
#define RDP_COST_WALKED_LINE 2202u

/* What the pipe idles after the last span of a primitive in atomic mode. The
 * programming manual gives 30 to 40 cycles; the middle is a guess. */
#define RDP_COST_ATOMIC (35u * RDP_COST_CYCLE)

/* Fill, Copy and loads cost by the doubleword. Both rates are what consoles
 * take (Accu64 tests 386, 1100 and 1128), about two and three times what the
 * RDRAM itself needs; docs/RDP_TIME.md.
 *
 * Fill was timed at one width, 320 16-bit pixels: 184.9 cycles a line. How
 * that splits between the doublewords and the transactions of up to 128 bytes
 * is not known, so a transaction has the least the RDRAM allows it. */
#define RDP_BUS_WORDS 16u          /* doublewords in the largest transaction */
#define RDP_COST_WRITE_WORD  567u  /* (184.9 - 5 * 1.52) / 80 cycles */
#define RDP_COST_WRITE       389u  /* 1.5 cycles, with refresh */
/* A load of 16, 64 or 256 doublewords: 40.4 cycles, one of them the command,
 * and 3.354 for each doubleword. */
#define RDP_COST_LOAD      10086u
#define RDP_COST_LOAD_WORD   859u
#define RDP_COST_LOAD_LINE   778u  /* the least another line of a tile adds: a transaction */

/* What a transfer over the RDRAM bus takes at least, with refresh. */
#define RDP_BUS_WORD   265u  /* (256 + 256 * 5.5 / 256) * 3972 / 3920 */
#define RDP_BUS_READ   778u  /* 3 cycles */
#define RDP_BUS_WRITE  389u  /* 1.5 cycles */

/* How much longer drawing takes for a cycle that someone else holds the bus,
 * in 1/256, by [banks][cycle type 2][depth: none, compared or updated, both]
 * [colour read]. Measured for the two 1-cycle modes with depth and colour read
 * (Accu64 test 1162); the others are inferred from the console's slowdown with
 * the VI on.
 * Only the VI is known to read the colour bank, so the RSP has the first
 * four. docs/RDP_TIME.md. */
static const uint16_t rdp_bus_exposure[4][2][3][2] = {
   { { {  15, 161 }, { 149, 170 }, { 216, 247 } },     /* 1-cycle, each in its own bank */
     { {  14,  88 }, { 192, 155 }, { 279, 225 } } },   /* 2-cycle */
   { { {  42, 243 }, { 235, 317 }, { 341, 460 } },     /* the VI reads the colour bank */
     { {  26, 215 }, { 282, 304 }, { 408, 440 } } },
   { { {  15, 161 }, { 150, 155 }, { 218, 224 } },     /* depth in the colour bank */
     { {  14,  88 }, { 151, 144 }, { 219, 209 } } },
   { { {  42, 243 }, { 201, 189 }, { 291, 274 } },     /* all in one bank */
     { {  26, 215 }, { 199, 184 }, { 289, 267 } } }
};

/* The most that short accesses of the CPU cost, in the same terms and for the
 * prices in ri/rdram_bus.h: a drawing with depth loses no more to one than a
 * drawing without. Measured in 1-cycle mode: no depth (Accu64 CRP1, NZC1), depth
 * compared and updated with colour read (#1510) and without (sm64-lightning's
 * lab ROM). Guesses, no console figure is known: 2-cycle mode, depth only
 * compared or only updated, Fill, Copy and loads. */
#define RDP_CPU_EXPOSURE            161u
#define RDP_CPU_EXPOSURE_DEPTH_ONLY 137u

#define RDP_COST_SYNC_PIPE (50u * RDP_COST_CYCLE)
#define RDP_COST_SYNC_TILE (33u * RDP_COST_CYCLE)
#define RDP_COST_SYNC_LOAD (25u * RDP_COST_CYCLE)

/* The commands whose state later costs depend on, as last received. */
struct rdp_time_registers
{
   uint32_t other_modes[2];
   uint32_t scissor[2];
   uint32_t color_image;
   uint32_t texture_image;
   uint32_t color_address;
   uint32_t depth_address;
   /* What the depth image holds; NULL where that is not followed, and every
    * pixel passes. Not the registers' own: whoever charges a command sets it. */
   struct rdp_depth *depth;
};

struct rdp_time
{
   struct rdp_time_registers registers;
   uint32_t cost;       /* accepted, not yet part of busy_until */
   uint32_t load_cycles; /* TMEM busy time of the loads accepted, not yet in DPC_TMEM_BUSY */
   uint32_t open;       /* commands were accepted after the last Sync Full */
   mclock_t busy_until; /* when everything accepted is finished */
   mclock_t counted;    /* the busy counters hold the work up to here */
   mclock_t next_sync;  /* a Sync Full behind the one DP_INT is queued for; 0: none */
   mclock_t sync_until; /* when the work before the queued one is finished */
   /* The work since the RDP last idled, in the units of cost, and how much
    * longer it would take if someone else held the bus all that time. */
   uint64_t work, exposed;
   uint32_t cost_exposed; /* the same for `cost` */
   uint64_t exposed_cpu;  /* the same if it is the CPU, a short access at a time */
   uint32_t cost_exposed_cpu;
   uint32_t cost_exposed_vi; /* the same if it is the VI; 0 between lists, so not saved */
   uint32_t late;       /* delay not yet part of busy_until, below one cycle */
};

static inline int32_t rdp_time_signed(uint32_t value, unsigned int bits)
{
   const uint32_t sign = UINT32_C(1) << (bits - 1);
   value &= (sign << 1) - 1;
   return (int32_t)(value ^ sign) - (int32_t)sign;
}

/* What a line and each of its pixels cost in 1-cycle or 2-cycle mode; 0 and 0
 * in Fill and Copy, which cost by the doubleword. */
struct rdp_time_rate { uint32_t line, pixel; };

/* What the pixels [left, right) of one line cost. */
static inline uint32_t rdp_time_line(const struct rdp_time_registers *r, struct rdp_time_rate rate, int left, int right)
{
   uint32_t words;

   if (left >= right)
      return 0;
   if (rate.line)
      return rate.line + rate.pixel * (uint32_t)(right - left);
   /* Fill and Copy: the doublewords the line touches. */
   {
      const unsigned int size = (r->color_image >> 19) & 3;
      words = ((((uint32_t)right << size) + 15) >> 4) - (((uint32_t)left << size) >> 4);
   }
   return words * RDP_COST_WRITE_WORD + (words + RDP_BUS_WORDS - 1) / RDP_BUS_WORDS * RDP_COST_WRITE;
}

static inline unsigned int rdp_time_banks(const struct rdp_time_registers *r, uint32_t scan_address)
{
   const unsigned int bank = RDP_BANK(r->color_address);
   return (bank == RDP_BANK(scan_address) ? RDP_BANKS_VI : 0) | (bank == RDP_BANK(r->depth_address) ? RDP_BANKS_DEPTH : 0);
}

/* Of a pixel's price at full width, the part that the fixed part of a line holds. */
static inline uint32_t rdp_time_line_share(uint32_t line)
{
   return (line - RDP_COST_CYCLE + RDP_TIMED_WIDTH / 2) / RDP_TIMED_WIDTH;
}

static inline struct rdp_time_rate rdp_time_rate(const struct rdp_time_registers *r)
{
   const unsigned int cycle_type = (r->other_modes[0] >> 20) & 3;
   const unsigned int size = (r->color_image >> 19) & 3;
   const unsigned int read = (r->other_modes[1] >> 6) & 1;
   const unsigned int compare = (r->other_modes[1] >> 4) & 1;
   const unsigned int update = (r->other_modes[1] >> 5) & 1;
   const unsigned int shared = RDP_BANK(r->color_address) == RDP_BANK(r->depth_address);
   struct rdp_time_rate rate = { 0, 0 };

   if (cycle_type >= 2)
      return rate;

   rate.pixel = rdp_pixel_cost[shared][cycle_type][update][compare][read];
   if (size == 3)
   {
      const uint32_t wide = rdp_pixel_cost[shared][0][update][compare][read] + RDP_COST_WIDE_ACCESS * (1 + read);
      if (wide > rate.pixel)
         rate.pixel = wide;
   }
   rate.line = RDP_COST_LINE + read * RDP_COST_LINE_READ + compare * RDP_COST_LINE_COMPARE + update * RDP_COST_LINE_UPDATE;
   if (compare && update && !read)
      rate.line = RDP_COST_LINE_DEPTH_ONLY;
   rate.pixel -= rdp_time_line_share(rate.line);
   return rate;
}

/* What `pixels` of a line cost less than `rate` has them, if `failing` of
 * every `tested` of them fail the depth test. */
static inline uint32_t rdp_time_failing(const struct rdp_time_registers *r, struct rdp_time_rate rate, uint32_t pixels, uint32_t failing, uint32_t tested)
{
   const unsigned int cycle_type = (r->other_modes[0] >> 20) & 3;
   const unsigned int read = (r->other_modes[1] >> 6) & 1;
   const unsigned int shared = RDP_BANK(r->color_address) == RDP_BANK(r->depth_address);
   const uint32_t all = failing == tested && read ? RDP_COST_LINE_FAILING : rate.line;
   uint32_t pixel;

   if (!failing)
      return 0;
   pixel = rdp_failing_pixel_cost[shared][cycle_type][read] - rdp_time_line_share(all);
   if (((r->color_image >> 19) & 3) == 3)
      pixel += RDP_COST_WIDE_ACCESS * read;
   if (pixel > rate.pixel)
      pixel = rate.pixel;
   return rate.line - all + (uint32_t)((uint64_t)(rate.pixel - pixel) * pixels * failing / tested);
}

struct rdp_time_clip { int left, right, top, bottom, field, odd; };

static inline struct rdp_time_clip rdp_time_scissor(const struct rdp_time_registers *r)
{
   struct rdp_time_clip clip;
   clip.left   = (r->scissor[0] >> 14) & 0x3ff;
   clip.top    = (r->scissor[0] >> 2) & 0x3ff;
   clip.right  = (((r->scissor[1] >> 12) & 0xfff) + 3) >> 2;
   clip.bottom = ((r->scissor[1] & 0xfff) + 3) >> 2;
   clip.field  = (r->scissor[1] >> 25) & 1;
   clip.odd    = (r->scissor[1] >> 24) & 1;
   return clip;
}

/* What the primitive does with depth, if the depth image is followed and it
 * tests or updates it. */
static inline int rdp_time_depth_test(const struct rdp_time_registers *r, struct rdp_depth_test *test)
{
   const uint32_t modes = r->other_modes[1];

   if (!r->depth || ((r->other_modes[0] >> 20) & 3) >= 2 || !(modes & 0x30))
      return 0;
   rdp_depth_use(r->depth, r->depth_address);
   test->compare = (modes >> 4) & 1;
   test->update  = (modes >> 5) & 1;
   test->decal   = ((modes >> 10) & 3) == 3;
   test->across  = 0;
   test->tolerance = 0;
   return 1;
}

/* A rectangle drawn into the depth image: Fill clears it. What another mode
 * writes there is not known. */
static inline void rdp_time_depth_written(const struct rdp_time_registers *r, int left, int right, int top, int bottom)
{
   const unsigned int size = (r->color_image >> 19) & 3;

   if (!r->depth || r->color_address != r->depth_address)
      return;
   rdp_depth_use(r->depth, r->depth_address);
   /* In depths of 16 bits, whatever the size of the pixels. */
   rdp_depth_fill(r->depth, (left << size) >> 2, (right << size) >> 2, top, bottom,
         ((r->other_modes[0] >> 20) & 3) == 3 ? (r->depth->fill & 0xffff) >> 2 : RDP_DEPTH_FAR);
}

static inline uint32_t rdp_time_rectangle(const struct rdp_time_registers *r, const uint32_t *w)
{
   struct rdp_time_clip clip = rdp_time_scissor(r);
   int left, right, top, bottom, lines;
   const struct rdp_time_rate rate = rdp_time_rate(r);
   struct rdp_depth_test test;
   uint32_t cost;

   left = (w[1] >> 14) & 0x3ff;
   top  = (w[1] >> 2) & 0x3ff;
   if (rate.line)
   {
      right  = (((w[0] >> 12) & 0xfff) + 3) >> 2;
      bottom = ((w[0] & 0xfff) + 3) >> 2;
   }
   else /* Copy and Fill include the lower right edge. */
   {
      right  = ((w[0] >> 14) & 0x3ff) + 1;
      bottom = ((w[0] >> 2) & 0x3ff) + 1;
   }
   if (left < clip.left)     left = clip.left;
   if (right > clip.right)   right = clip.right;
   if (top < clip.top)       top = clip.top;
   if (bottom > clip.bottom) bottom = clip.bottom;
   if (top >= bottom)
      return 0;
   lines = bottom - top;
   if (clip.field)
      lines = (lines + ((top & 1) == clip.odd)) >> 1;
   cost = (uint32_t)lines * rdp_time_line(r, rate, left, right);
   if (left >= right)
      return cost;
   rdp_time_depth_written(r, left, right, top, bottom);
   if (rdp_time_depth_test(r, &test))
   {
      /* A rectangle has no depth but the primitive one. */
      const int64_t z = r->other_modes[1] & 4 ? (int64_t)r->depth->primitive[0] << 16 : 0;
      const uint32_t pixels = (uint32_t)(right - left);
      uint32_t saved = 0;
      int y, next;

      test.tolerance = r->other_modes[1] & 4 ? r->depth->primitive[1] << 3 : 0;
      for (y = top; y < bottom; y = next)
      {
         struct rdp_depth_test row = test;
         uint32_t failing;

         next = (y / RDP_DEPTH_CELL_LINES + 1) * RDP_DEPTH_CELL_LINES;
         if (next > bottom)
            next = bottom;
         row.update &= 2 * (next - y) >= RDP_DEPTH_CELL_LINES;
         failing = (uint32_t)rdp_depth_failing(r->depth, &row, y / RDP_DEPTH_CELL_LINES, left, right, z);
         saved += (uint32_t)(next - y) * rdp_time_failing(r, rate, pixels, failing, pixels);
      }
      cost -= clip.field ? saved / 2 : saved;
   }
   return cost;
}

/* A triangle's edges, and the pixels of a line between them: taken at the
 * line's centre. */
struct rdp_time_edges
{
   int first, middle, end; /* the first line, ym in quarter lines, the line behind the last */
   int64_t xl, dxl, xh, dxh, xm, dxm;
};

static inline struct rdp_time_edges rdp_time_edges(const uint32_t *w)
{
   struct rdp_time_edges e;
   e.first  = rdp_time_signed(w[1], 14) >> 2;
   e.middle = rdp_time_signed(w[1] >> 16, 14);
   e.end    = (rdp_time_signed(w[0], 14) + 3) >> 2;
   e.xl = rdp_time_signed(w[2], 28); e.dxl = rdp_time_signed(w[3], 30);
   e.xh = rdp_time_signed(w[4], 28); e.dxh = rdp_time_signed(w[5], 30);
   e.xm = rdp_time_signed(w[6], 28); e.dxm = rdp_time_signed(w[7], 30);
   return e;
}

/* 0 if line y has none in the scissor. */
static inline int rdp_time_span(const struct rdp_time_edges *e, const struct rdp_time_clip *clip, int y, int *left, int *right)
{
   const int centre = 4 * y + 2;  /* quarter lines, as the vertices are */
   int64_t major = e->xh + ((e->dxh * (centre - 4 * e->first)) >> 2);
   int64_t minor = centre < e->middle ? e->xm + ((e->dxm * (centre - 4 * e->first)) >> 2)
                                      : e->xl + ((e->dxl * (centre - e->middle)) >> 2);

   if (major > minor)
   {
      const int64_t swap = major;
      major = minor;
      minor = swap;
   }
   if (major >= (int64_t)clip->right << 16 || minor < (int64_t)clip->left << 16)
      return 0;
   *left  = major < (int64_t)clip->left << 16 ? clip->left : (int)(major >> 16);
   *right = minor >= (int64_t)clip->right << 16 ? clip->right : (int)(minor >> 16) + 1;
   return *left < *right;
}

/* A triangle's depth at the major edge of its first line, and what it changes
 * by for a line further down: along that edge, and straight down. In 16.16. */
struct rdp_time_depth_plane { int64_t at, along, down; };

static inline struct rdp_time_depth_plane rdp_time_depth_plane(const struct rdp_time_registers *r, const uint32_t *w, struct rdp_depth_test *test)
{
   const unsigned int op = (w[0] >> 24) & 63;
   struct rdp_time_depth_plane plane = { 0, 0, 0 };

   if (r->other_modes[1] & 4)
   {
      plane.at = (int64_t)r->depth->primitive[0] << 16;
      test->tolerance = r->depth->primitive[1] << 3;
   }
   else if (op & 1)
   {
      const uint32_t *const z = w + 8 + (op & 4 ? 16 : 0) + (op & 2 ? 16 : 0);
      const int64_t across = (int32_t)z[1], down = (int32_t)z[3];
      const uint64_t most = (uint64_t)((across < 0 ? -across : across) + (down < 0 ? -down : down)) >> 13;

      plane.at = (int32_t)z[0];
      plane.along = (int32_t)z[2];
      plane.down = down;
      test->across = across;
      test->tolerance = most > 0x3ffff ? 0x3ffff : (uint32_t)most;
   }
   return plane;
}

static inline uint32_t rdp_time_triangle(const struct rdp_time_registers *r, const uint32_t *w)
{
   const struct rdp_time_clip clip = rdp_time_scissor(r);
   const struct rdp_time_edges edges = rdp_time_edges(w);
   const struct rdp_time_rate rate = rdp_time_rate(r);
   struct rdp_time_depth_plane plane = { 0, 0, 0 };
   struct rdp_depth_test test;
   const int deep = rdp_time_depth_test(r, &test);
   uint32_t cost = 0, failing = 0, tested = 1;
   int y = edges.first, end = edges.end, row = -1;

   if (deep)
      plane = rdp_time_depth_plane(r, w, &test);
   if (y < clip.top)      y = clip.top;
   if (end > clip.bottom) end = clip.bottom;
   for (; y < end; y++)
   {
      int left, right;

      /* One line stands for all that the triangle has in a row of cells: the
       * one nearest the middle, with the depth in the middle. */
      if (deep && y / RDP_DEPTH_CELL_LINES != row)
      {
         const int middle = (y / RDP_DEPTH_CELL_LINES) * RDP_DEPTH_CELL_LINES + 2;
         const int behind = middle + 2 < end ? middle + 2 : end;
         const int line = middle < y ? y : middle < behind ? middle : behind - 1;

         row = y / RDP_DEPTH_CELL_LINES;
         failing = 0;
         tested = 1;
         if (rdp_time_span(&edges, &clip, line, &left, &right))
         {
            const int edge = (int)((edges.xh + ((edges.dxh * (4 * line + 2 - 4 * edges.first)) >> 2)) >> 16);
            struct rdp_depth_test here = test;

            here.update &= 2 * (behind - y) >= RDP_DEPTH_CELL_LINES;
            tested = (uint32_t)(right - left);
            failing = (uint32_t)rdp_depth_failing(r->depth, &here, row, left, right,
                  plane.at + plane.along * (line - edges.first) + plane.down * (middle - line) + test.across * (left - edge));
         }
      }
      if (clip.field && (y & 1) != clip.odd)
         continue;
      if (!rdp_time_span(&edges, &clip, y, &left, &right))
         continue;
      cost += rdp_time_line(r, rate, left, right) -
            rdp_time_failing(r, rate, (uint32_t)(right - left), failing, tested);
   }
   return cost;
}

/* What stepping over a triangle's lines above the scissor costs. Lines beside
 * it are stepped over too, but no console timing of those is known. */
static inline uint32_t rdp_time_walk(const struct rdp_time_registers *r, const uint32_t *w)
{
   const int top = rdp_time_signed(w[1], 14) >> 2, scissor = rdp_time_scissor(r).top;
   int end = (rdp_time_signed(w[0], 14) + 3) >> 2;

   if (end > scissor)
      end = scissor;
   return end > top ? (uint32_t)(end - top) * RDP_COST_WALKED_LINE : 0;
}

/* What a load costs beside its command. A palette load writes one entry, four
 * times over, a cycle. `busy` gets the cycles DPC_TMEM_BUSY counts: all but
 * the fixed part, as on a console. */
static inline uint32_t rdp_time_load(const struct rdp_time_registers *r, unsigned int op, const uint32_t *w, uint32_t *busy)
{
   const unsigned int size = (r->texture_image >> 19) & 3;
   const unsigned int sl = (w[0] >> 12) & 0xfff, tl = w[0] & 0xfff;
   const unsigned int sh = (w[1] >> 12) & 0xfff, th = w[1] & 0xfff;
   uint32_t texels, line, lines = 1;

   *busy = 0;

   if (op == 0x33) /* Load Block: whole texels, th is dxt */
   {
      texels = (sh - sl + 1) & 0xfff;
      if (texels > 2048)
         return 0;
   }
   else
   {
      if (sh < sl || (th >> 2) < (tl >> 2))
         return 0;
      texels = (sh >> 2) - (sl >> 2) + 1;
      if (op == 0x30)
      {
         *busy = texels;
         return (1 + texels) * RDP_COST_CYCLE;
      }
      lines = (th >> 2) - (tl >> 2) + 1;
   }
   line = ((texels << size) + 15) >> 4;
   line = lines * line * RDP_COST_LOAD_WORD + (lines - 1) * RDP_COST_LOAD_LINE;
   *busy = line / RDP_COST_CYCLE;
   return RDP_COST_LOAD + line;
}

/* What a primitive whose spans cost `spans` adds in atomic mode: nothing if
 * it drew none. Fill and Copy do not use the span buffers it protects. */
static inline uint32_t rdp_time_atomic(const struct rdp_time_registers *r, uint32_t spans)
{
   const int atomic = (r->other_modes[0] >> 23) & 1, buffered = !((r->other_modes[0] >> 21) & 1);
   return spans + (spans && atomic && buffered ? RDP_COST_ATOMIC : 0);
}

/* The doublewords of each triangle command, which the RDP reads one a cycle. */
static const uint8_t rdp_triangle_words[8] = { 4, 6, 12, 14, 12, 14, 20, 22 };

/* The part of `cost` in which the command waits for the bus. Its own words,
 * lines above the scissor, atomic mode's idle cycles and the syncs do not. */
static inline uint32_t rdp_time_on_bus(const struct rdp_time_registers *r, const uint32_t *w, uint32_t cost)
{
   const unsigned int op = (w[0] >> 24) & 63;
   const unsigned int cycle_type = (r->other_modes[0] >> 20) & 3;
   uint32_t idle;

   if (op >= 0x08 && op <= 0x0f)
      idle = rdp_triangle_words[op - 8] * RDP_COST_CYCLE + rdp_time_walk(r, w);
   else if (op == 0x24 || op == 0x25)
      idle = 2 * RDP_COST_CYCLE;
   else if (op == 0x36)
      idle = RDP_COST_CYCLE;
   else if (op == 0x33 || op == 0x34)
      return cost - RDP_COST_CYCLE;
   else
      return 0;
   if (cost <= idle)
      return 0;
   if (cycle_type < 2 && ((r->other_modes[0] >> 23) & 1))
      idle += RDP_COST_ATOMIC;
   return cost - idle;
}

/* How much longer that part would take if someone else held the bus all that
 * time, in 1/256; `banks` is 0 unless it is the VI. */
static inline uint32_t rdp_time_exposure(const struct rdp_time_registers *r, unsigned int banks, const uint32_t *w)
{
   const unsigned int op = (w[0] >> 24) & 63;
   const unsigned int cycle_type = (r->other_modes[0] >> 20) & 3;
   const unsigned int depth = ((r->other_modes[1] >> 4) & 1) + ((r->other_modes[1] >> 5) & 1);

   /* Loads do nothing but read, and Fill and Copy nothing but write. */
   if (op == 0x33 || op == 0x34 || cycle_type >= 2)
      return 256;
   return rdp_bus_exposure[banks][cycle_type][depth][(r->other_modes[1] >> 6) & 1];
}

static inline uint32_t rdp_time_exposed(const struct rdp_time_registers *r, unsigned int banks, const uint32_t *w, uint32_t cost)
{
   return (uint32_t)((uint64_t)rdp_time_on_bus(r, w, cost) * rdp_time_exposure(r, banks, w) / 256);
}

/* How much longer the drawing takes because the RDP reads the words of a
 * triangle from RDRAM meanwhile: the bus time of that read, at the price that
 * a second user of the bus has for the drawing. That the RDP's own read costs
 * what the RSP's does is inferred. The other commands have no such part here:
 * they are a word or two, and the console times behind the prices of loads,
 * rectangles and syncs hold it already. */
static inline uint32_t rdp_time_triangle_read(const struct rdp_time_registers *r, const uint32_t *w)
{
   const unsigned int op = (w[0] >> 24) & 63;
   uint32_t words;

   if (op < 0x08 || op > 0x0f)
      return 0;
   words = rdp_triangle_words[op - 8];
   return (words * RDP_BUS_WORD + words * RDP_BUS_READ / RDP_BUS_WORDS) * rdp_time_exposure(r, 0, w) / 256;
}

/* The same if it is the CPU. */
static inline uint32_t rdp_time_exposed_cpu(const struct rdp_time_registers *r, const uint32_t *w, uint32_t cost)
{
   const unsigned int op = (w[0] >> 24) & 63;
   const int depth_only = op != 0x33 && op != 0x34 && !((r->other_modes[0] >> 21) & 1) &&
      (r->other_modes[1] & 0x30) && !(r->other_modes[1] & 0x40);
   const uint32_t most = depth_only ? RDP_CPU_EXPOSURE_DEPTH_ONLY : RDP_CPU_EXPOSURE;
   const uint32_t exposure = rdp_time_exposure(r, 0, w);

   return (uint32_t)((uint64_t)rdp_time_on_bus(r, w, cost) * (exposure < most ? exposure : most) / 256);
}

/* The cost of one command, given whole, while nobody else uses the bus; keeps
 * the registers up to date. `loaded` gets the
 * cycles a load keeps TMEM busy, 0 for any other command. */
static inline uint32_t rdp_time_command_cost(struct rdp_time_registers *r, const uint32_t *w, uint32_t *loaded)
{
   const unsigned int op = (w[0] >> 24) & 63;

   *loaded = 0;
   switch (op)
   {
      case 0x08: case 0x09: case 0x0a: case 0x0b:
      case 0x0c: case 0x0d: case 0x0e: case 0x0f:
         return rdp_triangle_words[op - 8] * RDP_COST_CYCLE + rdp_time_walk(r, w) +
               rdp_time_atomic(r, rdp_time_triangle(r, w));
      case 0x24: case 0x25: /* Texture Rectangle, and flipped */
         return 2 * RDP_COST_CYCLE + rdp_time_atomic(r, rdp_time_rectangle(r, w));
      case 0x36: /* Fill Rectangle */
         return RDP_COST_CYCLE + rdp_time_atomic(r, rdp_time_rectangle(r, w));
      case 0x26: return RDP_COST_SYNC_LOAD;
      case 0x27: return RDP_COST_SYNC_PIPE;
      case 0x28: return RDP_COST_SYNC_TILE;
      case 0x30: case 0x33: case 0x34:
         return RDP_COST_CYCLE + rdp_time_load(r, op, w, loaded);
      case 0x2e:
         if (r->depth)
         {
            r->depth->primitive[0] = (w[1] >> 16) & 0x7fff;
            r->depth->primitive[1] = w[1] & 0xffff;
         }
         break;
      case 0x37:
         if (r->depth)
            r->depth->fill = w[1];
         break;
      case 0x2d: r->scissor[0] = w[0]; r->scissor[1] = w[1]; break;
      case 0x2f: r->other_modes[0] = w[0]; r->other_modes[1] = w[1]; break;
      case 0x3d: r->texture_image = w[0]; break;
      case 0x3e: r->depth_address = w[1] & 0xffffff; break;
      case 0x3f: r->color_image = w[0]; r->color_address = w[1] & 0xffffff; break;
      default: break;
   }
   return RDP_COST_CYCLE;
}

/* For the renderer, on the emulation thread while it takes a list. With the
 * model off the renderer raises the DP interrupt itself. */
int rdp_time_enabled(void);
/* Each whole command, before the renderer has it; Sync Full included. */
void rdp_time_command(const uint32_t *words);
/* After rdp_time_command for a Sync Full, in place of raising the interrupt. */
void rdp_time_sync_full(void);
/* The list has been taken. */
void rdp_time_list_end(void);

/* Brings DPC_BUFBUSY, DPC_PIPEBUSY and DPC_TMEM_BUSY up to now. They count
 * RCP cycles of work; a load's count from the start of the work in progress. */
void rdp_time_count(struct rdp_core *dp);

/* The DP_INT event. Returns 1 if the work up to the Sync Full is finished, or
 * queues the event again for when it will be. */
int rdp_time_finished(struct rdp_core *dp);

/* An RSP DMA is about to move `length` bytes of one row, to RDRAM if `write`:
 * what the RDP is drawing takes longer. */
void rdp_time_bus(struct rdp_core *dp, uint32_t length, int write);
/* An access of the CPU keeps the bus from the RDP for `held` 1/256 RCP cycles
 * from machine time `at` on. */
void rdp_time_held(struct rdp_core *dp, mclock_t at, uint32_t held);

/* Savestate payload ("PRDT", docs/SAVESTATE_FORMAT.md). */
#define RDP_TIME_SAVE_SIZE 112u
#define RDP_TIME_SAVE_SIZE_2 100u /* version 2 */
#define RDP_TIME_SAVE_SIZE_1 68u /* version 1 */

static inline void rdp_time_put(unsigned char *p, uint32_t v)
{
   p[0] = v & 0xff; p[1] = (v >> 8) & 0xff; p[2] = (v >> 16) & 0xff; p[3] = (v >> 24) & 0xff;
}

static inline uint32_t rdp_time_get(const unsigned char *p)
{
   return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static inline void rdp_time_put64(unsigned char *p, uint64_t v)
{
   rdp_time_put(p, (uint32_t)v);
   rdp_time_put(p + 4, (uint32_t)(v >> 32));
}

static inline uint64_t rdp_time_get64(const unsigned char *p)
{
   return rdp_time_get(p) | (uint64_t)rdp_time_get(p + 4) << 32;
}

static inline void rdp_time_save(const struct rdp_time *time, unsigned char *payload)
{
   rdp_time_put(payload +  0, time->registers.other_modes[0]);
   rdp_time_put(payload +  4, time->registers.other_modes[1]);
   rdp_time_put(payload +  8, time->registers.scissor[0]);
   rdp_time_put(payload + 12, time->registers.scissor[1]);
   rdp_time_put(payload + 16, time->registers.color_image);
   rdp_time_put(payload + 20, time->registers.texture_image);
   rdp_time_put(payload + 24, time->cost);
   rdp_time_put(payload + 28, time->open);
   rdp_time_put(payload + 32, (uint32_t)(uint64_t)time->busy_until);
   rdp_time_put(payload + 36, (uint32_t)((uint64_t)time->busy_until >> 32));
   rdp_time_put(payload + 40, (uint32_t)(uint64_t)time->next_sync);
   rdp_time_put(payload + 44, (uint32_t)((uint64_t)time->next_sync >> 32));
   rdp_time_put(payload + 48, (uint32_t)(uint64_t)time->counted);
   rdp_time_put(payload + 52, (uint32_t)((uint64_t)time->counted >> 32));
   rdp_time_put(payload + 56, time->load_cycles);
   rdp_time_put(payload + 60, time->registers.color_address);
   rdp_time_put(payload + 64, time->registers.depth_address);
   rdp_time_put64(payload + 68, (uint64_t)time->sync_until);
   rdp_time_put64(payload + 76, time->work);
   rdp_time_put64(payload + 84, time->exposed);
   rdp_time_put(payload + 92, time->cost_exposed);
   rdp_time_put(payload + 96, time->late);
   rdp_time_put64(payload + 100, time->exposed_cpu);
   rdp_time_put(payload + 108, time->cost_exposed_cpu);
}

/* 5.7 seconds in master clock units. For its drawing to end later than that, a
 * game would have to send more than 850 full screens of the dearest mode
 * without waiting for one of them. */
#define RDP_TIME_SAVE_FAR ((mclock_t)1 << 30)

/* payload NULL: a state without the chunk, nothing in progress. */
static inline void rdp_time_load_state(struct rdp_time *time, mclock_t now, const unsigned char *payload)
{
   const mclock_t latest = now + RDP_TIME_SAVE_FAR;

   memset(time, 0, sizeof(*time));
   if (!payload)
      return;
   time->registers.other_modes[0] = rdp_time_get(payload + 0);
   time->registers.other_modes[1] = rdp_time_get(payload + 4);
   time->registers.scissor[0]     = rdp_time_get(payload + 8);
   time->registers.scissor[1]     = rdp_time_get(payload + 12);
   time->registers.color_image    = rdp_time_get(payload + 16);
   time->registers.texture_image  = rdp_time_get(payload + 20);
   time->cost       = rdp_time_get(payload + 24);
   time->open       = rdp_time_get(payload + 28);
   time->busy_until = (mclock_t)(rdp_time_get(payload + 32) | ((uint64_t)rdp_time_get(payload + 36) << 32));
   time->next_sync  = (mclock_t)(rdp_time_get(payload + 40) | ((uint64_t)rdp_time_get(payload + 44) << 32));
   time->counted    = (mclock_t)(rdp_time_get(payload + 48) | ((uint64_t)rdp_time_get(payload + 52) << 32));
   time->load_cycles = rdp_time_get(payload + 56);
   time->registers.color_address = rdp_time_get(payload + 60);
   time->registers.depth_address = rdp_time_get(payload + 64);
   time->sync_until   = (mclock_t)rdp_time_get64(payload + 68);
   time->work         = rdp_time_get64(payload + 76);
   time->exposed      = rdp_time_get64(payload + 84);
   time->cost_exposed = rdp_time_get(payload + 92);
   time->cost_exposed_vi = 0;
   time->late         = rdp_time_get(payload + 96);
   time->exposed_cpu  = rdp_time_get64(payload + 100);
   time->cost_exposed_cpu = rdp_time_get(payload + 108);
   /* rdp_bus_exposure stays below 512/256, so work is never exposed twice over.
    * A damaged state can hold more, or exposed work of no length, by which
    * rdp_time_held would divide; and work that would soon wrap to none. */
   if (time->work >> 48)
      time->work = 0;
   if (time->exposed > 2 * time->work)
      time->exposed = 2 * time->work;
   if (time->cost_exposed > 2 * (uint64_t)time->cost)
      time->cost_exposed = 2 * time->cost;
   if (time->exposed_cpu > time->exposed)
      time->exposed_cpu = time->exposed;
   if (time->cost_exposed_cpu > time->cost_exposed)
      time->cost_exposed_cpu = time->cost_exposed;
   /* Nor may a game wait for minutes for a drawing that a damaged state has end
    * then. The counters never lag behind by more than the drawing in progress. */
   if (time->busy_until < 0)
      time->busy_until = 0;
   if (time->busy_until > latest)
      time->busy_until = latest;
   if (time->sync_until > latest)
      time->sync_until = latest;
   if (time->next_sync > latest)
      time->next_sync = latest;
   if (time->counted > time->busy_until)
      time->counted = time->busy_until;
   if (time->counted < time->busy_until - RDP_TIME_SAVE_FAR)
      time->counted = time->busy_until - RDP_TIME_SAVE_FAR;
}

#ifdef __cplusplus
}
#endif

#endif

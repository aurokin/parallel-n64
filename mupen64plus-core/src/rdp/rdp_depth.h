/* * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * *
 *   Mupen64plus - rdp_depth.h                                             *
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

#ifndef M64P_RDP_RDP_DEPTH_H
#define M64P_RDP_RDP_DEPTH_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Roughly what the depth image holds, for the RDP's time (rdp_time.h): a pixel
 * that fails the depth test costs about half of one that is drawn, and the
 * depth image itself is with the renderer, which has it late and on the GPU.
 *
 * One depth stands for a cell of 8 pixels on 4 lines. It comes from the command
 * words alone, in integers, so it is the same on every host and renderer. What
 * it cannot know counts as far away, where every pixel passes: depth the CPU or
 * the RSP writes, and what an image held that was not the last one used. */
#define RDP_DEPTH_CELL_WIDTH 8
#define RDP_DEPTH_CELL_LINES 4
#define RDP_DEPTH_COLUMNS 80  /* 640 pixels */
#define RDP_DEPTH_ROWS   144  /* 576 lines */
#define RDP_DEPTH_FAR 0x3fffu

struct rdp_depth
{
   uint32_t image;        /* the address of the depth image the cells are of */
   uint32_t fill;         /* the last Set Fill Color */
   uint32_t primitive[2]; /* the last Set Primitive Depth: Z and delta Z */
   uint16_t cell[RDP_DEPTH_ROWS][RDP_DEPTH_COLUMNS]; /* 14 bits, as the RDP writes a depth */
};

/* The depth image's floating point: 3 bits of exponent, 11 of mantissa. */
static inline uint32_t rdp_depth_decode(uint32_t stored)
{
   static const uint8_t shift[8] = { 6, 5, 4, 3, 2, 1, 0, 0 };
   const unsigned int exponent = (stored >> 11) & 7;

   return (0x40000u - (0x40000u >> exponent)) + ((stored & 0x7ff) << shift[exponent]);
}

static inline uint16_t rdp_depth_encode(uint32_t depth)
{
   static const uint8_t shift[8] = { 6, 5, 4, 3, 2, 1, 0, 0 };
   unsigned int exponent = 0;

   while (exponent < 7 && (depth & (0x20000u >> exponent)))
      exponent++;
   return (uint16_t)(exponent << 11 | ((depth >> shift[exponent]) & 0x7ff));
}

static inline void rdp_depth_forget(struct rdp_depth *depth)
{
   int row, column;

   for (row = 0; row < RDP_DEPTH_ROWS; row++)
      for (column = 0; column < RDP_DEPTH_COLUMNS; column++)
         depth->cell[row][column] = RDP_DEPTH_FAR;
}

static inline void rdp_depth_reset(struct rdp_depth *depth)
{
   depth->image = 0;
   depth->fill = 0xfffcfffcu;
   depth->primitive[0] = depth->primitive[1] = 0;
   rdp_depth_forget(depth);
}

/* The depth image is the one at `image` from now on. */
static inline void rdp_depth_use(struct rdp_depth *depth, uint32_t image)
{
   if (depth->image == image)
      return;
   depth->image = image;
   rdp_depth_forget(depth);
}

/* The rectangle now holds `stored`: every cell whose middle is in it. */
static inline void rdp_depth_fill(struct rdp_depth *depth, int left, int right, int top, int bottom, uint32_t stored)
{
   int row, column;

   for (row = (top + 1) / RDP_DEPTH_CELL_LINES; row < RDP_DEPTH_ROWS && row * RDP_DEPTH_CELL_LINES + 2 < bottom; row++)
      for (column = (left + 3) / RDP_DEPTH_CELL_WIDTH;
           column < RDP_DEPTH_COLUMNS && column * RDP_DEPTH_CELL_WIDTH + 4 < right; column++)
         depth->cell[row][column] = (uint16_t)stored;
}

/* What a primitive does with depth on the lines of one row of cells. */
struct rdp_depth_test
{
   int compare, update;
   int decal;          /* passes on the surface that is there already */
   int64_t across;     /* what the depth changes by for a pixel to the right, in 16.16 */
   uint32_t tolerance; /* what it changes by for a pixel at most, in 18 bits */
};

/* How many of the pixels [left, right) of a row fail, `at` being the depth of
 * the first one in 16.16; and what the row holds afterwards. A pixel may lie
 * behind the cell's depth by what the surface changes over a pixel, or a
 * surface would hide its own neighbour's edge. */
static inline int rdp_depth_failing(struct rdp_depth *depth, const struct rdp_depth_test *test, int row,
      int left, int right, int64_t at)
{
   int failing = 0, column = left / RDP_DEPTH_CELL_WIDTH;

   if (row >= RDP_DEPTH_ROWS)
      return 0;
   if (right > RDP_DEPTH_COLUMNS * RDP_DEPTH_CELL_WIDTH)
      right = RDP_DEPTH_COLUMNS * RDP_DEPTH_CELL_WIDTH;
   for (; left < right; column++)
   {
      uint16_t *const cell = &depth->cell[row][column];
      const int end = (column + 1) * RDP_DEPTH_CELL_WIDTH < right ? (column + 1) * RDP_DEPTH_CELL_WIDTH : right;
      const int pixels = end - left;
      const int64_t middle = (at + test->across * (pixels - 1) / 2) >> 13;
      const uint32_t z = middle < 0 ? 0 : middle > 0x3ffff ? 0x3ffff : (uint32_t)middle;
      int pass = 1;

      if (test->compare)
      {
         const uint32_t old = rdp_depth_decode(*cell);
         if (test->decal)
            pass = (z > old ? z - old : old - z) <= test->tolerance;
         else
            pass = *cell == RDP_DEPTH_FAR || z < old + test->tolerance;
      }
      if (!pass)
         failing += pixels;
      else if (test->update && 2 * pixels >= RDP_DEPTH_CELL_WIDTH)
         *cell = rdp_depth_encode(z);
      at += test->across * pixels;
      left = end;
   }
   return failing;
}

/* Savestate payload ("PRDZ", docs/SAVESTATE_FORMAT.md), little-endian. */
#define RDP_DEPTH_SAVE_SIZE (16u + 2u * RDP_DEPTH_ROWS * RDP_DEPTH_COLUMNS)

static inline void rdp_depth_save(const struct rdp_depth *depth, unsigned char *payload)
{
   const uint32_t head[4] = { depth->image, depth->fill, depth->primitive[0], depth->primitive[1] };
   int i, row, column;

   for (i = 0; i < 16; i++)
      *payload++ = (unsigned char)(head[i / 4] >> 8 * (i % 4));
   for (row = 0; row < RDP_DEPTH_ROWS; row++)
      for (column = 0; column < RDP_DEPTH_COLUMNS; column++)
      {
         *payload++ = (unsigned char)depth->cell[row][column];
         *payload++ = (unsigned char)(depth->cell[row][column] >> 8);
      }
}

/* payload NULL: a state without the chunk, whose depth image is not known. */
static inline void rdp_depth_load(struct rdp_depth *depth, const unsigned char *payload)
{
   uint32_t head[4] = { 0, 0, 0, 0 };
   int i, row, column;

   rdp_depth_reset(depth);
   if (!payload)
      return;
   for (i = 0; i < 16; i++)
      head[i / 4] |= (uint32_t)*payload++ << 8 * (i % 4);
   depth->image = head[0] & 0xffffff;
   depth->fill = head[1];
   depth->primitive[0] = head[2] & 0x7fff;
   depth->primitive[1] = head[3] & 0xffff;
   for (row = 0; row < RDP_DEPTH_ROWS; row++)
      for (column = 0; column < RDP_DEPTH_COLUMNS; column++, payload += 2)
         depth->cell[row][column] = (payload[0] | payload[1] << 8) & RDP_DEPTH_FAR;
}

/* What the machine's depth image holds. NULL at full speed, where nothing is
 * followed and no memory taken, also for the titles whose drawing takes time
 * there (ROM_PARAMS.full_speed_rdp_time). */
struct rdp_depth *rdp_depth_followed(void);
/* When the content closes. */
void rdp_depth_free(void);

#ifdef __cplusplus
}
#endif

#endif

/* * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * *
 *   ParaLLEish - is_viewer.h                                              *
 *                                                                         *
 *   This program is free software; you can redistribute it and/or modify  *
 *   it under the terms of the GNU General Public License as published by  *
 *   the Free Software Foundation; either version 2 of the License, or     *
 *   (at your option) any later version.                                   *
 * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * */

#ifndef M64P_PI_IS_VIEWER_H
#define M64P_PI_IS_VIEWER_H

#include <stddef.h>
#include <stdint.h>

/* IS-Viewer 64 debug output, a development cartridge device at PI address
 * 0x13FF0000. Software writes text into the buffer at +0x20 and then the
 * byte count to +0x14; libdragon, n64-systemtest and debug libultra builds
 * print through it. Retail hardware has nothing there, so the device is only
 * mapped when PARALLEL_N64_ISVIEWER is set, and its text goes to the core
 * log one line at a time ("isviewer: <line>"). The buffer is debug state and
 * is not part of savestates. */

#define IS_VIEWER_ADDR        UINT32_C(0x13ff0000)
#define IS_VIEWER_SIZE        0x10000
#define IS_VIEWER_LENGTH_REG  0x14
#define IS_VIEWER_TEXT        0x20
/* Longer lines are logged in pieces; each but the last says "isviewer+". */
#define IS_VIEWER_LINE_MAX    200

struct pi_controller;

struct is_viewer
{
   uint32_t buffer[IS_VIEWER_SIZE / 4];
   char line[IS_VIEWER_LINE_MAX + 1];
   size_t line_length;
};

/* Nonzero when the environment asks for the device and the cartridge ROM
 * leaves its address range free (a 64 MiB ROM reaches 0x13FFFFFF). */
int is_viewer_requested(size_t rom_size);

void poweron_is_viewer(struct is_viewer* viewer);

/* PI bus word handlers; `opaque` is the pi_controller. */
int read_is_viewer(void* opaque, uint32_t address, uint32_t* value);
int write_is_viewer(void* opaque, uint32_t address, uint32_t value, uint32_t mask);

#endif

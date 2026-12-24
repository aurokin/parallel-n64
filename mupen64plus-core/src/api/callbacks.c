/* * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * *
 *   Mupen64plus-core - api/callbacks.c                                    *
 *   Mupen64Plus homepage: http://code.google.com/p/mupen64plus/           *
 *   Copyright (C) 2009 Richard Goedeken                                   *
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

/* This file contains the Core functions for handling callbacks to the
 * front-end application
 */

#include <stdlib.h>
#include <stdio.h>
#include <stdarg.h>
#include <string.h>

#include "m64p_types.h"
#include "callbacks.h"

/* local variables */
static ptr_DebugCallback pDebugFunc = NULL;
static ptr_StateCallback pStateFunc = NULL;
static void *            DebugContext = NULL;
static void *            StateContext = NULL;

/* A game that has crashed can raise the same warning at every instruction,
 * and a frontend that logs to a file would write gigabytes. Each warning, told
 * apart by its format string, is shown this often per started core. A count
 * lost between threads does no harm. */
#define REPEATS_SHOWN 100
#define WARNINGS_COUNTED 64
static struct { const char *format; unsigned int count; } Warnings[WARNINGS_COUNTED];

static unsigned int count_warning(const char *format)
{
  unsigned int i;

  for (i = 0; i < WARNINGS_COUNTED; i++)
  {
      if (Warnings[i].format == NULL)
          Warnings[i].format = format;
      if (Warnings[i].format == format)
      {
          if (Warnings[i].count <= REPEATS_SHOWN)
              Warnings[i].count++;
          return Warnings[i].count;
      }
  }
  return 1;
}

/* global Functions for use by the Core */
m64p_error SetDebugCallback(ptr_DebugCallback pFunc, void *Context)
{
    pDebugFunc = pFunc;
    DebugContext = Context;
    memset(Warnings, 0, sizeof(Warnings));
    return M64ERR_SUCCESS;
}

m64p_error SetStateCallback(ptr_StateCallback pFunc, void *Context)
{
    pStateFunc = pFunc;
    StateContext = Context;
    return M64ERR_SUCCESS;
}

void DebugMessage(int level, const char *message, ...)
{
  char msgbuf[256];
  unsigned int repeats = 0;
  va_list args;

  if (pDebugFunc == NULL)
      return;

  if (level == M64MSG_ERROR || level == M64MSG_WARNING)
      repeats = count_warning(message);
  if (repeats > REPEATS_SHOWN)
      return;

  va_start(args, message);
  vsnprintf(msgbuf, sizeof(msgbuf), message, args);
  msgbuf[sizeof(msgbuf) - 1] = '\0';

  (*pDebugFunc)(DebugContext, level, msgbuf);

  va_end(args);

  if (repeats == REPEATS_SHOWN)
      (*pDebugFunc)(DebugContext, level, "The last message has come many times and is not shown again.");
}

void StateChanged(m64p_core_param param_type, int new_value)
{
    if (pStateFunc == NULL)
        return;

    (*pStateFunc)(StateContext, param_type, new_value);
}



/* * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * *
 *   Mupen64plus - rdp_depth.c                                             *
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

#include "rdp_depth.h"

#include <stdlib.h>

#include "main/device.h"
#include "main/main.h"

static struct rdp_depth *followed;

struct rdp_depth *rdp_depth_followed(void)
{
   if (!g_dev.dp.device_time || !g_dev.sp.timeslice)
      return NULL;
   if (!followed)
   {
      followed = (struct rdp_depth *)malloc(sizeof(*followed));
      if (followed)
         rdp_depth_reset(followed);
   }
   return followed;
}

void rdp_depth_free(void)
{
   free(followed);
   followed = NULL;
}

/* * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * *
 *   Mupen64plus - plugin.h                                                *
 *   Mupen64Plus homepage: http://code.google.com/p/mupen64plus/           *
 *   Copyright (C) 2002 Hacktarux                                          *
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

#ifndef PLUGIN_H
#define PLUGIN_H

#include "api/m64p_common.h"
#include "api/m64p_plugin.h"
#include "rsp/rsp_state.h"

enum rsp_plugin_type
{
   RSP_CXD4,
   RSP_PARALLEL
};

/* Connects paraLLEl-RDP and the given RSP, then starts them. RSP_PARALLEL
 * falls back to CXD4 in a build without paraLLEl-RSP. */
extern void plugin_connect_all(enum rsp_plugin_type rsp_plugin);

extern GFX_INFO gfx_info;

extern CONTROL Controls[4];

/*** Version requirement information ***/
#define RSP_API_VERSION   0x20000
#define GFX_API_VERSION   0x20200
#define INPUT_API_VERSION 0x20000

/* video plugin function pointers */
typedef struct _gfx_plugin_functions
{
	ptr_PluginGetVersion getVersion;
	ptr_ChangeWindow     changeWindow;
	ptr_InitiateGFX      initiateGFX;
	ptr_MoveScreen       moveScreen;
	ptr_ProcessDList     processDList;
	ptr_ProcessRDPList   processRDPList;
	ptr_RomClosed        romClosed;
	ptr_RomOpen          romOpen;
	ptr_ShowCFB          showCFB;
	ptr_UpdateScreen     updateScreen;
	ptr_ViStatusChanged  viStatusChanged;
	ptr_ViWidthChanged   viWidthChanged;
	ptr_ReadScreen2      readScreen;
	ptr_SetRenderingCallback setRenderingCallback;

	/* frame buffer plugin spec extension */
	ptr_FBRead          fBRead;
	ptr_FBWrite         fBWrite;
	ptr_FBGetFrameBufferInfo fBGetFrameBufferInfo;
} gfx_plugin_functions;

extern gfx_plugin_functions gfx;

/* input plugin function pointers */
typedef struct _input_plugin_functions
{
	ptr_PluginGetVersion    getVersion;
	ptr_ControllerCommand   controllerCommand;
	ptr_GetKeys             getKeys;
	ptr_InitiateControllers initiateControllers;
	ptr_ReadController      readController;
	ptr_RomClosed           romClosed;
	ptr_RomOpen             romOpen;
} input_plugin_functions;

extern input_plugin_functions input;

/* RSP plugin function pointers */
typedef struct _rsp_plugin_functions
{
	ptr_PluginGetVersion    getVersion;
	ptr_DoRspCycles         doRspCycles;
	ptr_InitiateRSP         initiateRSP;
	ptr_RomClosed           romClosed;
	/* Register-file access for savestates (rsp/rsp_state.h). */
	ptr_RspGetState         getState;
	ptr_RspSetState         setState;
	void (*runSlice)(unsigned instructions);
	void (*imemChanged)(void);
	/* Issues up to `instructions` that no other processor can observe,
	 * stopping before BREAK, any MTC0 or a semaphore read (a pending branch
	 * is kept as runSlice keeps it); returns how many it issued. With stall
	 * timing both numbers are RSP clocks, and the clocks the stopping
	 * instruction waits are spent, so it issues on the next one. NULL when
	 * the plugin cannot. */
	unsigned (*runPrivate)(unsigned instructions);
	/* runSlice, after which the plugin may run further than it was granted, as
	 * long as nobody can tell: DMEM, the PC and the register file are then
	 * those of a later clock until settle puts them back to the last one
	 * granted. NULL when the plugin cannot (settle too). getState settles. */
	void (*runSliceAhead)(unsigned instructions);
	void (*settle)(void);
	/* Chooses what runSlice and runPrivate count: RSP clocks under the
	 * pipeline model of rsp/rsp_timing.h, or one per instruction. */
	void (*setStallTiming)(int enabled);
} rsp_plugin_functions;

extern rsp_plugin_functions rsp;

/* Undoes what the RSP plugin has run beyond its last grant (`settle` above),
 * granting nothing. */
static inline void rsp_settle(void)
{
   if (rsp.settle)
      rsp.settle();
}

#endif


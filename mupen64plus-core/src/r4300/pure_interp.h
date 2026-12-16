/* * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * *
 *   Mupen64plus - pure_interp.h                                           *
 *   Mupen64Plus homepage: http://code.google.com/p/mupen64plus/           *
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

#ifndef M64P_R4300_PURE_INTERP_H
#define M64P_R4300_PURE_INTERP_H

void pure_interpreter_init(void);
void pure_interpreter(void);
/* Executes the instruction at PC (a branch together with its delay slot), as
 * one iteration of pure_interpreter() does. For the block JIT, which runs
 * through it whatever it does not compile. */
void pure_interpreter_step(void);
/* The same for an instruction the caller has already reported to the cost
 * model (cpu_time_instruction): the step does not report it again. Only for
 * an instruction without a delay slot, or one that raises before its slot. */
void pure_interpreter_step_charged(void);

#endif /* M64P_R4300_PURE_INTERP_H */

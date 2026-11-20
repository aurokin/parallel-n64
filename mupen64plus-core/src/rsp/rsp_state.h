/* * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * *
 *   ParaLLEish - rsp_state.h                                              *
 *                                                                         *
 *   This program is free software; you can redistribute it and/or modify  *
 *   it under the terms of the GNU General Public License as published by  *
 *   the Free Software Foundation; either version 2 of the License, or     *
 *   (at your option) any later version.                                   *
 * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * */

#ifndef M64P_RSP_RSP_STATE_H
#define M64P_RSP_RSP_STATE_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* RSP state the fixed savestate layout lacks, in a form both LLE plugins
 * (CXD4 and paraLLEl-RSP) can produce and consume, so a state saved under
 * one loads under the other. SP_PC, SP_STATUS, DMEM and IMEM are already in
 * the fixed layout. */
struct rsp_arch_state
{
   uint32_t sr[32];         /* scalar registers; sr[0] is 0 */
   uint16_t vr[32][8];      /* vector registers, element 0 first */
   uint16_t acc[3][8];      /* accumulator bits 47:32, 31:16, 15:0 per element */
   uint16_t vco, vcc, vce;  /* as CFC2 reads them; VCE is architecturally 8 bits */
   uint16_t div_in;         /* upper half latched by VRCPH/VRSQH */
   uint16_t div_out;        /* upper half of the last VRCP/VRSQ family result */
   uint8_t  dp;             /* VRCPH/VRSQH armed a double-precision VRCPL/VRSQL */
   uint8_t  pending_branch; /* the instruction at SP_PC is a taken branch's delay slot */
   uint32_t branch_target;  /* where that branch goes */
   /* SP_STATUS reads (MFC0) after which a polling task yields to the CPU.
    * Both plugins start at RSP_STATE_STATUS_TIMEOUT and drop to 16 after the
    * first yield they cannot explain; it is emulator state, not hardware. */
   uint32_t status_timeout;
};

#define RSP_STATE_STATUS_TIMEOUT 0x7fff

/* Plugin hooks. get returns 0 when the plugin is not at a point it can
 * describe exactly (the save then fails and can be retried a frame later). */
typedef int (*ptr_RspGetState)(struct rsp_arch_state* state);
typedef void (*ptr_RspSetState)(const struct rsp_arch_state* state);

/* The state a powered-on RSP starts from. */
void rsp_state_power_on(struct rsp_arch_state* state);

/* Encoding of the state, little-endian, for savestates. */
#define RSP_TRAILER_PAYLOAD 716u

void rsp_state_encode(const struct rsp_arch_state* state, uint32_t task_locked, int has_registers,
      unsigned char payload[RSP_TRAILER_PAYLOAD]);
void rsp_state_decode(const unsigned char payload[RSP_TRAILER_PAYLOAD], struct rsp_arch_state* state,
      uint32_t* task_locked, int* has_registers);

#ifdef __cplusplus
}
#endif

#endif

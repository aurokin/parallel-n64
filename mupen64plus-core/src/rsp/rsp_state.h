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

/* The RSP pipeline's recent issue history (rsp/rsp_timing.h): what decides
 * how long the next instructions wait. Index 0 is the previous clock. Only
 * a register's newest write is recorded. All zero is an idle pipeline. */
struct rsp_pipeline_state
{
   uint32_t gpr_write[2];   /* scalar registers loaded one and two clocks ago */
   uint32_t vr_write[3];    /* vector registers written one to three clocks ago */
   uint8_t  load[2];        /* a load-class instruction issued one, two clocks ago */
   uint8_t  single_issue;   /* the next instruction issues alone */
   uint8_t  bubble;         /* a taken branch's extra clock has yet to pass */
   uint8_t  paired;         /* the instruction at SP_PC issued with the one before it */
   /* Zero. Makes the state four 64-bit words, which the timing model
    * compares and copies whole on every instruction. */
   uint8_t  reserved[7];
};

/* RSP state the fixed savestate layout lacks, in a form both RSP plugins
 * (CXD4 and paraLLEl-RSP) can produce and consume, so a state saved under
 * one loads under the other. SP_PC, SP_STATUS, DMEM and IMEM are already in
 * the fixed layout. The savestate carries it in a "PRSP" trailer
 * (docs/SAVESTATE_FORMAT.md). */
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
   /* Only meaningful with stall timing; otherwise zero. It is saved with the
    * slice state (PRTS version 2), not in the PRSP trailer. */
   struct rsp_pipeline_state pipeline;
};

#define RSP_STATE_STATUS_TIMEOUT 0x7fff

/* What doRspCycles returns when the task used up the budget it was called
 * with, in RSP instructions, and is still running: SP_STATUS shows HALT clear
 * and the next call goes on from SP_PC. Any other value means the task ended
 * or yielded. The plugins count the budget at branches and jumps only, and
 * roughly: it bounds a task that never ends, it does not time one. */
#define RSP_TASK_SPENT 0xffffffffu
/* The same for a task that polls DPC_CURRENT or DPC_STATUS while the RDP is
 * frozen. Nothing it waits for can happen before the CPU ends the freeze or sets
 * FLUSH. */
#define RSP_TASK_NEEDS_RDP 0xfffffffeu
/* How many such polls in a row, with no COP0 write between them, tell a wait
 * from a look at the registers. */
#define RSP_FROZEN_POLLS 256
/* No budget, for callers that know the task ends. */
#define RSP_TASK_UNLIMITED 0x7fffffffu

/* Plugin hooks. get returns 0 when the plugin is not at a point it can
 * describe exactly (the save then fails and can be retried a frame later). */
typedef int (*ptr_RspGetState)(struct rsp_arch_state* state);
typedef void (*ptr_RspSetState)(const struct rsp_arch_state* state);

/* The state a powered-on RSP starts from. */
void rsp_state_power_on(struct rsp_arch_state* state);

struct rsp_core;

/* The trailer: "PRSP", version, payload length, payload. */
#define RSP_TRAILER_VERSION 1u
#define RSP_TRAILER_PAYLOAD 712u
#define RSP_TRAILER_SIZE (12u + RSP_TRAILER_PAYLOAD)

/* Writes the trailer for the current core and plugin state. Returns 0 if the
 * plugin cannot describe its state exactly at this point. */
int rsp_trailer_write(const struct rsp_core* sp, unsigned char out[RSP_TRAILER_SIZE]);

/* Looks for a PRSP chunk among the self-describing chunks in `chunks` and
 * applies it. Returns 1 if it was applied, 0 if absent or not understood. */
int rsp_trailer_apply(struct rsp_core* sp, const unsigned char* chunks, size_t length);

/* The pipeline history as the slice chunk carries it. */
#define RSP_PIPELINE_PAYLOAD 28u
void rsp_pipeline_encode(const struct rsp_pipeline_state* pipeline,
      unsigned char payload[RSP_PIPELINE_PAYLOAD]);
void rsp_pipeline_decode(const unsigned char payload[RSP_PIPELINE_PAYLOAD],
      struct rsp_pipeline_state* pipeline);

/* Writes the plugin's current pipeline history; 0 if it cannot say. */
int rsp_pipeline_write(unsigned char payload[RSP_PIPELINE_PAYLOAD]);

/* Gives the plugin that history, or an idle pipeline for NULL, leaving the
 * rest of its state as it is. */
void rsp_pipeline_apply(const unsigned char* payload);

/* Encoding helpers, exposed for tests and tools. */
void rsp_state_encode(const struct rsp_arch_state* state, uint32_t task_locked,
      unsigned char payload[RSP_TRAILER_PAYLOAD]);
void rsp_state_decode(const unsigned char payload[RSP_TRAILER_PAYLOAD], struct rsp_arch_state* state,
      uint32_t* task_locked);

#ifdef __cplusplus
}
#endif

#endif

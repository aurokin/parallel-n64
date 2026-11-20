/* * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * *
 *   ParaLLEish - rsp_state.c                                              *
 *                                                                         *
 *   This program is free software; you can redistribute it and/or modify  *
 *   it under the terms of the GNU General Public License as published by  *
 *   the Free Software Foundation; either version 2 of the License, or     *
 *   (at your option) any later version.                                   *
 * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * */

#include "rsp_state.h"

#include <string.h>

#include "rsp_core.h"
#include "plugin/plugin.h"

static const unsigned char rsp_trailer_magic[4] = { 'P', 'R', 'S', 'P' };

/* Payload offsets; every field is little-endian. */
enum
{
   OFF_CORE_FLAGS     = 0,   /* bit 0: the core holds a yielded task (rsp_task_locked) */
   OFF_CONTENT        = 4,   /* bit 0: the register file below is present */
   OFF_TIMEOUT        = 8,
   OFF_BRANCH_TARGET  = 12,
   OFF_PENDING_BRANCH = 16,
   OFF_DP             = 17,
   OFF_DIV_IN         = 18,
   OFF_DIV_OUT        = 20,
   OFF_VCO            = 22,
   OFF_VCC            = 24,
   OFF_VCE            = 26,
   OFF_SR             = 28,
   OFF_VR             = OFF_SR + 32 * 4,
   OFF_ACC            = OFF_VR + 32 * 8 * 2,
   OFF_END            = OFF_ACC + 3 * 8 * 2
};

typedef char rsp_trailer_payload_size_matches[(OFF_END == RSP_TRAILER_PAYLOAD) ? 1 : -1];

static void put16(unsigned char* p, uint16_t v) { p[0] = (unsigned char)v; p[1] = (unsigned char)(v >> 8); }
static void put32(unsigned char* p, uint32_t v) { put16(p, (uint16_t)v); put16(p + 2, (uint16_t)(v >> 16)); }
static uint16_t get16(const unsigned char* p) { return (uint16_t)(p[0] | (p[1] << 8)); }
static uint32_t get32(const unsigned char* p) { return get16(p) | ((uint32_t)get16(p + 2) << 16); }

void rsp_state_power_on(struct rsp_arch_state* state)
{
   memset(state, 0, sizeof(*state));
   state->status_timeout = RSP_STATE_STATUS_TIMEOUT;
}

void rsp_state_encode(const struct rsp_arch_state* state, uint32_t task_locked, int has_registers,
      unsigned char payload[RSP_TRAILER_PAYLOAD])
{
   unsigned r, i;

   memset(payload, 0, RSP_TRAILER_PAYLOAD);
   put32(payload + OFF_CORE_FLAGS, task_locked ? 1u : 0u);
   put32(payload + OFF_CONTENT, has_registers ? 1u : 0u);
   if (!has_registers)
      return;
   put32(payload + OFF_TIMEOUT, state->status_timeout);
   put32(payload + OFF_BRANCH_TARGET, state->branch_target);
   payload[OFF_PENDING_BRANCH] = state->pending_branch;
   payload[OFF_DP] = state->dp;
   put16(payload + OFF_DIV_IN, state->div_in);
   put16(payload + OFF_DIV_OUT, state->div_out);
   put16(payload + OFF_VCO, state->vco);
   put16(payload + OFF_VCC, state->vcc);
   put16(payload + OFF_VCE, state->vce);
   for (r = 0; r < 32; r++)
      put32(payload + OFF_SR + 4 * r, state->sr[r]);
   for (r = 0; r < 32; r++)
      for (i = 0; i < 8; i++)
         put16(payload + OFF_VR + 16 * r + 2 * i, state->vr[r][i]);
   for (r = 0; r < 3; r++)
      for (i = 0; i < 8; i++)
         put16(payload + OFF_ACC + 16 * r + 2 * i, state->acc[r][i]);
}

void rsp_state_decode(const unsigned char payload[RSP_TRAILER_PAYLOAD], struct rsp_arch_state* state,
      uint32_t* task_locked, int* has_registers)
{
   unsigned r, i;

   *task_locked = get32(payload + OFF_CORE_FLAGS) & 1u;
   *has_registers = (get32(payload + OFF_CONTENT) & 1u) != 0;
   state->status_timeout = get32(payload + OFF_TIMEOUT);
   state->branch_target = get32(payload + OFF_BRANCH_TARGET);
   state->pending_branch = payload[OFF_PENDING_BRANCH];
   state->dp = payload[OFF_DP];
   state->div_in = get16(payload + OFF_DIV_IN);
   state->div_out = get16(payload + OFF_DIV_OUT);
   state->vco = get16(payload + OFF_VCO);
   state->vcc = get16(payload + OFF_VCC);
   state->vce = get16(payload + OFF_VCE);
   for (r = 0; r < 32; r++)
      state->sr[r] = get32(payload + OFF_SR + 4 * r);
   state->sr[0] = 0;
   for (r = 0; r < 32; r++)
      for (i = 0; i < 8; i++)
         state->vr[r][i] = get16(payload + OFF_VR + 16 * r + 2 * i);
   for (r = 0; r < 3; r++)
      for (i = 0; i < 8; i++)
         state->acc[r][i] = get16(payload + OFF_ACC + 16 * r + 2 * i);
}

int rsp_trailer_write(const struct rsp_core* sp, unsigned char out[RSP_TRAILER_SIZE])
{
   struct rsp_arch_state state;
   int has_registers = 0;

   memset(&state, 0, sizeof(state));
   /* HLE has no register file; its states carry only the core bookkeeping. */
   if (rsp.getState)
   {
      if (!rsp.getState(&state))
         return 0;
      has_registers = 1;
   }
   memcpy(out, rsp_trailer_magic, 4);
   put32(out + 4, RSP_TRAILER_VERSION);
   put32(out + 8, RSP_TRAILER_PAYLOAD);
   rsp_state_encode(&state, sp->rsp_task_locked, has_registers, out + 12);
   return 1;
}

int rsp_trailer_apply(struct rsp_core* sp, const unsigned char* chunks, size_t length)
{
   size_t offset = 0;

   /* Chunks are tag, version, payload length, payload; unknown ones are skipped. */
   while (offset + 12 <= length)
   {
      uint32_t version = get32(chunks + offset + 4);
      uint32_t size = get32(chunks + offset + 8);
      const unsigned char* payload = chunks + offset + 12;

      if (size > length - offset - 12)
         return 0;
      if (memcmp(chunks + offset, rsp_trailer_magic, 4) == 0 &&
            version == RSP_TRAILER_VERSION && size == RSP_TRAILER_PAYLOAD)
      {
         struct rsp_arch_state state;
         uint32_t task_locked;
         int has_registers;

         memset(&state, 0, sizeof(state));
         rsp_state_decode(payload, &state, &task_locked, &has_registers);
         /* Writers never store a pending branch (both plugins resolve it into
          * SP_PC before returning); a chunk that has one is not understood. */
         if (has_registers && state.pending_branch)
            return 0;
         sp->rsp_task_locked = task_locked;
         if (has_registers && rsp.setState)
            rsp.setState(&state);
         return 1;
      }
      offset += 12 + size;
   }
   return 0;
}

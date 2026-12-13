/* * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * *
 *   Mupen64plus - regcache.c                                              *
 *   Mupen64Plus homepage: http://code.google.com/p/mupen64plus/           *
 *   Copyright (C) 2007 Richard Goedeken (Richard42)                       *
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

#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <boolean.h>

#include "regcache.h"

#include "api/m64p_types.h"
#include "api/callbacks.h"
#include "r4300/recomp.h"
#include "r4300/r4300.h"
#include "r4300/recomph.h"

static struct precomp_instr *last_access[8];
static struct precomp_instr *free_since[8];
static int dirty[8];

static int r64[8];
static native_type *reg_content[8];
static native_type *r0;

void init_cache(struct precomp_instr* start)
{
   int i;

   for (i=0; i<8; i++)
   {
      last_access[i] = NULL;
      free_since[i] = start;
      reg_content[i] = NULL;
      dirty[i] = 0;
      r64[i] = 0;
   }

   r0 = (native_type*)reg;
}

void free_all_registers(void)
{
  int i;

  for (i = 0; i < 8; i++)
  {
    if (last_access[i])
      free_register(i);
    else
    {
      while (free_since[i] <= dst)
      {
        free_since[i]->reg_cache_infos.needed_registers[i] = NULL;
        free_since[i]++;
      }
    }
  }
}

void simplify_access(void)
{
   int i;

   dst->local_addr = code_length;
   for(i=0; i<8; i++)
      dst->reg_cache_infos.needed_registers[i] = NULL;
}

/* A decoded page has at most two fetch comparisons per instruction
 * (mapping and opcode). Keep miss writebacks out of the hot instruction
 * stream. Their R15-relative stores remain valid if the code buffer moves. */
struct fetch_exit {
   unsigned int displacement, stub, size;
   unsigned char stores[8 * 10]; /* MOVSXD + MOV [R15+disp32], r64 per GPR */
};
static struct fetch_exit fetch_exits[2 * 1024];
static unsigned int fetch_exit_count;

void gen_fetch_miss_jump(unsigned int stub)
{
   unsigned int displacement, start;
   put8(0x0f); put8(0x85); /* JNE rel32 to cold stub or writeback exit */
   displacement = code_length;
   put32(stub - (displacement + 4));
   start = code_length;
   spill_dirty_registers_for_exit();
   if ((unsigned)code_length != start)
   {
      struct fetch_exit *exit;
      assert(fetch_exit_count < sizeof(fetch_exits)/sizeof(fetch_exits[0]));
      exit = &fetch_exits[fetch_exit_count++];
      exit->displacement = displacement;
      exit->stub = stub;
      exit->size = code_length - start;
      assert(exit->size <= sizeof(exit->stores));
      memcpy(exit->stores, *inst_pointer + start, exit->size);
      code_length = start;
   }
}

void finish_fetch_exits(void)
{
   unsigned int i, j;
   for (i = 0; i < fetch_exit_count; ++i)
   {
      const struct fetch_exit *exit = &fetch_exits[i];
      uint32_t rel = code_length - (exit->displacement + 4);
      memcpy(*inst_pointer + exit->displacement, &rel, sizeof(rel));
      for (j = 0; j < exit->size; ++j)
         put8(exit->stores[j]);
      put8(0xe9);
      put32(exit->stub - (code_length + 4));
   }
   fetch_exit_count = 0;
}

void free_registers_move_start(void)
{
  /* flush all dirty registers and clear needed_registers table */
  free_all_registers();

  /* now move the start of the new instruction down past the flushing instructions */
  simplify_access();
}

// this function frees a specific X86 GPR
void free_register(int reg)
{
  struct precomp_instr *last;

  if (last_access[reg])
    last = last_access[reg]+1;
  else
    last = free_since[reg];
   
  while (last <= dst)
  {
     if (last_access[reg] && dirty[reg])
        last->reg_cache_infos.needed_registers[reg] = reg_content[reg];
     else
        last->reg_cache_infos.needed_registers[reg] = NULL;

     last++;
  }

  if (!last_access[reg]) 
  {
    free_since[reg] = dst+1;
    return;
  }

  if (dirty[reg]) 
  {
     if (r64[reg])
        mov_m64rel_xreg64((uint64_t*)reg_content[reg], reg);
     else
     {
        movsxd_reg64_reg32(reg, reg);
        mov_m64rel_xreg64((uint64_t*)reg_content[reg], reg);
     }
  }

  last_access[reg] = NULL;
  free_since[reg] = dst+1;

}

int lru_register(void)
{
   uint64_t oldest_access = 0xFFFFFFFFFFFFFFFFULL;
   int i, reg = 0;

   for (i=0; i<8; i++)
   {
      bool ret  = i != ESP;
      bool ret2 = (native_type)last_access[i] < oldest_access;
      bool ret_fin = ret && ret2;

      if (ret_fin)
      {
         oldest_access = (native_type)last_access[i];
         reg = i;
      }
   }
   return reg;
}

void set_register_state(int reg, uint32_t *addr, int _dirty, int _is64bits)
{
   last_access[reg]    = NULL;
   if (addr)
      last_access[reg] = dst;
   reg_content[reg]    = (native_type*) addr;
   r64[reg]            = -1;
   r64[reg]            = _is64bits;
   dirty[reg]          = _dirty;
}

int lru_base_register(void) /* EBP cannot be used as a base register for SIB addressing byte */
{
   uint64_t oldest_access = 0xFFFFFFFFFFFFFFFFULL;
   int i, reg = 0;

   for (i=0; i<8; i++)
   {
      if (i != ESP && i != EBP && (uint64_t) last_access[i] < oldest_access)
      {
         oldest_access = (uint64_t)last_access[i];
         reg = i;
      }
   }
   return reg;
}

/* Frees and returns the least recently used host register other than keep1
 * and keep2, for a scratch value the cache does not track. */
int free_scratch_register(int keep1, int keep2)
{
   uint64_t oldest_access = 0xFFFFFFFFFFFFFFFFULL;
   int i, reg = -1;

   for (i = 0; i < 8; i++)
   {
      if (i == ESP || i == keep1 || i == keep2)
         continue;
      if ((uint64_t)last_access[i] < oldest_access)
      {
         oldest_access = (uint64_t)last_access[i];
         reg = i;
      }
   }
   free_register(reg);
   return reg;
}

/* Emits stores of every dirty cached register for a path that leaves the
 * block and never returns (an exception); the cache state is unchanged, so
 * the code after it compiles as if the path did not exist. */
void spill_dirty_registers_for_exit(void)
{
   int i;

   for (i = 0; i < 8; i++)
   {
      if (!last_access[i] || !dirty[i])
         continue;
      if (!r64[i])
         movsxd_reg64_reg32(i, i);
      mov_m64rel_xreg64((uint64_t*)reg_content[i], i);
   }
}

int lock_register(int reg)
{
   free_register(reg);
   last_access[reg] = (struct precomp_instr *) 0xFFFFFFFFFFFFFFFFULL;
   reg_content[reg] = NULL;
   return reg;
}

void unlock_register(int reg)
{
   last_access[reg] = NULL;
}

// this function finds a register to put the data contained in addr,
// if there was another value before it's cleanly removed of the
// register cache. After that, the register number is returned.
// If data are already cached, the function only returns the register number
// this function is similar to allocate_register_32 except it loads
// a 64 bits value
int allocate_register_64(uint64_t *addr)
{
  int reg;

  /* is it already cached? */
  if (addr)
  {
     unsigned i;
     for (i = 0; i < 8; i++)
     {
        if (last_access[i] && reg_content[i] == addr)
        {
           struct precomp_instr *last = last_access[i]+1;

           while (last <= dst)
           {
              last->reg_cache_infos.needed_registers[i] = reg_content[i];
              last++;
           }
           last_access[i] = dst;
           if (r64[i] == 0)
           {
              movsxd_reg64_reg32(i, i);
              r64[i] = 1;
           }
           return i;
        }
     }
  }

  /* it's not cached, so take the least recently used register */
  reg = lru_register();
   
  if (last_access[reg])
    free_register(reg);
  else
  {
    while (free_since[reg] <= dst)
    {
      free_since[reg]->reg_cache_infos.needed_registers[reg] = NULL;
      free_since[reg]++;
    }
  }
   
  last_access[reg] = dst;
  reg_content[reg] = addr;
  dirty[reg] = 0;
  r64[reg] = 1;
   
  if (addr)
  {
    if (addr == r0)
      xor_reg64_reg64(reg, reg);
    else
      mov_xreg64_m64rel(reg, addr);
  }

  return reg;
}

int allocate_register_32(uint32_t *addr)
{
   int reg = 0;

   /* is it already cached ? */
   if (addr)
   {
      int i;

      for (i = 0; i < 8; i++)
      {
         if (last_access[i] && (uint32_t*) reg_content[i] == addr)
         {
            struct precomp_instr *last = (struct precomp_instr*)(last_access[i] + 1);

            while (last <= dst)
            {
               last->reg_cache_infos.needed_registers[i] = reg_content[i];
               last++;
            }

            last_access[i] = dst;
            /* A read-only word access preserves the cached full-width value. */

            return i;
         }
      }
   }

   /* it's not cached, so take the least recently used register */
   reg = lru_register();

   if (last_access[reg])
      free_register(reg);
   else
   {
      while (free_since[reg] <= dst)
      {
         free_since[reg]->reg_cache_infos.needed_registers[reg] = NULL;
         free_since[reg]++;
      }
   }

   last_access[reg] = dst;
   reg_content[reg] = (uint64_t*) addr;
   dirty[reg]       = 0;
   r64[reg]         = 1;

   if (addr)
   {
      if (addr == (uint32_t*) r0)
         xor_reg32_reg32(reg, reg);
      else
         mov_xreg64_m64rel(reg, (uint64_t*) addr);
   }

   return reg;
}


// this function checks if the data located at addr are cached in a register
// and then, it returns 1  if it's a 64 bit value
//                      0  if it's a 32 bit value
//                      -1 if it's not cached
int is64(uint32_t *addr)
{
   int i;
   for (i = 0; i < 8; i++)
   {
      if (last_access[i] && reg_content[i] == (native_type*)addr)
      {
         return r64[i];
      }
   }
   return -1;
}

int allocate_register_32_w(uint32_t *addr)
{
  int reg = 0, i;
   
  /* is it already cached ? */
  for (i = 0; i < 8; i++)
  {
    if (last_access[i] && reg_content[i] == (uint64_t*) addr)
    {
      struct precomp_instr *last = last_access[i] + 1;
         
      while (last <= dst)
      {
        last->reg_cache_infos.needed_registers[i] = NULL;
        last++;
      }
      last_access[i] = dst;
      dirty[i] = 1;
      r64  [i] = 0;
      return i;
    }
  }

  // it's not cached, so take the least recently used register
  reg = lru_register();
   
  if (last_access[reg])
    free_register(reg);
  else
  {
    while (free_since[reg] <= dst)
    {
      free_since[reg]->reg_cache_infos.needed_registers[reg] = NULL;
      free_since[reg]++;
    }
  }
   
  last_access[reg] = dst;
  reg_content[reg] = (uint64_t*) addr;
  dirty[reg] = 1;
  r64[reg] = 0;

  return reg;
}

int allocate_register_64_w(uint64_t *addr)
{
   int reg, i;

   // is it already cached?
   for (i = 0; i < 8; i++)
   {
      if (last_access[i] && reg_content[i] == addr)
      {
         struct precomp_instr *last = last_access[i] + 1;

         while (last <= dst)
         {
            last->reg_cache_infos.needed_registers[i] = NULL;
            last++;
         }
         last_access[i] = dst;
         r64[i]   = 1;
         dirty[i] = 1;
         return i;
      }
   }

   // it's not cached, so take the least recently used register
   reg = lru_register();

   if (last_access[reg])
      free_register(reg);
   else
   {
      while (free_since[reg] <= dst)
      {
         free_since[reg]->reg_cache_infos.needed_registers[reg] = NULL;
         free_since[reg]++;
      }
   }

   last_access[reg] = dst;
   reg_content[reg] = addr;
   dirty[reg] = 1;
   r64[reg] = 1;

   return reg;
}

void allocate_register_32_manually(int reg, uint32_t *addr)
{
   int i;

   /* check if we just happen to already have this r4300 reg cached in the requested x86 reg */
   if (last_access[reg] && reg_content[reg] == (uint64_t*) addr)
   {
      struct precomp_instr *last = last_access[reg] + 1;
      while (last <= dst)
      {
         last->reg_cache_infos.needed_registers[reg] = reg_content[reg];
         last++;
      }
      last_access[reg] = dst;
      /* we won't touch r64 or dirty; the register returned is "read-only" */
      return;
   }

   /* otherwise free up the requested x86 register */
   if (last_access[reg])
      free_register(reg);
   else
   {
      while (free_since[reg] <= dst)
      {
         free_since[reg]->reg_cache_infos.needed_registers[reg] = NULL;
         free_since[reg]++;
      }
   }

   /* if the r4300 register is already cached in a different x86 register, then copy it to the requested x86 register */
   for (i=0; i<8; i++)
   {
      if (last_access[i] && reg_content[i] == (uint64_t*) addr)
      {
         struct precomp_instr *last = last_access[i]+1;
         while (last <= dst)
         {
            last->reg_cache_infos.needed_registers[i] = reg_content[i];
            last++;
         }
         last_access[i] = dst;
         if (r64[i])
            mov_reg64_reg64(reg, i);
         else
            mov_reg32_reg32(reg, i);
         last_access[reg] = dst;
         r64[reg] = r64[i];
         dirty[reg] = dirty[i];
         reg_content[reg] = reg_content[i];
         /* free the previous x86 register used to cache this r4300 register */
         free_since[i] = dst + 1;
         last_access[i] = NULL;
         return;
      }
   }

   /* A word read must also preserve the guest register's upper half. */
   last_access[reg] = dst;
   reg_content[reg] = (uint64_t*) addr;
   dirty[reg] = 0;
   r64[reg] = 1;

   if ((uint64_t*) addr == r0)
      xor_reg32_reg32(reg, reg);
   else
      mov_xreg64_m64rel(reg, (uint64_t*) addr);
}

void allocate_register_32_manually_w(int reg, uint32_t *addr)
{
   int i;

   /* check if we just happen to already have this r4300 reg cached in the requested x86 reg */
   if (last_access[reg] && reg_content[reg] == (uint64_t*) addr)
   {
      struct precomp_instr *last = last_access[reg]+1;
      while (last <= dst)
      {
         last->reg_cache_infos.needed_registers[reg] = NULL;
         last++;
      }
      last_access[reg] = dst;
      r64[reg] = 0;
      dirty[reg] = 1;
      return;
   }

   /* otherwise free up the requested x86 register */
   if (last_access[reg])
      free_register(reg);
   else
   {
      while (free_since[reg] <= dst)
      {
         free_since[reg]->reg_cache_infos.needed_registers[reg] = NULL;
         free_since[reg]++;
      }
   }

   /* if the r4300 register is already cached in a different x86 register, then free it and bind to the requested x86 register */
   for (i = 0; i < 8; i++)
   {
      if (last_access[i] && reg_content[i] == (uint64_t*) addr)
      {
         struct precomp_instr *last = last_access[i] + 1;
         while (last <= dst)
         {
            last->reg_cache_infos.needed_registers[i] = NULL;
            last++;
         }
         last_access[reg] = dst;
         reg_content[reg] = reg_content[i];
         dirty[reg] = 1;
         r64[reg] = 0;
         /* free the previous x86 register used to cache this r4300 register */
         free_since[i] = dst+1;
         last_access[i] = NULL;
         return;
      }
   }

   /* otherwise just set up the requested register as 32-bit */
   last_access[reg] = dst;
   reg_content[reg] = (uint64_t*) addr;
   dirty[reg] = 1;
   r64[reg] = 0;
}

// 0x48 0x83 0xEC 0x8                     sub rsp, byte 8
// 0x48 0xA1           0xXXXXXXXXXXXXXXXX mov rax, qword (&code start)
// 0x48 0x05                   0xXXXXXXXX add rax, dword (local_addr)
// 0x48 0x89 0x04 0x24                    mov [rsp], rax
// 0x48 0xB8           0xXXXXXXXXXXXXXXXX mov rax, &reg[0]
// 0x48 0x8B (reg<<3)|0x80     0xXXXXXXXX mov rdi, [rax + XXXXXXXX]
// 0x48 0x8B (reg<<3)|0x80     0xXXXXXXXX mov rsi, [rax + XXXXXXXX]
// 0x48 0x8B (reg<<3)|0x80     0xXXXXXXXX mov rbp, [rax + XXXXXXXX]
// 0x48 0x8B (reg<<3)|0x80     0xXXXXXXXX mov rdx, [rax + XXXXXXXX]
// 0x48 0x8B (reg<<3)|0x80     0xXXXXXXXX mov rcx, [rax + XXXXXXXX]
// 0x48 0x8B (reg<<3)|0x80     0xXXXXXXXX mov rbx, [rax + XXXXXXXX]
// 0x48 0x8B (reg<<3)|0x80     0xXXXXXXXX mov rax, [rax + XXXXXXXX]
// 0xC3 ret
// total : 84 bytes

static void build_wrapper(struct precomp_instr *instr, unsigned char* pCode, struct precomp_block* block)
{
   int i;

   *pCode++ = 0x48;
   *pCode++ = 0x83;
   *pCode++ = 0xEC;
   *pCode++ = 0x08;
   
   *pCode++ = 0x48;
   *pCode++ = 0xA1;
   *((uint64_t*) pCode) = (uint64_t)(&block->code);
   pCode += 8;
   
   *pCode++ = 0x48;
   *pCode++ = 0x05;
   *((uint32_t*) pCode) = (uint32_t)instr->local_addr;
   pCode += 4;
   
   *pCode++ = 0x48;
   *pCode++ = 0x89;
   *pCode++ = 0x04;
   *pCode++ = 0x24;

   *pCode++ = 0x48;
   *pCode++ = 0xB8;
   *((uint64_t*) pCode) = (uint64_t)&reg[0];
   pCode += 8;

   for (i=7; i>=0; i--)
   {
     if (instr->reg_cache_infos.needed_registers[i])
     {
        int64_t riprel;

        *pCode++ = 0x48;
        *pCode++ = 0x8B;
        *pCode++ = 0x80 | (i << 3);
        riprel = (int64_t) ((unsigned char *) instr->reg_cache_infos.needed_registers[i] - (unsigned char *) &reg[0]);
        *((int *) pCode) = (int) riprel;
        pCode += 4;
        if (riprel >= 0x7fffffffLL || riprel < -0x80000000LL)
        {
           DebugMessage(M64MSG_ERROR, "build_wrapper error: reg[%i] offset too big for relative address from %p to %p",
                 i, (&reg[0]), instr->reg_cache_infos.needed_registers[i]);
#if !defined(_MSC_VER)
           asm(" int $3; ");
#endif
        }
     }
   }
   *pCode++ = 0xC3;
}

void build_wrappers(struct precomp_instr *instr, int start, int end, struct precomp_block* block)
{
   int i, reg;

   for (i=start; i<end; i++)
   {
      instr[i].reg_cache_infos.need_map = 0;
      for (reg=0; reg<8; reg++)
      {
         if (instr[i].reg_cache_infos.needed_registers[reg])
         {
            instr[i].reg_cache_infos.need_map = 1;
            build_wrapper(&instr[i], instr[i].reg_cache_infos.jump_wrapper, block);
            break;
         }
      }
   }
}

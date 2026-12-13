/* * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * *
 *   Mupen64plus - rjump.c                                                 *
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

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "r4300/tlb.h"

#include "assemble.h"
#include "regcache.h"
#include "interpret.h"

#include "api/debugger.h"
#include "api/m64p_types.h"
#include "api/callbacks.h"
#include "main/main.h"
#include "main/device.h"
#include "memory/memory.h"
#include "r4300/cached_interp.h"
#include "r4300/recomp.h"
#include "r4300/cp0_private.h"
#include "r4300/cp1_private.h"
#include "r4300/exception.h"
#include "ri/rdram_guard.h"
#include "r4300/interrupt.h"
#include "r4300/r4300.h"
#include "r4300/macros.h"
#include "r4300/ops.h"
#include "r4300/recomp.h"
#include "r4300/recomph.h"
#include "r4300/exception.h"

#if !defined(offsetof)
#define offsetof(TYPE,MEMBER) ((unsigned int) &((TYPE*)0)->MEMBER)
#endif

static struct precomp_instr fake_instr;

int branch_taken = 0;

/* that's where the dynarec will restart when going back from a C function */
#if defined(__x86_64__) || defined(_M_X64)
#if defined(_MSC_VER)
uint64_t *return_address;
int64_t save_rsp = 0;
int64_t save_rip = 0;
#else
static uint64_t *return_address;
static int64_t save_rsp = 0;
static int64_t save_rip = 0;
#endif
#else
#ifdef __GNUC__
# define ASM_NAME(name) __asm(name)
#else
# define ASM_NAME(name)
#endif

static int32_t save_ebp ASM_NAME("save_ebp") = 0;
static int32_t save_ebx ASM_NAME("save_ebx") = 0;
static int32_t save_esi ASM_NAME("save_esi") = 0;
static int32_t save_edi ASM_NAME("save_edi") = 0;
static int32_t save_esp ASM_NAME("save_esp") = 0;
static int32_t save_eip ASM_NAME("save_eip") = 0;
static uint32_t *return_address ASM_NAME("return_address");
#endif

/* These are constants with addresses so that FLDCW can read them.
 * They are declared 'extern' so that other files can do the same. */
const uint16_t trunc_mode = 0xF3F;
const uint16_t round_mode = 0x33F;
const uint16_t ceil_mode  = 0xB3F;
const uint16_t floor_mode = 0x73F;


void dyna_jump(void)
{
    if (stop == 1)
    {
        dyna_stop();
        return;
    }

    if (PC->reg_cache_infos.need_map)
        *return_address = (native_type)(PC->reg_cache_infos.jump_wrapper);
    else
        *return_address = (native_type)(actual->code + PC->local_addr);
}

#if defined(_M_X64) && defined(_WIN32) && defined(_MSC_VER)
#else
void dyna_start(void *code)
{
  /* save the base and stack pointers */
  /* make a call and a pop to retrieve the instruction pointer and save it too */
  /* then call the code(), which should theoretically never return.  */
  /* When dyna_stop() sets the *return_address to the saved RIP (x86_64) / EIP (x86),
   * the emulator thread will come back here. */
  /* It will jump to label 2, restore the base and stack pointers, and exit this function */
#if defined(__x86_64__)
#if defined(__GNUC__)
  asm volatile
    (" push %%rbx              \n"  /* we must push an even # of registers to keep stack 16-byte aligned */
     " push %%r12              \n"
     " push %%r13              \n"
     " push %%r14              \n"
     " push %%r15              \n"
     " push %%rbp              \n"
     " mov  %%rsp, %[save_rsp] \n"
     " lea  %[reg], %%r15      \n" /* store the base location of the r4300 registers in r15 for addressing */
     " call 1f                 \n"
     " jmp 2f                  \n"
     "1:                       \n"
     " pop  %%rax              \n"
     " mov  %%rax, %[save_rip] \n"

     " sub $0x10, %%rsp        \n"
     " and $-16, %%rsp         \n" /* ensure that stack is 16-byte aligned */
     " mov %%rsp, %%rax        \n"
     " sub $8, %%rax           \n"
     " mov %%rax, %[return_address]\n"

     " call *%%rbx             \n"
     "2:                       \n"
     " mov  %[save_rsp], %%rsp \n"
     " pop  %%rbp              \n"
     " pop  %%r15              \n"
     " pop  %%r14              \n"
     " pop  %%r13              \n"
     " pop  %%r12              \n"
     " pop  %%rbx              \n"
     : [save_rsp]"=m"(save_rsp), [save_rip]"=m"(save_rip), [return_address]"=m"(return_address)
     : "b" (code), [reg]"m"(*reg)
     : "%rax", "memory"
     );
#endif

    /* clear the registers so we don't return here a second time; that would be a bug */
    save_rsp=0;
    save_rip=0;
#else
#if defined(WIN32) && !defined(__GNUC__)
    __asm
    {
       mov save_ebp, ebp
          mov save_esp, esp
          mov save_ebx, ebx
          mov save_esi, esi
          mov save_edi, edi
          call point1
          jmp point2
          point1:
          pop eax
          mov save_eip, eax

          sub esp, 0x10
          and esp, 0xfffffff0
          mov return_address, esp
          sub return_address, 4

          mov eax, code
          call eax
          point2:
          mov ebp, save_ebp
          mov esp, save_esp
          mov ebx, save_ebx
          mov esi, save_esi
          mov edi, save_edi
    }
#elif defined(__GNUC__) && defined(__i386__)
#if defined(__PIC__)
#ifndef __GNUC_PREREQ
# if defined __GNUC__ && defined __GNUC_MINOR__
# define __GNUC_PREREQ(maj, min) \
    ((__GNUC__ << 16) + __GNUC_MINOR__ >= ((maj) << 16) + (min))
# else
#     define __GNUC_PREREQ(maj, min) 0
# endif
#endif

    /* for -fPIC (shared libraries) */
#if defined(ANDROID_X86) || __GNUC_PREREQ (4, 7)
#  define GET_PC_THUNK_STR(reg) "__x86.get_pc_thunk." #reg
#else
#  define GET_PC_THUNK_STR(reg) "__i686.get_pc_thunk." #reg
#endif
#define STORE_EBX
#define LOAD_EBX "call  " GET_PC_THUNK_STR(bx) "     \n" \
    "addl $_GLOBAL_OFFSET_TABLE_, %%ebx \n"
#else
    /* for non-PIC binaries */
#define STORE_EBX "movl %%ebx, %[save_ebx] \n"
#define LOAD_EBX  "movl %[save_ebx], %%ebx \n"
#endif

    __asm(STORE_EBX
          " movl %%ebp, %[save_ebp] \n"
          " movl %%esp, %[save_esp] \n"
          " movl %%esi, %[save_esi] \n"
          " movl %%edi, %[save_edi] \n"
          " call    1f              \n"
          " jmp     2f              \n"
          "1:                       \n"
          " popl %%eax              \n"
          " movl %%eax, %[save_eip] \n"

          " subl $16, %%esp         \n" /* save 16 bytes of padding just in case */
          " andl $-16, %%esp        \n" /* align stack on 16-byte boundary for OSX */
          " movl %%esp, %[return_address] \n"
          " subl $4, %[return_address] \n"

          " call *%[codeptr]        \n"
          "2:                       \n"
          LOAD_EBX
          " movl %[save_ebp], %%ebp \n"
          " movl %[save_esp], %%esp \n"
          " movl %[save_esi], %%esi \n"
          " movl %[save_edi], %%edi \n"
          : [save_ebp]"=m"(save_ebp), [save_esp]"=m"(save_esp), [save_ebx]"=m"(save_ebx), [save_esi]"=m"(save_esi), [save_edi]"=m"(save_edi), [save_eip]"=m"(save_eip), [return_address]"=m"(return_address)
          : [codeptr]"r"(code)
             : "eax", "ecx", "edx", "memory"
                );
#endif

    /* clear the registers so we don't return here a second time; that would be a bug */
    /* this is also necessary to prevent compiler from optimizing out the static variables */
    save_edi=0;
    save_esi=0;
    save_ebx=0;
    save_ebp=0;
    save_esp=0;
    save_eip=0;
#endif
}
#endif

void dyna_stop(void)
{
#if defined(__x86_64__) || (_M_X64)
   if (save_rip != 0)
   {
      *return_address = (native_type)save_rip;
      return;
   }
#else
   if (save_eip != 0)
   {
      *return_address = (native_type) save_eip;
      return;
   }
#endif

   DebugMessage(M64MSG_WARNING, "Instruction pointer is 0 at dyna_stop()");
}

/* M64P Pseudo instructions */

#ifdef __x86_64__
/* The common CU1-enabled path falls through. Each cold edge retains the
 * precise instruction (including inlined slots) and its return offset. */
static struct cop1_exit {
   struct precomp_instr *instruction;
   unsigned int resume;
} cop1_exits[1024];
static unsigned int cop1_exit_count;

void finish_cop1_exits(void)
{
   unsigned int i;
   for (i = 0; i < cop1_exit_count; ++i)
   {
      const unsigned int resume = cop1_exits[i].resume;
      const uint32_t distance = code_length - resume;
      memcpy(*inst_pointer + resume - 4, &distance, 4);
      mov_reg64_imm64(RAX, (uintptr_t)cop1_exits[i].instruction);
      mov_m64rel_xreg64((uint64_t *)&PC, RAX);
      mov_reg64_imm64(RAX, (uintptr_t)check_cop1_unusable);
      call_reg64(RAX);
      put8(0xe9);
      put32(resume - (code_length + 4));
   }
   cop1_exit_count = 0;
}
#endif

void gencheck_cop1_unusable(void)
{
#ifdef __x86_64__
   free_registers_move_start();

   test_m32rel_imm32((unsigned int*)&g_cp0_regs[CP0_STATUS_REG], CP0_STATUS_CU1);
   if (cop1_exit_count < sizeof(cop1_exits) / sizeof(cop1_exits[0]))
   {
      je_near_rj(0);
      cop1_exits[cop1_exit_count].instruction = dst;
      cop1_exits[cop1_exit_count++].resume = code_length;
      emitted_helper_call = 1;
      return;
   }
#else
   free_all_registers();
   simplify_access();
   test_m32_imm32((unsigned int*)&g_cp0_regs[CP0_STATUS_REG], CP0_STATUS_CU1);
#endif
   jne_rj(0);
   jump_start_rel8();

   gencallinterp((native_type)check_cop1_unusable, 0);

   jump_end_rel8();
}

static void genupdate_count(unsigned int addr)
{
#ifndef DBG
   mov_reg32_imm32(EAX, addr);
#ifdef __x86_64__
   sub_xreg32_m32rel(EAX, (unsigned int*)(&last_addr));
   shr_reg32_imm8(EAX, 2);
   mov_xreg32_m32rel(EDX, (void*)&count_per_op);
   mul_reg32(EDX);
   add_m32rel_xreg32((unsigned int*)(&g_cp0_regs[CP0_COUNT_REG]), EAX);
#else
   sub_reg32_m32(EAX, (unsigned int*)(&last_addr));
   shr_reg32_imm8(EAX, 2);
   mov_reg32_imm32(EDX, count_per_op);
   mul_reg32(EDX);
   add_m32_reg32((unsigned int*)(&g_cp0_regs[CP0_COUNT_REG]), EAX);
#endif

#else

#ifdef __x86_64__
   mov_reg64_imm64(RAX, (uint64_t) (dst+1));
   mov_m64rel_xreg64((uint64_t *)(&PC), RAX);
   mov_reg64_imm64(RAX, (uint64_t)update_count);
   call_reg64(RAX);
#else
   mov_m32_imm32((unsigned int*)(&PC), (unsigned int)(dst+1));
   mov_reg32_imm32(EAX, (unsigned int)update_count);
   call_reg32(EAX);
#endif
#endif
}

/* The block-end and jump checks take the next event once
 * (int)(Count - next_interrupt) >= 0, the signed delta the interpreters and the
 * event queue use, so an event scheduled just after Count wraps is not taken
 * early (and an overdue one just before the wrap is not taken late). */
static void gencheck_interrupt(uint64_t instr_structure)
{
#ifdef __x86_64__
   mov_xreg32_m32rel(EAX, (void*)&g_cp0_regs[CP0_COUNT_REG]);
   sub_xreg32_m32rel(EAX, (void*)(&next_interrupt));
   js_rj(0);
   jump_start_rel8();

   mov_reg64_imm64(RAX, (uint64_t) instr_structure);
   mov_m64rel_xreg64((uint64_t *)(&PC), RAX);
   mov_reg64_imm64(RAX, (uint64_t) gen_interrupt);
   call_reg64(RAX);

   jump_end_rel8();
#else
   mov_eax_memoffs32(&g_cp0_regs[CP0_COUNT_REG]);
   sub_reg32_m32(EAX, &next_interrupt);
   js_rj(17);
   mov_m32_imm32((unsigned int*)(&PC), instr_structure); // 10
   mov_reg32_imm32(EAX, (unsigned int)gen_interrupt); // 5
   call_reg32(EAX); // 2
#endif
}

static void gencheck_interrupt_out(unsigned int addr)
{
#ifdef __x86_64__
   mov_xreg32_m32rel(EAX, (void*)&g_cp0_regs[CP0_COUNT_REG]);
   sub_xreg32_m32rel(EAX, (void*)(&next_interrupt));
   js_rj(0);
   jump_start_rel8();

   mov_m32rel_imm32((unsigned int*)(&fake_instr.addr), addr);
   mov_reg64_imm64(RAX, (uint64_t) (&fake_instr));
   mov_m64rel_xreg64((uint64_t *)(&PC), RAX);
   mov_reg64_imm64(RAX, (uint64_t) gen_interrupt);
   call_reg64(RAX);

   jump_end_rel8();
#else
   mov_eax_memoffs32(&g_cp0_regs[CP0_COUNT_REG]);
   sub_reg32_m32(EAX, &next_interrupt);
   js_rj(27);
   mov_m32_imm32((unsigned int*)(&fake_instr.addr), addr);
   mov_m32_imm32((unsigned int*)(&PC), (unsigned int)(&fake_instr));
   mov_reg32_imm32(EAX, (unsigned int)gen_interrupt);
   call_reg32(EAX);
#endif
}

void genmfc0(void)
{
   gencallinterp((native_type)cached_interpreter_table.MFC0, 0);
}

void genscd(void)
{
   gencallinterp((native_type)cached_interpreter_table.SCD, 0);
}

void genlld(void)
{
   gencallinterp((native_type)cached_interpreter_table.LLD, 0);
}

void gendmfc0(void)
{
   gencallinterp((native_type)cached_interpreter_table.DMFC0, 0);
}

void genmtc0(void)
{
   gencallinterp((native_type)cached_interpreter_table.MTC0, 0);
}

void genmfc1(void)
{
#ifdef INTERPRET_MFC1
   gencallinterp((native_type)cached_interpreter_table.MFC1, 0);
#else
   gencheck_cop1_unusable();
#ifdef __x86_64__
   mov_xreg64_m64rel(RAX, (uint64_t*)(&reg_cop1_simple[dst->f.r.nrd]));
   mov_reg32_preg64(EBX, RAX);
   mov_m32rel_xreg32((uint32_t*)dst->f.r.rt, EBX);
   sar_reg32_imm8(EBX, 31);
   mov_m32rel_xreg32(((uint32_t*)dst->f.r.rt)+1, EBX);
#else
   mov_eax_memoffs32((unsigned int*)(&reg_cop1_simple[dst->f.r.nrd]));
   mov_reg32_preg32(EBX, EAX);
   mov_m32_reg32((unsigned int*)dst->f.r.rt, EBX);
   sar_reg32_imm8(EBX, 31);
   mov_m32_reg32(((unsigned int*)dst->f.r.rt)+1, EBX);
#endif
#endif
}

void gendmfc1(void)
{
#ifdef INTERPRET_DMFC1
   gencallinterp((native_type)cached_interpreter_table.DMFC1, 0);
#else
   gencheck_cop1_unusable();
#ifdef __x86_64__
   mov_xreg64_m64rel(RAX, (uint64_t *) (&reg_cop1_double[dst->f.r.nrd]));
   mov_reg32_preg64(EBX, RAX);
   mov_reg32_preg64pimm32(ECX, RAX, 4);
   mov_m32rel_xreg32((unsigned int*)dst->f.r.rt, EBX);
   mov_m32rel_xreg32(((unsigned int*)dst->f.r.rt)+1, ECX);
#else
   mov_eax_memoffs32((unsigned int*)(&reg_cop1_double[dst->f.r.nrd]));
   mov_reg32_preg32(EBX, EAX);
   mov_reg32_preg32pimm32(ECX, EAX, 4);
   mov_m32_reg32((unsigned int*)dst->f.r.rt, EBX);
   mov_m32_reg32(((unsigned int*)dst->f.r.rt)+1, ECX);
#endif
#endif
}

void gencfc1(void)
{
#ifdef INTERPRET_CFC1
   gencallinterp((native_type)cached_interpreter_table.CFC1, 0);
#else
   gencheck_cop1_unusable();
#ifdef __x86_64__
   if(dst->f.r.nrd == 31)
      mov_xreg32_m32rel(EAX, (unsigned int*)&FCR31);
   else
      mov_xreg32_m32rel(EAX, (unsigned int*)&FCR0);
   mov_m32rel_xreg32((unsigned int*)dst->f.r.rt, EAX);
   sar_reg32_imm8(EAX, 31);
   mov_m32rel_xreg32(((unsigned int*)dst->f.r.rt)+1, EAX);
#else
   if(dst->f.r.nrd == 31)
      mov_eax_memoffs32((unsigned int*)&FCR31);
   else
      mov_eax_memoffs32((unsigned int*)&FCR0);
   mov_memoffs32_eax((unsigned int*)dst->f.r.rt);
   sar_reg32_imm8(EAX, 31);
   mov_memoffs32_eax(((unsigned int*)dst->f.r.rt)+1);
#endif
#endif
}

void genmtc1(void)
{
#ifdef INTERPRET_MTC1
   gencallinterp((native_type)cached_interpreter_table.MTC1, 0);
#else
   gencheck_cop1_unusable();
#ifdef __x86_64__
   mov_xreg32_m32rel(EAX, (unsigned int*)dst->f.r.rt);
   mov_xreg64_m64rel(RBX, (uint64_t *)(&reg_cop1_simple[dst->f.r.nrd]));
   mov_preg64_reg32(RBX, EAX);
#else
   mov_eax_memoffs32((unsigned int*)dst->f.r.rt);
   mov_reg32_m32(EBX, (unsigned int*)(&reg_cop1_simple[dst->f.r.nrd]));
   mov_preg32_reg32(EBX, EAX);
#endif
#endif
}

void gendmtc1(void)
{
#ifdef INTERPRET_DMTC1
   gencallinterp((native_type)cached_interpreter_table.DMTC1, 0);
#else
   gencheck_cop1_unusable();
#ifdef __x86_64__
   mov_xreg32_m32rel(EAX, (unsigned int*)dst->f.r.rt);
   mov_xreg32_m32rel(EBX, ((unsigned int*)dst->f.r.rt)+1);
   mov_xreg64_m64rel(RDX, (uint64_t *)(&reg_cop1_double[dst->f.r.nrd]));
   mov_preg64_reg32(RDX, EAX);
   mov_preg64pimm32_reg32(RDX, 4, EBX);
#else
   mov_eax_memoffs32((unsigned int*)dst->f.r.rt);
   mov_reg32_m32(EBX, ((unsigned int*)dst->f.r.rt)+1);
   mov_reg32_m32(EDX, (unsigned int*)(&reg_cop1_double[dst->f.r.nrd]));
   mov_preg32_reg32(EDX, EAX);
   mov_preg32pimm32_reg32(EDX, 4, EBX);
#endif
#endif
}

/* CTC1 runs the shared instruction (FCSR mask and the exceptions a write can
 * raise), then loads the x87 control word for the native FPU code with the
 * rounding mode it set. CTC1 is rare. */
void genctc1(void)
{
   gencallinterp((native_type)cached_interpreter_table.CTC1, 0);
#ifdef __x86_64__
   fldcw_m16rel((uint16_t*)&rounding_mode);
#else
   fldcw_m16((uint16_t*)&rounding_mode);
#endif
}

static void genbeq_test(void)
{
   int rs_64bit = is64((unsigned int *)dst->f.i.rs);
   int rt_64bit = is64((unsigned int *)dst->f.i.rt);

   if (rs_64bit == 0 && rt_64bit == 0)
   {
#ifdef __x86_64__
      int rs = allocate_register_32((unsigned int *)dst->f.i.rs);
      int rt = allocate_register_32((unsigned int *)dst->f.i.rt);

      cmp_reg32_reg32(rs, rt);
      sete_m8rel((unsigned char *) &branch_taken);
#else
      int rs = allocate_register((unsigned int *)dst->f.i.rs);
      int rt = allocate_register((unsigned int *)dst->f.i.rt);

      cmp_reg32_reg32(rs, rt);
      jne_rj(12);
      mov_m32_imm32((unsigned int *)(&branch_taken), 1); // 10
      jmp_imm_short(10); // 2
      mov_m32_imm32((unsigned int *)(&branch_taken), 0); // 10
#endif
   }
   else if (rs_64bit == -1)
   {
#ifdef __x86_64__
      int rt = allocate_register_64((uint64_t *)dst->f.i.rt);

      cmp_xreg64_m64rel(rt, (uint64_t *) dst->f.i.rs);
      sete_m8rel((unsigned char *) &branch_taken);
#else
      int rt1 = allocate_64_register1((unsigned int *)dst->f.i.rt);
      int rt2 = allocate_64_register2((unsigned int *)dst->f.i.rt);

      cmp_reg32_m32(rt1, (unsigned int *)dst->f.i.rs);
      jne_rj(20);
      cmp_reg32_m32(rt2, ((unsigned int *)dst->f.i.rs)+1); // 6
      jne_rj(12); // 2
      mov_m32_imm32((unsigned int *)(&branch_taken), 1); // 10
      jmp_imm_short(10); // 2
      mov_m32_imm32((unsigned int *)(&branch_taken), 0); // 10
#endif
   }
   else if (rt_64bit == -1)
   {
#ifdef __x86_64__
      int rs = allocate_register_64((uint64_t *)dst->f.i.rs);

      cmp_xreg64_m64rel(rs, (uint64_t *)dst->f.i.rt);
      sete_m8rel((unsigned char *) &branch_taken);
#else
      int rs1 = allocate_64_register1((unsigned int *)dst->f.i.rs);
      int rs2 = allocate_64_register2((unsigned int *)dst->f.i.rs);

      cmp_reg32_m32(rs1, (unsigned int *)dst->f.i.rt);
      jne_rj(20);
      cmp_reg32_m32(rs2, ((unsigned int *)dst->f.i.rt)+1); // 6
      jne_rj(12); // 2
      mov_m32_imm32((unsigned int *)(&branch_taken), 1); // 10
      jmp_imm_short(10); // 2
      mov_m32_imm32((unsigned int *)(&branch_taken), 0); // 10
#endif
   }
   else
   {
#ifdef __x86_64__
      int rs = allocate_register_64((uint64_t *)dst->f.i.rs);
      int rt = allocate_register_64((uint64_t *)dst->f.i.rt);
      cmp_reg64_reg64(rs, rt);
      sete_m8rel((unsigned char *) &branch_taken);
#else
      int rs1, rs2, rt1, rt2;
      if (!rs_64bit)
      {
         rt1 = allocate_64_register1((unsigned int *)dst->f.i.rt);
         rt2 = allocate_64_register2((unsigned int *)dst->f.i.rt);
         rs1 = allocate_64_register1((unsigned int *)dst->f.i.rs);
         rs2 = allocate_64_register2((unsigned int *)dst->f.i.rs);
      }
      else
      {
         rs1 = allocate_64_register1((unsigned int *)dst->f.i.rs);
         rs2 = allocate_64_register2((unsigned int *)dst->f.i.rs);
         rt1 = allocate_64_register1((unsigned int *)dst->f.i.rt);
         rt2 = allocate_64_register2((unsigned int *)dst->f.i.rt);
      }
      cmp_reg32_reg32(rs1, rt1);
      jne_rj(16);
      cmp_reg32_reg32(rs2, rt2); // 2
      jne_rj(12); // 2
      mov_m32_imm32((unsigned int *)(&branch_taken), 1); // 10
      jmp_imm_short(10); // 2
      mov_m32_imm32((unsigned int *)(&branch_taken), 0); // 10
#endif
   }
}

static void genbne_test(void)
{
   int rs_64bit = is64((unsigned int *)dst->f.i.rs);
   int rt_64bit = is64((unsigned int *)dst->f.i.rt);

#ifdef __x86_64__
   if (rs_64bit == 0 && rt_64bit == 0)
   {
      int rs = allocate_register_32((unsigned int *)dst->f.i.rs);
      int rt = allocate_register_32((unsigned int *)dst->f.i.rt);

      cmp_reg32_reg32(rs, rt);
      setne_m8rel((unsigned char *) &branch_taken);
   }
   else if (rs_64bit == -1)
   {
      int rt = allocate_register_64((uint64_t *) dst->f.i.rt);

      cmp_xreg64_m64rel(rt, (uint64_t *)dst->f.i.rs);
      setne_m8rel((unsigned char *) &branch_taken);
   }
   else if (rt_64bit == -1)
   {
      int rs = allocate_register_64((uint64_t *) dst->f.i.rs);

      cmp_xreg64_m64rel(rs, (uint64_t *)dst->f.i.rt);
      setne_m8rel((unsigned char *) &branch_taken);
   }
   else
   {
      int rs = allocate_register_64((uint64_t *)dst->f.i.rs);
      int rt = allocate_register_64((uint64_t *)dst->f.i.rt);

      cmp_reg64_reg64(rs, rt);
      setne_m8rel((unsigned char *) &branch_taken);
   }
#else
   if (!rs_64bit && !rt_64bit)
   {
      int rs = allocate_register((unsigned int *)dst->f.i.rs);
      int rt = allocate_register((unsigned int *)dst->f.i.rt);

      cmp_reg32_reg32(rs, rt);
      je_rj(12);
      mov_m32_imm32((unsigned int *)(&branch_taken), 1); // 10
      jmp_imm_short(10); // 2
      mov_m32_imm32((unsigned int *)(&branch_taken), 0); // 10
   }
   else if (rs_64bit == -1)
   {
      int rt1 = allocate_64_register1((unsigned int *)dst->f.i.rt);
      int rt2 = allocate_64_register2((unsigned int *)dst->f.i.rt);

      cmp_reg32_m32(rt1, (unsigned int *)dst->f.i.rs);
      jne_rj(20);
      cmp_reg32_m32(rt2, ((unsigned int *)dst->f.i.rs)+1); // 6
      jne_rj(12); // 2
      mov_m32_imm32((unsigned int *)(&branch_taken), 0); // 10
      jmp_imm_short(10); // 2
      mov_m32_imm32((unsigned int *)(&branch_taken), 1); // 10
   }
   else if (rt_64bit == -1)
   {
      int rs1 = allocate_64_register1((unsigned int *)dst->f.i.rs);
      int rs2 = allocate_64_register2((unsigned int *)dst->f.i.rs);

      cmp_reg32_m32(rs1, (unsigned int *)dst->f.i.rt);
      jne_rj(20);
      cmp_reg32_m32(rs2, ((unsigned int *)dst->f.i.rt)+1); // 6
      jne_rj(12); // 2
      mov_m32_imm32((unsigned int *)(&branch_taken), 0); // 10
      jmp_imm_short(10); // 2
      mov_m32_imm32((unsigned int *)(&branch_taken), 1); // 10
   }
   else
   {
      int rs1, rs2, rt1, rt2;
      if (!rs_64bit)
      {
         rt1 = allocate_64_register1((unsigned int *)dst->f.i.rt);
         rt2 = allocate_64_register2((unsigned int *)dst->f.i.rt);
         rs1 = allocate_64_register1((unsigned int *)dst->f.i.rs);
         rs2 = allocate_64_register2((unsigned int *)dst->f.i.rs);
      }
      else
      {
         rs1 = allocate_64_register1((unsigned int *)dst->f.i.rs);
         rs2 = allocate_64_register2((unsigned int *)dst->f.i.rs);
         rt1 = allocate_64_register1((unsigned int *)dst->f.i.rt);
         rt2 = allocate_64_register2((unsigned int *)dst->f.i.rt);
      }
      cmp_reg32_reg32(rs1, rt1);
      jne_rj(16);
      cmp_reg32_reg32(rs2, rt2); // 2
      jne_rj(12); // 2
      mov_m32_imm32((unsigned int *)(&branch_taken), 0); // 10
      jmp_imm_short(10); // 2
      mov_m32_imm32((unsigned int *)(&branch_taken), 1); // 10
   }
#endif
}

static void genblez_test(void)
{
   int rs_64bit = is64((unsigned int *)dst->f.i.rs);

#ifdef __x86_64__
   if (rs_64bit == 0)
   {
      int rs = allocate_register_32((unsigned int *)dst->f.i.rs);

      cmp_reg32_imm32(rs, 0);
      setle_m8rel((unsigned char *) &branch_taken);
   }
   else
   {
      int rs = allocate_register_64((uint64_t *)dst->f.i.rs);

      cmp_reg64_imm8(rs, 0);
      setle_m8rel((unsigned char *) &branch_taken);
   }
#else
   if (!rs_64bit)
   {
      int rs = allocate_register((unsigned int *)dst->f.i.rs);

      cmp_reg32_imm32(rs, 0);
      jg_rj(12);
      mov_m32_imm32((unsigned int *)(&branch_taken), 1); // 10
      jmp_imm_short(10); // 2
      mov_m32_imm32((unsigned int *)(&branch_taken), 0); // 10
   }
   else if (rs_64bit == -1)
   {
      cmp_m32_imm32(((unsigned int *)dst->f.i.rs)+1, 0);
      jg_rj(14);
      jne_rj(24); // 2
      cmp_m32_imm32((unsigned int *)dst->f.i.rs, 0); // 10
      je_rj(12); // 2
      mov_m32_imm32((unsigned int *)(&branch_taken), 0); // 10
      jmp_imm_short(10); // 2
      mov_m32_imm32((unsigned int *)(&branch_taken), 1); // 10
   }
   else
   {
      int rs1 = allocate_64_register1((unsigned int *)dst->f.i.rs);
      int rs2 = allocate_64_register2((unsigned int *)dst->f.i.rs);

      cmp_reg32_imm32(rs2, 0);
      jg_rj(10);
      jne_rj(20); // 2
      cmp_reg32_imm32(rs1, 0); // 6
      je_rj(12); // 2
      mov_m32_imm32((unsigned int *)(&branch_taken), 0); // 10
      jmp_imm_short(10); // 2
      mov_m32_imm32((unsigned int *)(&branch_taken), 1); // 10
   }
#endif
}

static void genbgtz_test(void)
{
   int rs_64bit = is64((unsigned int *)dst->f.i.rs);
#ifdef __x86_64__
   if (rs_64bit == 0)
   {
      int rs = allocate_register_32((unsigned int *)dst->f.i.rs);

      cmp_reg32_imm32(rs, 0);
      setg_m8rel((unsigned char *) &branch_taken);
   }
   else
   {
      int rs = allocate_register_64((uint64_t *)dst->f.i.rs);

      cmp_reg64_imm8(rs, 0);
      setg_m8rel((unsigned char *) &branch_taken);
   }
#else
   if (!rs_64bit)
   {
      int rs = allocate_register((unsigned int *)dst->f.i.rs);

      cmp_reg32_imm32(rs, 0);
      jle_rj(12);
      mov_m32_imm32((unsigned int *)(&branch_taken), 1); // 10
      jmp_imm_short(10); // 2
      mov_m32_imm32((unsigned int *)(&branch_taken), 0); // 10
   }
   else if (rs_64bit == -1)
   {
      cmp_m32_imm32(((unsigned int *)dst->f.i.rs)+1, 0);
      jl_rj(14);
      jne_rj(24); // 2
      cmp_m32_imm32((unsigned int *)dst->f.i.rs, 0); // 10
      jne_rj(12); // 2
      mov_m32_imm32((unsigned int *)(&branch_taken), 0); // 10
      jmp_imm_short(10); // 2
      mov_m32_imm32((unsigned int *)(&branch_taken), 1); // 10
   }
   else
   {
      int rs1 = allocate_64_register1((unsigned int *)dst->f.i.rs);
      int rs2 = allocate_64_register2((unsigned int *)dst->f.i.rs);

      cmp_reg32_imm32(rs2, 0);
      jl_rj(10);
      jne_rj(20); // 2
      cmp_reg32_imm32(rs1, 0); // 6
      jne_rj(12); // 2
      mov_m32_imm32((unsigned int *)(&branch_taken), 0); // 10
      jmp_imm_short(10); // 2
      mov_m32_imm32((unsigned int *)(&branch_taken), 1); // 10
   }
#endif
}

#ifdef __x86_64__
/* R15 is the GPR base. Static RAM and TLB tables within displacement
 * range need only one memory compare on the ordinary fetch path. */
static int near_register_file(const void *address)
{
   int64_t distance = (int64_t)(uintptr_t)address - (int64_t)(uintptr_t)reg;
   return distance >= INT32_MIN && distance <= INT32_MAX;
}

static void ld_register_alloc(int *pGpr1, int *pGpr2, int *pBase1, int *pBase2)
{
   int gpr1, gpr2, base1, base2 = 0;

   if (dst->f.i.rs == dst->f.i.rt)
   {
      allocate_register_32((unsigned int*)dst->f.r.rs);          // tell regcache we need to read RS register here
      gpr1 = allocate_register_32_w((unsigned int*)dst->f.r.rt); // tell regcache we will modify RT register during this instruction
      gpr2 = lock_register(lru_register());                      // free and lock least recently used register for usage here
      add_reg32_imm32(gpr1, (int)dst->f.i.immediate);
      mov_reg32_reg32(gpr2, gpr1);
   }
   else
   {
      gpr2 = allocate_register_32((unsigned int*)dst->f.r.rs);   // tell regcache we need to read RS register here
      gpr1 = allocate_register_32_w((unsigned int*)dst->f.r.rt); // tell regcache we will modify RT register during this instruction
      free_register(gpr2);                                       // write out gpr2 if dirty because I'm going to trash it right now
      add_reg32_imm32(gpr2, (int)dst->f.i.immediate);
      mov_reg32_reg32(gpr1, gpr2);
      lock_register(gpr2);                                       // lock the freed gpr2 it so it doesn't get returned in the lru query
   }
   base1 = lock_register(lru_base_register());                  // get another lru register
   if (!g_dev.r4300.recomp.fast_memory)
   {
      base2 = lock_register(lru_base_register());                // and another one if necessary
      unlock_register(base2);
   }
   unlock_register(base1);                                      // unlock the locked registers (they are 
   unlock_register(gpr2);
   set_register_state(gpr1, NULL, 0, 0);                        // clear gpr1 state because it hasn't been written yet -
   // we don't want it to be pushed/popped around read_rdramX call
   *pGpr1 = gpr1;
   *pGpr2 = gpr2;
   *pBase1 = base1;
   *pBase2 = base2;
}
#endif


/* Patches the rel8 displacement of the short jump that ends at
 * `after_jump` so it lands at the current emission point. */
static void patch_jump8(unsigned int after_jump)
{
   unsigned int distance = code_length - after_jump;
   if (distance > 127)
      DebugMessage(M64MSG_ERROR, "8-bit relative jump too long at %x", after_jump);
   (*inst_pointer)[after_jump - 1] = (unsigned char)distance;
}

/* Calls the interpreter's instruction `op` for the instruction being
 * compiled from inside native code whose registers are already written back
 * (free_registers_move_start), as the slow path of a native fast path. Used
 * by inline loads and stores, whose interpreter instruction repeats the access
 * with all its checks (alignment, address range, TLB, device handlers) and
 * raises any exception: misaligned addresses never pass their fast-path test
 * (see the access masks), so the aligned RDRAM fast path needs no instruction
 * of its own for them. */
static void gencall_interp_flushed(int scratch, native_type op)
{
   mov_reg64_imm64(scratch, (uint64_t) dst);
   mov_m64rel_xreg64((uint64_t *)(&PC), scratch);
   mov_reg64_imm64(scratch, (uint64_t) op);
   call_reg64(scratch);
}

/* DYNAREC_CHECK_BASE_SIGN_EXTENSION (build-time, off by default): with
 * 32-bit addressing an address whose bits 63:32 are not the sign extension of
 * bit 31 raises an address error (data_address_error). The inline RDRAM fast
 * path forms the address from the base register's low word only; the switch
 * adds a check that the base's upper word is all ones, sending anything else
 * to the slow path, where the shared instruction decides. Within the fast
 * path's range (kseg0/kseg1) no carry reaches bit 32, so the base's upper
 * word alone decides. Off, a non-sign-extended base pointing into RDRAM
 * through kseg0/kseg1 is accepted without an exception, on this engine only.
 * Emits cmp dword [base + 4], -1; jne (13 bytes); returns the jne's end. */
#ifdef DYNAREC_CHECK_BASE_SIGN_EXTENSION
static unsigned int genbase_sign_check(unsigned int *base_low)
{
   cmp_m32rel_imm32(base_low + 1, 0xFFFFFFFF);
   jne_rj(0);
   return code_length;
}
#endif

/* Page index of the last store that hit decoded code, for code_store_hit. */
static uint32_t code_store_page;

static void dynarec_code_store_hit(void)
{
   code_store_hit(code_store_page);
}

/* Emitted after every inline store, with the store's address in EAX (the
 * virtual address on the RDRAM fast path, the translated one after a handler).
 * When the stored word has been decoded, its page becomes invalid and
 * code_store_hit runs with PC at the next instruction; it leaves the running
 * block when the word belongs to it. Registers are already flushed. */
static void gencheck_code_store(void)
{
   unsigned int not_code_page, not_compiled;
#ifdef __x86_64__
   mov_reg64_imm64(RSI, (uint64_t) invalid_code);
   mov_reg32_reg32(EBX, EAX);
   shr_reg32_imm8(EBX, 12);
   cmp_preg64preg64_imm8(RBX, RSI, 0);
   jne_rj(0);
   not_code_page = code_length;

   mov_reg64_imm64(RDI, (uint64_t) blocks);
   mov_reg32_reg32(ECX, EBX);
   mov_reg64_preg64x8preg64(RBX, RBX, RDI);
   mov_reg64_preg64pimm32(RBX, RBX, (int) offsetof(struct precomp_block, block));
   mov_reg64_imm64(RDI, (uint64_t) cached_interpreter_table.NOTCOMPILED);
   and_eax_imm32(0xFFF);
   shr_reg32_imm8(EAX, 2);
   mov_reg32_imm32(EDX, sizeof(struct precomp_instr));
   mul_reg32(EDX);
   mov_reg64_preg64preg64pimm32(RAX, RAX, RBX, (int) offsetof(struct precomp_instr, ops));
   cmp_reg64_reg64(RAX, RDI);
   je_rj(0);
   not_compiled = code_length;

   mov_preg64preg64_imm8(RCX, RSI, 1);
   mov_m32rel_xreg32(&code_store_page, ECX);
   mov_reg64_imm64(RAX, (uint64_t) (dst+1));
   mov_m64rel_xreg64((uint64_t *)(&PC), RAX);
   mov_reg64_imm64(RAX, (uint64_t) dynarec_code_store_hit);
   call_reg64(RAX);
#else
   mov_reg32_reg32(EBX, EAX);
   shr_reg32_imm8(EBX, 12);
   cmp_preg32pimm32_imm8(EBX, (unsigned int)invalid_code, 0);
   jne_rj(0);
   not_code_page = code_length;

   mov_reg32_reg32(ECX, EBX);
   shl_reg32_imm8(EBX, 2);
   mov_reg32_preg32pimm32(EBX, EBX, (unsigned int)blocks);
   mov_reg32_preg32pimm32(EBX, EBX, (int)&actual->block - (int)actual);
   and_eax_imm32(0xFFF);
   shr_reg32_imm8(EAX, 2);
   mov_reg32_imm32(EDX, sizeof(struct precomp_instr));
   mul_reg32(EDX);
   mov_reg32_preg32preg32pimm32(EAX, EAX, EBX, (int)&dst->ops - (int)dst);
   cmp_reg32_imm32(EAX, (unsigned int)cached_interpreter_table.NOTCOMPILED);
   je_rj(0);
   not_compiled = code_length;

   mov_preg32pimm32_imm8(ECX, (unsigned int)invalid_code, 1);
   mov_m32_reg32(&code_store_page, ECX);
   mov_m32_imm32((unsigned int*)(&PC), (unsigned int)(dst+1));
   mov_reg32_imm32(EAX, (unsigned int)dynarec_code_store_hit);
   call_reg32(EAX);
#endif
   patch_jump8(not_compiled);
   patch_jump8(not_code_page);
}

/* RDRAM test before an inline access, with the guest address in EAX and EBX.
 * ZF selects the inline access: a kseg0/kseg1 RDRAM address while `tag`
 * shows nothing relevant marked by the RDP access guard (one compare, the
 * same cost as the plain test against 0x80000000), or such an address in a
 * 4 KiB page whose byte in `pages` is zero. Otherwise the access calls the
 * bank handler, which the guard has routed through its check
 * (ri/rdram_guard.h). Stores pass the any-mark tag and pages, loads the
 * output ones. The caller's hand-counted jumps start after this sequence.
 * On x86-64 a store also passes `mask`, the MI repeat mode gate
 * (mi_repeat_mode_changed): the address is masked with it in place of the
 * immediate, so while repeat mode is set a kseg1 store matches neither the
 * tag nor 0x80000000 and reaches the handlers. Loads, and the 32-bit x86
 * build, pass NULL and keep the immediate mask.
 * Clobbers EAX and, on x86-64, RDI; every register is free here. */
static void gencheck_rdram_access(const uint32_t *tag, const uint8_t *pages, uint32_t align,
                                  const uint32_t *mask)
{
   unsigned int unguarded, not_rdram;

#ifdef __x86_64__
   if (mask)
      and_xreg32_m32rel(EAX, (unsigned int *)mask);
   else
#endif
      and_eax_imm32(RDRAM_GUARD_SEGMENT_MASK | align);
#ifdef __x86_64__
   cmp_xreg32_m32rel(EAX, (unsigned int *)tag);
#else
   cmp_reg32_m32(EAX, (unsigned int *)tag);
#endif
   je_rj(0);
   unguarded = code_length;

   cmp_eax_imm32(0x80000000);
   jne_rj(0);
   not_rdram = code_length;

   mov_reg32_reg32(EAX, EBX);
   shr_reg32_imm8(EAX, RDRAM_GUARD_PAGE_SHIFT);
   and_eax_imm32(RDRAM_GUARD_PAGES - 1);
#ifdef __x86_64__
   mov_reg64_imm64(RDI, (uint64_t) pages);
   cmp_preg64preg64_imm8(RAX, RDI, 0);
#else
   cmp_preg32pimm32_imm8(EAX, (unsigned int) pages, 0);
#endif
   patch_jump8(not_rdram);
   patch_jump8(unguarded);
}

static void gencheck_rdram_store(uint32_t align)
{
   /* rdram_store_mask is indexed by log2 of the access size; align is size - 1. */
   const unsigned int size = align == 0 ? 0 : align == 1 ? 1 : align == 3 ? 2 : 3;
#ifdef __x86_64__
   gencheck_rdram_access(&rdram_guard_fast_tag, rdram_guard_page, align,
                         &g_dev.r4300.recomp.rdram_store_mask[size]);
#else
   (void)size;
   gencheck_rdram_access(&rdram_guard_fast_tag, rdram_guard_page, align, NULL);
#endif
}

static void gencheck_rdram_load(uint32_t align)
{
   gencheck_rdram_access(&rdram_guard_read_tag, rdram_guard_read_page, align, NULL);
}

#ifdef __x86_64__
/* The same test for the x86-64 LB/LH/LW/LBU/LHU/LWU forms, which keep the
 * address in allocated registers: gpr1 (scratch, address copy), gpr2 (the
 * address, preserved) and base1 (the read table, restored before the jump
 * that follows). ZF selects the inline load. Registers are 0-7 and base1 is
 * never RSP or RBP (lru_base_register), so the SIB form below is valid. */
static void gencheck_rdram_load_reg(int gpr1, int gpr2, int base1, void (**table)(void), uint32_t align)
{
   unsigned int unguarded, not_rdram;

   and_reg32_imm32(gpr1, RDRAM_GUARD_SEGMENT_MASK | align);
   cmp_xreg32_m32rel(gpr1, (unsigned int *)&rdram_guard_read_tag);
   je_rj(0);
   unguarded = code_length;

   cmp_reg32_imm32(gpr1, 0x80000000);
   jne_rj(0);
   not_rdram = code_length;

   mov_reg32_reg32(gpr1, gpr2);
   shr_reg32_imm8(gpr1, RDRAM_GUARD_PAGE_SHIFT);
   and_reg32_imm32(gpr1, RDRAM_GUARD_PAGES - 1);
   mov_reg64_imm64(base1, (uint64_t) rdram_guard_read_page);
   cmp_preg64preg64_imm8(gpr1, base1, 0);
   mov_reg64_imm64(base1, (uint64_t) table); /* MOV leaves the flags */
   patch_jump8(not_rdram);
   patch_jump8(unguarded);
}
#endif

/* SD and SDC1 write two words: check the second as well. The first check
 * clobbers EAX, so the address goes through code_store_address. */
static uint32_t code_store_address;

static void gencheck_code_store_dword(void)
{
#ifdef __x86_64__
   mov_m32rel_xreg32(&code_store_address, EAX);
   gencheck_code_store();
   mov_xreg32_m32rel(EAX, &code_store_address);
#else
   mov_m32_reg32(&code_store_address, EAX);
   gencheck_code_store();
   mov_eax_memoffs32(&code_store_address);
#endif
   add_eax_imm32(4);
   gencheck_code_store();
}

/* Called by code_store_hit when a store in the delay slot of a native branch
 * changed the running block. PC is the instruction after the slot. The
 * branch's native code would go on into stale code, so do here what it does
 * after its slot (Count to the end of the slot, delay_slot cleared) and take
 * it through jump_to like the cached interpreter's _OUT forms. The stored
 * call frame is the store's, so the redirect replaces the rest of the slot
 * and the branch; nothing is emitted on the normal path. */
void dynarec_finish_branch_after_code_store(void)
{
   const struct precomp_instr *branch = PC - 2;
   uint32_t target;

   g_cp0_regs[CP0_COUNT_REG] += ((branch->addr + 8 - last_addr) >> 2) * count_per_op;
   g_dev.r4300.delay_slot = 0;

   if (branch->ops == current_instruction_table.J
         || branch->ops == current_instruction_table.J_OUT
         || branch->ops == current_instruction_table.J_IDLE
         || branch->ops == current_instruction_table.JAL
         || branch->ops == current_instruction_table.JAL_OUT
         || branch->ops == current_instruction_table.JAL_IDLE)
      target = (branch->f.j.inst_index << 2) | ((branch->addr + 4) & 0xF0000000);
   else if (branch->ops == current_instruction_table.JR
         || branch->ops == current_instruction_table.JALR)
      target = (uint32_t)local_rs;
   else
      target = branch_taken
         ? branch->addr + 4 + ((uint32_t)(int32_t)branch->f.i.immediate << 2)
         : branch->addr + 8;

   last_addr = target;
   if ((int32_t)(g_cp0_regs[CP0_COUNT_REG] - next_interrupt) >= 0)
   {
      fake_instr.addr = target;
      PC = &fake_instr;
      gen_interrupt();
      if (PC != &fake_instr)
         return; /* The interrupt, reset or state load redirected execution. */
   }
   jump_to(target);
}

/* global functions */

#ifdef __x86_64__
int emitted_helper_call;

static void compare_fetch_word(const uint32_t *address)
{
   if (near_register_file(address))
   {
      if (*address == (uint32_t)(int32_t)(int8_t)*address)
      {
         put8(0x41); put8(0x83); put8(0xbf); /* CMP dword [R15+disp32], imm8 */
         put32(rel_r15_offset((void *)address, "fetch word"));
         put8((uint8_t)*address);
      }
      else
         cmp_m32rel_imm32((uint32_t *)address, *address);
   }
   else
   {
      put8(0x49); put8(0xba); put64((uintptr_t)address); /* MOV R10, address */
      put8(0x41); put8(0x81); put8(0x3a); /* CMP dword ptr [R10], imm32 */
      put32(*address);
   }
}

/* Device writes can bypass the CPU store checks. A stale native entry must
 * leave before executing its opcode or its inlined delay slot. An outlined exit
 * materializes the lexical register cache only when a comparison fails. */
void gencheck_fetch(const uint32_t *source, int with_slot)
{
   unsigned int stub = ((dst->addr & 0xfff) >> 2) * dst_block->stub_size;
   if ((dst->reg_cache_infos.native_entry || emitted_helper_call) &&
       (dst->addr & 0xc0000000u) != 0x80000000u)
   {
      uint32_t *mapping = &tlb_LUT_r[dst->addr >> 12];
      compare_fetch_word(mapping);
      gen_fetch_miss_jump(stub);
   }
   emitted_helper_call = 0;
   if (with_slot)
   {
      uint64_t pair;
      memcpy(&pair, source, sizeof(pair));
      /* A branch with a NOP slot usually fits a sign-extended imm32.
       * Still compare all eight bytes in a single memory access. */
      if (near_register_file(source) && pair == (uint64_t)(int64_t)(int32_t)pair)
      {
         put8(0x49); put8(0x81); put8(0xbf); /* CMP qword [R15+disp32], imm32 */
         put32(rel_r15_offset((void *)source, "fetch pair"));
         put32((uint32_t)pair);
         gen_fetch_miss_jump(stub);
         return;
      }
      put8(0x49); put8(0xbb); put64(pair); /* MOV R11, pair */
      if (near_register_file(source))
      {
         put8(0x4d); put8(0x3b); put8(0x9f); /* CMP R11, [R15+disp32] */
         put32(rel_r15_offset((void *)source, "fetch pair"));
      }
      else
      {
         put8(0x49); put8(0xba); put64((uintptr_t)source);
         put8(0x4d); put8(0x3b); put8(0x1a); /* CMP R11, [R10] */
      }
   }
   else
      compare_fetch_word(source);
   gen_fetch_miss_jump(stub);
}
#endif

void gennotcompiled(void)
{
#ifdef __x86_64__
   free_registers_move_start();

   mov_reg64_imm64(RAX, (uint64_t) dst);
   mov_memoffs64_rax((uint64_t *) &PC); /* RIP-relative will not work here */
   mov_reg64_imm64(RAX, (uint64_t) dynarec_compile_entry);
   call_reg64(RAX);
#else
   free_all_registers();
   simplify_access();

   mov_m32_imm32((unsigned int*)(&PC), (unsigned int)(dst));
   mov_reg32_imm32(EAX, (unsigned int)cached_interpreter_table.NOTCOMPILED);
   call_reg32(EAX);
#endif
}

void genlink_subblock(void)
{
   free_all_registers();
   jmp(dst->addr+4);
}

void gencallinterp(uintptr_t addr, int jump)
{
#ifdef __x86_64__
   free_registers_move_start();

   if (jump)
      mov_m32rel_imm32((unsigned int*)(&dyna_interp), 1);

   mov_reg64_imm64(RAX, (uint64_t) dst);
   mov_m64rel_xreg64((uint64_t *)(&PC), RAX);
   mov_reg64_imm64(RAX, addr);
   call_reg64(RAX);

   if (jump)
   {
      mov_m32rel_imm32((unsigned int*)(&dyna_interp), 0);
      mov_reg64_imm64(RAX, (uint64_t)dyna_jump);
      call_reg64(RAX);
   }
#else
   free_all_registers();
   simplify_access();
   if (jump)
      mov_m32_imm32((unsigned int*)(&dyna_interp), 1);
   mov_m32_imm32((unsigned int*)(&PC), (unsigned int)(dst));
   mov_reg32_imm32(EAX, addr);
   call_reg32(EAX);
   if (jump)
   {
      mov_m32_imm32((unsigned int*)(&dyna_interp), 0);
      mov_reg32_imm32(EAX, (unsigned int)dyna_jump);
      call_reg32(EAX);
   }
#endif
}

#ifdef __x86_64__
static int emitting_delay_slot;
#endif

void gendelayslot(void)
{
#ifdef __x86_64__
   mov_m32rel_imm32((void*)(&g_dev.r4300.delay_slot), 1);
   emitting_delay_slot = 1;
   recompile_opcode();
   emitting_delay_slot = 0;

   free_all_registers();
   genupdate_count(dst->addr+4);

   mov_m32rel_imm32((void*)(&g_dev.r4300.delay_slot), 0);
#else
   mov_m32_imm32(&g_dev.r4300.delay_slot, 1);
   recompile_opcode();

   free_all_registers();
   genupdate_count(dst->addr+4);

   mov_m32_imm32(&g_dev.r4300.delay_slot, 0);
#endif
}

void genni(void)
{
   gencallinterp((native_type)cached_interpreter_table.NI, 0);
}

void gencop2(void)
{
   gencallinterp((native_type)cached_interpreter_table.COP2, 0);
}

void genreserved(void)
{
   gencallinterp((native_type)cached_interpreter_table.RESERVED, 0);
}

void genfin_block(void)
{
   gencallinterp((native_type)cached_interpreter_table.FIN_BLOCK, 0);
}

void gencheck_interrupt_reg(void) // addr is in EAX
{
#ifdef __x86_64__
   mov_xreg32_m32rel(EBX, (void*)&g_cp0_regs[CP0_COUNT_REG]);
   sub_xreg32_m32rel(EBX, (void*)&next_interrupt);
   js_rj(0);
   jump_start_rel8();

   mov_m32rel_xreg32((unsigned int*)(&fake_instr.addr), EAX);
   mov_reg64_imm64(RAX, (uint64_t) (&fake_instr));
   mov_m64rel_xreg64((uint64_t *)(&PC), RAX);
   mov_reg64_imm64(RAX, (uint64_t) gen_interrupt);
   call_reg64(RAX);

   jump_end_rel8();
#else
   mov_reg32_m32(EBX, &g_cp0_regs[CP0_COUNT_REG]);
   sub_reg32_m32(EBX, &next_interrupt);
   js_rj(22);
   mov_memoffs32_eax((unsigned int*)(&fake_instr.addr)); // 5
   mov_m32_imm32((unsigned int*)(&PC), (unsigned int)(&fake_instr)); // 10
   mov_reg32_imm32(EAX, (unsigned int)gen_interrupt); // 5
   call_reg32(EAX); // 2
#endif
}

void gennop(void)
{
}

/* An instruction whose result goes to r0 but which still has an effect runs
 * the interpreter's instruction, which drops the value: a load into r0
 * accesses memory and can fault (LOAD_TARGET in mips_instructions.def), a
 * coprocessor move into r0 checks the coprocessor is usable (MOVE_TARGET).
 * Compilers do not emit either, so they are rare. */
void gendiscarded_result(void)
{
   gencallinterp((native_type)dst->ops, 0);
}

void genj(void)
{
#ifdef INTERPRET_J
   gencallinterp((native_type)cached_interpreter_table.J, 1);
#else
   unsigned int naddr;

   if ((dst->addr & 0xFFF) == 0xFFC||no_compiled_jump)
   {
      gencallinterp((native_type)cached_interpreter_table.J, 1);
      return;
   }

   gendelayslot();
   naddr = ((dst-1)->f.j.inst_index<<2) | (dst->addr & 0xF0000000);

#ifdef __x86_64__
   mov_m32rel_imm32((void*)(&last_addr), naddr);
#else
   mov_m32_imm32(&last_addr, naddr);
#endif
   gencheck_interrupt((native_type) &actual->block[(naddr-actual->start)/4]);
   jmp(naddr);
#endif
}

void genj_out(void)
{
#ifdef INTERPRET_J_OUT
   gencallinterp((native_type)cached_interpreter_table.J_OUT, 1);
#else
   unsigned int naddr;

   if ((dst->addr & 0xFFF) == 0xFFC||no_compiled_jump)
   {
      gencallinterp((native_type)cached_interpreter_table.J_OUT, 1);
      return;
   }

   gendelayslot();
   naddr = ((dst-1)->f.j.inst_index<<2) | (dst->addr & 0xF0000000);

#ifdef __x86_64__
   mov_m32rel_imm32((void*)(&last_addr), naddr);
   gencheck_interrupt_out(naddr);
   mov_m32rel_imm32(&jump_to_address, naddr);
   mov_reg64_imm64(RAX, (uint64_t) (dst+1));
   mov_m64rel_xreg64((uint64_t *)(&PC), RAX);
   mov_reg64_imm64(RAX, (uint64_t)jump_to_func);
   call_reg64(RAX);
#else
   mov_m32_imm32(&last_addr, naddr);
   gencheck_interrupt_out(naddr);
   mov_m32_imm32(&jump_to_address, naddr);
   mov_m32_imm32((unsigned int*)(&PC), (unsigned int)(dst+1));
   mov_reg32_imm32(EAX, (unsigned int)jump_to_func);
   call_reg32(EAX);
#endif
#endif
}

#ifdef __x86_64__
/* Idle skips read time before the ordinary branch credits its delay slot.
 * Account for preceding straight-line instructions first. An overdue event
 * has a negative signed distance and must never move the guest clock back. */
static void gen_idle_skip(int conditional)
{
   gencallinterp((native_type)cp0_update_count, 0);
   if (conditional)
   {
      cmp_m32rel_imm32((unsigned int *)&branch_taken, 0);
      je_near_rj(0);
      jump_start_rel32();
   }
   mov_xreg32_m32rel(EAX, &next_interrupt);
   sub_xreg32_m32rel(EAX, &g_cp0_regs[CP0_COUNT_REG]);
   cmp_reg32_imm8(EAX, 3);
   jle_rj(0);
   jump_start_rel8();
   and_eax_imm32(0xfffffffc);
   add_m32rel_xreg32(&g_cp0_regs[CP0_COUNT_REG], EAX);
   jump_end_rel8();
   if (conditional)
      jump_end_rel32();
}
#endif

void genj_idle(void)
{
#ifdef INTERPRET_J_IDLE
   gencallinterp((native_type)cached_interpreter_table.J_IDLE, 1);
#else
   if ((dst->addr & 0xFFF) == 0xFFC||no_compiled_jump)
   {
      gencallinterp((native_type)cached_interpreter_table.J_IDLE, 1);
      return;
   }

#ifdef __x86_64__
   gen_idle_skip(0);
#else
   mov_eax_memoffs32((unsigned int *)(&next_interrupt));
   sub_reg32_m32(EAX, (unsigned int *)(&g_cp0_regs[CP0_COUNT_REG]));
   cmp_reg32_imm8(EAX, 3);
   jbe_rj(11);

   and_eax_imm32(0xFFFFFFFC);  // 5
   add_m32_reg32((unsigned int *)(&g_cp0_regs[CP0_COUNT_REG]), EAX); // 6
#endif

   genj();
#endif
}

/* JAL writes RA before its delay slot runs, so the slot reads the new value
 * (n64-systemtest "JAL: Read RA within delay slot"). Registers are flushed
 * first so a host copy of RA cannot survive the store to memory. */
static void genjal_link(void)
{
#ifdef __x86_64__
   free_registers_move_start();
   mov_m32rel_imm32((unsigned int *)(reg + 31), dst->addr + 8);
   mov_m32rel_imm32((unsigned int *)(&reg[31])+1, ((dst->addr + 8) & 0x80000000) ? 0xFFFFFFFF : 0);
#else
   free_all_registers();
   simplify_access();
   mov_m32_imm32((unsigned int *)(reg + 31), dst->addr + 8);
   mov_m32_imm32((unsigned int *)(&reg[31])+1, ((dst->addr + 8) & 0x80000000) ? 0xFFFFFFFF : 0);
#endif
}

void genjal(void)
{
#ifdef INTERPRET_JAL
   gencallinterp((native_type)cached_interpreter_table.JAL, 1);
#else
   unsigned int naddr;

   if ((dst->addr & 0xFFF) == 0xFFC||no_compiled_jump)
   {
      gencallinterp((native_type)cached_interpreter_table.JAL, 1);
      return;
   }

   genjal_link();
   gendelayslot();

#ifdef __x86_64__
   naddr = ((dst-1)->f.j.inst_index<<2) | (dst->addr & 0xF0000000);

   mov_m32rel_imm32((void*)(&last_addr), naddr);
#else
   naddr = ((dst-1)->f.j.inst_index<<2) | (dst->addr & 0xF0000000);

   mov_m32_imm32(&last_addr, naddr);
#endif
   gencheck_interrupt((native_type) &actual->block[(naddr-actual->start)/4]);
   jmp(naddr);
#endif
}

void genjal_out(void)
{
#ifdef INTERPRET_JAL_OUT
   gencallinterp((native_type)cached_interpreter_table.JAL_OUT, 1);
#else
   unsigned int naddr;

   if ((dst->addr & 0xFFF) == 0xFFC||no_compiled_jump)
   {
      gencallinterp((native_type)cached_interpreter_table.JAL_OUT, 1);
      return;
   }

   genjal_link();
   gendelayslot();

#ifdef __x86_64__
   naddr = ((dst-1)->f.j.inst_index<<2) | (dst->addr & 0xF0000000);

   mov_m32rel_imm32((void*)(&last_addr), naddr);
   gencheck_interrupt_out(naddr);
   mov_m32rel_imm32(&jump_to_address, naddr);
   mov_reg64_imm64(RAX, (uint64_t) (dst+1));
   mov_m64rel_xreg64((uint64_t *)(&PC), RAX);
   mov_reg64_imm64(RAX, (uint64_t) jump_to_func);
   call_reg64(RAX);
#else
   naddr = ((dst-1)->f.j.inst_index<<2) | (dst->addr & 0xF0000000);

   mov_m32_imm32(&last_addr, naddr);
   gencheck_interrupt_out(naddr);
   mov_m32_imm32(&jump_to_address, naddr);
   mov_m32_imm32((unsigned int*)(&PC), (unsigned int)(dst+1));
   mov_reg32_imm32(EAX, (unsigned int)jump_to_func);
   call_reg32(EAX);
#endif
#endif
}

void genjal_idle(void)
{
#ifdef INTERPRET_JAL_IDLE
   gencallinterp((native_type)cached_interpreter_table.JAL_IDLE, 1);
#else
   if ((dst->addr & 0xFFF) == 0xFFC||no_compiled_jump)
   {
      gencallinterp((native_type)cached_interpreter_table.JAL_IDLE, 1);
      return;
   }

#ifdef __x86_64__
   gen_idle_skip(0);
#else
   mov_eax_memoffs32((unsigned int *)(&next_interrupt));
   sub_reg32_m32(EAX, (unsigned int *)(&g_cp0_regs[CP0_COUNT_REG]));
   cmp_reg32_imm8(EAX, 3);
   jbe_rj(11);

   and_eax_imm32(0xFFFFFFFC);
   add_m32_reg32((unsigned int *)(&g_cp0_regs[CP0_COUNT_REG]), EAX);
#endif

   genjal();
#endif
}

void gentest(void)
{
#ifdef __x86_64__
   cmp_m32rel_imm32((unsigned int *)(&branch_taken), 0);
   je_near_rj(0);
   jump_start_rel32();

   mov_m32rel_imm32((void*)(&last_addr), dst->addr + (dst-1)->f.i.immediate*4);
   gencheck_interrupt((uint64_t) (dst + (dst-1)->f.i.immediate));
   jmp(dst->addr + (dst-1)->f.i.immediate*4);

   jump_end_rel32();

   mov_m32rel_imm32((void*)(&last_addr), dst->addr + 4);
#else
   cmp_m32_imm32((unsigned int *)(&branch_taken), 0);
   je_near_rj(0);

   jump_start_rel32();

   mov_m32_imm32(&last_addr, dst->addr + (dst-1)->f.i.immediate*4);
   gencheck_interrupt((unsigned int)(dst + (dst-1)->f.i.immediate));
   jmp(dst->addr + (dst-1)->f.i.immediate*4);

   jump_end_rel32();

   mov_m32_imm32(&last_addr, dst->addr + 4);
#endif
   gencheck_interrupt((native_type)(dst + 1));
   jmp(dst->addr + 4);
}

void genbeq(void)
{
#ifdef INTERPRET_BEQ
   gencallinterp((native_type)cached_interpreter_table.BEQ, 1);
#else
   if ((dst->addr & 0xFFF) == 0xFFC||no_compiled_jump)
   {
      gencallinterp((native_type)cached_interpreter_table.BEQ, 1);
      return;
   }

   genbeq_test();
   gendelayslot();
   gentest();
#endif
}

void gentest_out(void)
{
#ifdef __x86_64__
   cmp_m32rel_imm32((unsigned int *)(&branch_taken), 0);
   je_near_rj(0);
   jump_start_rel32();

   mov_m32rel_imm32((void*)(&last_addr), dst->addr + (dst-1)->f.i.immediate*4);
   gencheck_interrupt_out(dst->addr + (dst-1)->f.i.immediate*4);
   mov_m32rel_imm32(&jump_to_address, dst->addr + (dst-1)->f.i.immediate*4);
   mov_reg64_imm64(RAX, (uint64_t) (dst+1));
   mov_m64rel_xreg64((uint64_t *)(&PC), RAX);
   mov_reg64_imm64(RAX, (uint64_t) jump_to_func);
   call_reg64(RAX);
   jump_end_rel32();

   mov_m32rel_imm32((void*)(&last_addr), dst->addr + 4);
#else
   cmp_m32_imm32((unsigned int *)(&branch_taken), 0);
   je_near_rj(0);

   jump_start_rel32();

   mov_m32_imm32(&last_addr, dst->addr + (dst-1)->f.i.immediate*4);
   gencheck_interrupt_out(dst->addr + (dst-1)->f.i.immediate*4);
   mov_m32_imm32(&jump_to_address, dst->addr + (dst-1)->f.i.immediate*4);
   mov_m32_imm32((unsigned int*)(&PC), (unsigned int)(dst+1));
   mov_reg32_imm32(EAX, (unsigned int)jump_to_func);
   call_reg32(EAX);

   jump_end_rel32();

   mov_m32_imm32(&last_addr, dst->addr + 4);
#endif
   gencheck_interrupt((native_type) (dst + 1));
   jmp(dst->addr + 4);
}

void genbeq_out(void)
{
#ifdef INTERPRET_BEQ_OUT
   gencallinterp((native_type)cached_interpreter_table.BEQ_OUT, 1);
#else
   if ((dst->addr & 0xFFF) == 0xFFC||no_compiled_jump)
   {
      gencallinterp((native_type)cached_interpreter_table.BEQ_OUT, 1);
      return;
   }

   genbeq_test();
   gendelayslot();
   gentest_out();
#endif
}

void gentest_idle(void)
{
#ifdef __x86_64__
   gen_idle_skip(1);
#else
   int reg = lru_register();
   free_register(reg);
   cmp_m32_imm32((unsigned int *)(&branch_taken), 0);
   je_near_rj(0);

   jump_start_rel32();

   mov_reg32_m32(reg, (unsigned int *)(&next_interrupt));
   sub_reg32_m32(reg, (unsigned int *)(&g_cp0_regs[CP0_COUNT_REG]));
   cmp_reg32_imm8(reg, 5);
   jbe_rj(18);

   sub_reg32_imm32(reg, 2); // 6
   and_reg32_imm32(reg, 0xFFFFFFFC); // 6
   add_m32_reg32((unsigned int *)(&g_cp0_regs[CP0_COUNT_REG]), reg); // 6
   jump_end_rel32();
#endif
}

void genbeq_idle(void)
{
#ifdef INTERPRET_BEQ_IDLE
   gencallinterp((native_type)cached_interpreter_table.BEQ_IDLE, 1);
#else
   if ((dst->addr & 0xFFF) == 0xFFC||no_compiled_jump)
   {
      gencallinterp((native_type)cached_interpreter_table.BEQ_IDLE, 1);
      return;
   }

   genbeq_test();
   gentest_idle();
   genbeq();
#endif
}

void genbne(void)
{
#ifdef INTERPRET_BNE
   gencallinterp((native_type)cached_interpreter_table.BNE, 1);
#else
   if ((dst->addr & 0xFFF) == 0xFFC||no_compiled_jump)
   {
      gencallinterp((native_type)cached_interpreter_table.BNE, 1);
      return;
   }

   genbne_test();
   gendelayslot();
   gentest();
#endif
}

void genbne_out(void)
{
#ifdef INTERPRET_BNE_OUT
   gencallinterp((native_type)cached_interpreter_table.BNE_OUT, 1);
#else
   if ((dst->addr & 0xFFF) == 0xFFC||no_compiled_jump)
   {
      gencallinterp((native_type)cached_interpreter_table.BNE_OUT, 1);
      return;
   }

   genbne_test();
   gendelayslot();
   gentest_out();
#endif
}

void genbne_idle(void)
{
#ifdef INTERPRET_BNE_IDLE
   gencallinterp((native_type)cached_interpreter_table.BNE_IDLE, 1);
#else
   if ((dst->addr & 0xFFF) == 0xFFC||no_compiled_jump)
   {
      gencallinterp((native_type)cached_interpreter_table.BNE_IDLE, 1);
      return;
   }

   genbne_test();
   gentest_idle();
   genbne();
#endif
}

void genblez(void)
{
#ifdef INTERPRET_BLEZ
   gencallinterp((native_type)cached_interpreter_table.BLEZ, 1);
#else
   if ((dst->addr & 0xFFF) == 0xFFC||no_compiled_jump)
   {
      gencallinterp((native_type)cached_interpreter_table.BLEZ, 1);
      return;
   }

   genblez_test();
   gendelayslot();
   gentest();
#endif
}

void genblez_out(void)
{
#ifdef INTERPRET_BLEZ_OUT
   gencallinterp((native_type)cached_interpreter_table.BLEZ_OUT, 1);
#else
   if ((dst->addr & 0xFFF) == 0xFFC||no_compiled_jump)
   {
      gencallinterp((native_type)cached_interpreter_table.BLEZ_OUT, 1);
      return;
   }

   genblez_test();
   gendelayslot();
   gentest_out();
#endif
}

void genblez_idle(void)
{
#ifdef INTERPRET_BLEZ_IDLE
   gencallinterp((native_type)cached_interpreter_table.BLEZ_IDLE, 1);
#else
   if ((dst->addr & 0xFFF) == 0xFFC||no_compiled_jump)
   {
      gencallinterp((native_type)cached_interpreter_table.BLEZ_IDLE, 1);
      return;
   }

   genblez_test();
   gentest_idle();
   genblez();
#endif
}

void genbgtz(void)
{
#ifdef INTERPRET_BGTZ
   gencallinterp((native_type)cached_interpreter_table.BGTZ, 1);
#else
   if ((dst->addr & 0xFFF) == 0xFFC||no_compiled_jump)
   {
      gencallinterp((native_type)cached_interpreter_table.BGTZ, 1);
      return;
   }

   genbgtz_test();
   gendelayslot();
   gentest();
#endif
}

void genbgtz_out(void)
{
#ifdef INTERPRET_BGTZ_OUT
   gencallinterp((native_type)cached_interpreter_table.BGTZ_OUT, 1);
#else
   if ((dst->addr & 0xFFF) == 0xFFC||no_compiled_jump)
   {
      gencallinterp((native_type)cached_interpreter_table.BGTZ_OUT, 1);
      return;
   }

   genbgtz_test();
   gendelayslot();
   gentest_out();
#endif
}

void genbgtz_idle(void)
{
#ifdef INTERPRET_BGTZ_IDLE
   gencallinterp((native_type)cached_interpreter_table.BGTZ_IDLE, 1);
#else
   if ((dst->addr & 0xFFF) == 0xFFC||no_compiled_jump)
   {
      gencallinterp((native_type)cached_interpreter_table.BGTZ_IDLE, 1);
      return;
   }

   genbgtz_test();
   gentest_idle();
   genbgtz();
#endif
}

/* ADD, ADDI, SUB, DADD, DADDI and DSUB raise Integer Overflow and then leave
 * their destination unchanged (the interpreter's versions describe it). On
 * x86-64 the result is computed into a scratch register, a JNO skips an
 * out-of-line path that stores the dirty cached registers and raises the
 * exception at this instruction, and only then is the destination written
 * (never r0), so a sum that fits costs a scratch move and a not-taken jump
 * over the non-trapping form. The 32-bit x86 recompiler calls the
 * interpreter. */
#if defined(__x86_64__)
static void raise_integer_overflow(void)
{
   set_exception_cause(CP0_CAUSE_EXCCODE_OV);
   exception_general();
}

/* Emits JNO rel32 and returns the offset after it, for genoverflow_exit. */
static unsigned int genjno_overflow(void)
{
   put8(0x0F);
   put8(0x81);
   put32(0);
   return code_length;
}

/* Emits the overflow path at the current position and points the JNO that
 * ends at `after_jno` past it. */
static void genoverflow_exit(unsigned int after_jno)
{
   unsigned int distance;
   spill_dirty_registers_for_exit();
   mov_reg64_imm64(RAX, (uint64_t) dst);
   mov_m64rel_xreg64((uint64_t *)(&PC), RAX);
   mov_reg64_imm64(RAX, (uint64_t) raise_integer_overflow);
   call_reg64(RAX);
   distance = code_length - after_jno;
   (*inst_pointer)[after_jno - 4] = (unsigned char) distance;
   (*inst_pointer)[after_jno - 3] = (unsigned char) (distance >> 8);
   (*inst_pointer)[after_jno - 2] = (unsigned char) (distance >> 16);
   (*inst_pointer)[after_jno - 1] = (unsigned char) (distance >> 24);
}

/* 32-bit forms: rs op (rt or the immediate) into a scratch, then rd/rt. */
static void gentrapping_op32(int is_sub, unsigned int *rs_addr, unsigned int *rt_addr,
      int immediate, unsigned int *dest)
{
   int rs = allocate_register_32(rs_addr);
   int rt = rt_addr ? allocate_register_32(rt_addr) : -1;
   int temp = free_scratch_register(rs, rt);
   mov_reg32_reg32(temp, rs);
   if (rt_addr && is_sub)
      sub_reg32_reg32(temp, rt);
   else if (rt_addr)
      add_reg32_reg32(temp, rt);
   else
      add_reg32_imm32(temp, (unsigned int) immediate);
   genoverflow_exit(genjno_overflow());
   /* The destination is cached as a 64-bit value: after an overflow the
    * handler's ERET re-enters at the next instruction, whose entry reloads it
    * from memory, where it must keep all 64 bits. */
   if (dest != (unsigned int *) reg)
      movsxd_reg64_reg32(allocate_register_64_w((uint64_t *) dest), temp);
}

static void gentrapping_op64(int is_sub, uint64_t *rs_addr, uint64_t *rt_addr,
      int immediate, uint64_t *dest)
{
   int rs = allocate_register_64(rs_addr);
   int rt = rt_addr ? allocate_register_64(rt_addr) : -1;
   int temp = free_scratch_register(rs, rt);
   mov_reg64_reg64(temp, rs);
   if (rt_addr && is_sub)
      sub_reg64_reg64(temp, rt);
   else if (rt_addr)
      add_reg64_reg64(temp, rt);
   else
      add_reg64_imm32(temp, (unsigned int) immediate);
   genoverflow_exit(genjno_overflow());
   if (dest != (uint64_t *) reg)
      mov_reg64_reg64(allocate_register_64_w(dest), temp);
}
#endif

void genaddi(void)
{
#if defined(__x86_64__)
   gentrapping_op32(0, (unsigned int *)dst->f.i.rs, NULL, dst->f.i.immediate,
         (unsigned int *)dst->f.i.rt);
#else
   gencallinterp((native_type)cached_interpreter_table.ADDI, 0);
#endif
}

void genaddiu(void)
{
#ifdef INTERPRET_ADDIU
   gencallinterp((native_type)cached_interpreter_table.ADDIU, 0);
#else
#ifdef __x86_64__
   int rs = allocate_register_32((unsigned int *)dst->f.i.rs);
   int rt = allocate_register_32_w((unsigned int *)dst->f.i.rt);
#else
   int rs = allocate_register((unsigned int *)dst->f.i.rs);
   int rt = allocate_register_w((unsigned int *)dst->f.i.rt);
#endif

   mov_reg32_reg32(rt, rs);
   add_reg32_imm32(rt,(int)dst->f.i.immediate);
#endif
}

void genslti(void)
{
#ifdef INTERPRET_SLTI
   gencallinterp((native_type)cached_interpreter_table.SLTI, 0);
#else
#ifdef __x86_64__
   int rs = allocate_register_64((uint64_t *) dst->f.i.rs);
   int rt = allocate_register_64_w((uint64_t *) dst->f.i.rt);
   int imm = (int) dst->f.i.immediate;

   cmp_reg64_imm32(rs, imm);
   setl_reg8(rt);
   and_reg64_imm8(rt, 1);
#else
   int rs1 = allocate_64_register1((unsigned int *)dst->f.i.rs);
   int rs2 = allocate_64_register2((unsigned int *)dst->f.i.rs);
   int rt = allocate_register_w((unsigned int *)dst->f.i.rt);
   int64_t imm = (int64_t)dst->f.i.immediate;

   cmp_reg32_imm32(rs2, (unsigned int)(imm >> 32));
   jl_rj(17);
   jne_rj(8); // 2
   cmp_reg32_imm32(rs1, (unsigned int)imm); // 6
   jl_rj(7); // 2
   mov_reg32_imm32(rt, 0); // 5
   jmp_imm_short(5); // 2
   mov_reg32_imm32(rt, 1); // 5
#endif
#endif
}

void gensltiu(void)
{
#ifdef INTERPRET_SLTIU
   gencallinterp((native_type)cached_interpreter_table.SLTIU, 0);
#else
#ifdef __x86_64__
   int rs = allocate_register_64((uint64_t *)dst->f.i.rs);
   int rt = allocate_register_64_w((uint64_t *)dst->f.i.rt);
   int imm = (int) dst->f.i.immediate;

   cmp_reg64_imm32(rs, imm);
   setb_reg8(rt);
   and_reg64_imm8(rt, 1);
#else
   int rs1 = allocate_64_register1((unsigned int *)dst->f.i.rs);
   int rs2 = allocate_64_register2((unsigned int *)dst->f.i.rs);
   int rt = allocate_register_w((unsigned int *)dst->f.i.rt);
   int64_t imm = (int64_t)dst->f.i.immediate;

   cmp_reg32_imm32(rs2, (unsigned int)(imm >> 32));
   jb_rj(17);
   jne_rj(8); // 2
   cmp_reg32_imm32(rs1, (unsigned int)imm); // 6
   jb_rj(7); // 2
   mov_reg32_imm32(rt, 0); // 5
   jmp_imm_short(5); // 2
   mov_reg32_imm32(rt, 1); // 5
#endif
#endif
}

void genandi(void)
{
#ifdef INTERPRET_ANDI
   gencallinterp((native_type)cached_interpreter_table.ANDI, 0);
#else
#ifdef __x86_64__
   int rs = allocate_register_64((uint64_t *)dst->f.i.rs);
   int rt = allocate_register_64_w((uint64_t *)dst->f.i.rt);

   mov_reg64_reg64(rt, rs);
   and_reg64_imm32(rt, (unsigned short)dst->f.i.immediate);
#else
   int rs = allocate_register((unsigned int *)dst->f.i.rs);
   int rt = allocate_register_w((unsigned int *)dst->f.i.rt);

   mov_reg32_reg32(rt, rs);
   and_reg32_imm32(rt, (unsigned short)dst->f.i.immediate);
#endif
#endif
}

void genori(void)
{
#ifdef INTERPRET_ORI
   gencallinterp((native_type)cached_interpreter_table.ORI, 0);
#else
#ifdef __x86_64__
   int rs = allocate_register_64((uint64_t *) dst->f.i.rs);
   int rt = allocate_register_64_w((uint64_t *) dst->f.i.rt);

   mov_reg64_reg64(rt, rs);
   or_reg64_imm32(rt, (unsigned short)dst->f.i.immediate);
#else
   int rs1 = allocate_64_register1((unsigned int *)dst->f.i.rs);
   int rs2 = allocate_64_register2((unsigned int *)dst->f.i.rs);
   int rt1 = allocate_64_register1_w((unsigned int *)dst->f.i.rt);
   int rt2 = allocate_64_register2_w((unsigned int *)dst->f.i.rt);

   mov_reg32_reg32(rt1, rs1);
   mov_reg32_reg32(rt2, rs2);
   or_reg32_imm32(rt1, (unsigned short)dst->f.i.immediate);
#endif
#endif
}

void genxori(void)
{
#ifdef INTERPRET_XORI
   gencallinterp((native_type)cached_interpreter_table.XORI, 0);
#else

#ifdef __x86_64__
   int rs = allocate_register_64((uint64_t *)dst->f.i.rs);
   int rt = allocate_register_64_w((uint64_t *)dst->f.i.rt);

   mov_reg64_reg64(rt, rs);
   xor_reg64_imm32(rt, (unsigned short)dst->f.i.immediate);
#else
   int rs1 = allocate_64_register1((unsigned int *)dst->f.i.rs);
   int rs2 = allocate_64_register2((unsigned int *)dst->f.i.rs);
   int rt1 = allocate_64_register1_w((unsigned int *)dst->f.i.rt);
   int rt2 = allocate_64_register2_w((unsigned int *)dst->f.i.rt);

   mov_reg32_reg32(rt1, rs1);
   mov_reg32_reg32(rt2, rs2);
   xor_reg32_imm32(rt1, (unsigned short)dst->f.i.immediate);
#endif
#endif
}

void genlui(void)
{
#ifdef INTERPRET_LUI
   gencallinterp((native_type)cached_interpreter_table.LUI, 0);
#else
#ifdef __x86_64__
   int rt = allocate_register_32_w((unsigned int *)dst->f.i.rt);
#else
   int rt = allocate_register_w((unsigned int *)dst->f.i.rt);
#endif

   mov_reg32_imm32(rt, (unsigned int)dst->f.i.immediate << 16);
#endif
}

void gentestl(void)
{
#ifdef __x86_64__
   cmp_m32rel_imm32((unsigned int *)(&branch_taken), 0);
   je_near_rj(0);
   jump_start_rel32();

   gendelayslot();
   mov_m32rel_imm32((void*)(&last_addr), dst->addr + (dst-1)->f.i.immediate*4);
   gencheck_interrupt((uint64_t) (dst + (dst-1)->f.i.immediate));
   jmp(dst->addr + (dst-1)->f.i.immediate*4);

   jump_end_rel32();

   genupdate_count(dst->addr+4);
   mov_m32rel_imm32((void*)(&last_addr), dst->addr + 4);
#else
   cmp_m32_imm32((unsigned int *)(&branch_taken), 0);
   je_near_rj(0);

   jump_start_rel32();

   gendelayslot();
   mov_m32_imm32(&last_addr, dst->addr + (dst-1)->f.i.immediate*4);
   gencheck_interrupt((unsigned int)(dst + (dst-1)->f.i.immediate));
   jmp(dst->addr + (dst-1)->f.i.immediate*4);

   jump_end_rel32();

   genupdate_count(dst->addr+4);
   mov_m32_imm32(&last_addr, dst->addr + 4);
#endif

   gencheck_interrupt((native_type) (dst + 1));
   jmp(dst->addr + 4);
}

void genbeql(void)
{
#ifdef INTERPRET_BEQL
   gencallinterp((native_type)cached_interpreter_table.BEQL, 1);
#else
   if ((dst->addr & 0xFFF) == 0xFFC||no_compiled_jump)
   {
      gencallinterp((native_type)cached_interpreter_table.BEQL, 1);
      return;
   }

   genbeq_test();
   free_all_registers();
   gentestl();
#endif
}

void gentestl_out(void)
{
#ifdef __x86_64__
   cmp_m32rel_imm32((unsigned int *)(&branch_taken), 0);
   je_near_rj(0);
   jump_start_rel32();

   gendelayslot();
   mov_m32rel_imm32((void*)(&last_addr), dst->addr + (dst-1)->f.i.immediate*4);
   gencheck_interrupt_out(dst->addr + (dst-1)->f.i.immediate*4);
   mov_m32rel_imm32(&jump_to_address, dst->addr + (dst-1)->f.i.immediate*4);

   mov_reg64_imm64(RAX, (uint64_t) (dst+1));
   mov_m64rel_xreg64((uint64_t *)(&PC), RAX);
   mov_reg64_imm64(RAX, (uint64_t) jump_to_func);
   call_reg64(RAX);

   jump_end_rel32();

   genupdate_count(dst->addr+4);
   mov_m32rel_imm32((void*)(&last_addr), dst->addr + 4);
#else
   cmp_m32_imm32((unsigned int *)(&branch_taken), 0);
   je_near_rj(0);

   jump_start_rel32();

   gendelayslot();
   mov_m32_imm32(&last_addr, dst->addr + (dst-1)->f.i.immediate*4);
   gencheck_interrupt_out(dst->addr + (dst-1)->f.i.immediate*4);
   mov_m32_imm32(&jump_to_address, dst->addr + (dst-1)->f.i.immediate*4);
   mov_m32_imm32((unsigned int*)(&PC), (unsigned int)(dst+1));
   mov_reg32_imm32(EAX, (unsigned int)jump_to_func);
   call_reg32(EAX);

   jump_end_rel32();

   genupdate_count(dst->addr+4);
   mov_m32_imm32(&last_addr, dst->addr + 4);
#endif
   gencheck_interrupt((native_type)(dst + 1));
   jmp(dst->addr + 4);
}

void genbeql_out(void)
{
#ifdef INTERPRET_BEQL_OUT
   gencallinterp((native_type)cached_interpreter_table.BEQL_OUT, 1);
#else
   if ((dst->addr & 0xFFF) == 0xFFC||no_compiled_jump)
   {
      gencallinterp((native_type)cached_interpreter_table.BEQL_OUT, 1);
      return;
   }

   genbeq_test();
   free_all_registers();
   gentestl_out();
#endif
}

void genbeql_idle(void)
{
#ifdef INTERPRET_BEQL_IDLE
   gencallinterp((native_type)cached_interpreter_table.BEQL_IDLE, 1);
#else
   if ((dst->addr & 0xFFF) == 0xFFC||no_compiled_jump)
   {
      gencallinterp((native_type)cached_interpreter_table.BEQL_IDLE, 1);
      return;
   }

   genbeq_test();
   gentest_idle();
   genbeql();
#endif
}

void genbnel(void)
{
#ifdef INTERPRET_BNEL
   gencallinterp((native_type)cached_interpreter_table.BNEL, 1);
#else
   if ((dst->addr & 0xFFF) == 0xFFC||no_compiled_jump)
   {
      gencallinterp((native_type)cached_interpreter_table.BNEL, 1);
      return;
   }

   genbne_test();
   free_all_registers();
   gentestl();
#endif
}

void genbnel_out(void)
{
#ifdef INTERPRET_BNEL_OUT
   gencallinterp((native_type)cached_interpreter_table.BNEL_OUT, 1);
#else
   if ((dst->addr & 0xFFF) == 0xFFC||no_compiled_jump)
   {
      gencallinterp((native_type)cached_interpreter_table.BNEL_OUT, 1);
      return;
   }

   genbne_test();
   free_all_registers();
   gentestl_out();
#endif
}

void genbnel_idle(void)
{
#ifdef INTERPRET_BNEL_IDLE
   gencallinterp((native_type)cached_interpreter_table.BNEL_IDLE, 1);
#else
   if ((dst->addr & 0xFFF) == 0xFFC||no_compiled_jump)
   {
      gencallinterp((native_type)cached_interpreter_table.BNEL_IDLE, 1);
      return;
   }

   genbne_test();
   gentest_idle();
   genbnel();
#endif
}

void genblezl(void)
{
#ifdef INTERPRET_BLEZL
   gencallinterp((native_type)cached_interpreter_table.BLEZL, 1);
#else
   if ((dst->addr & 0xFFF) == 0xFFC||no_compiled_jump)
   {
      gencallinterp((native_type)cached_interpreter_table.BLEZL, 1);
      return;
   }

   genblez_test();
   free_all_registers();
   gentestl();
#endif
}

void genblezl_out(void)
{
#ifdef INTERPRET_BLEZL_OUT
   gencallinterp((native_type)cached_interpreter_table.BLEZL_OUT, 1);
#else
   if ((dst->addr & 0xFFF) == 0xFFC||no_compiled_jump)
   {
      gencallinterp((native_type)cached_interpreter_table.BLEZL_OUT, 1);
      return;
   }

   genblez_test();
   free_all_registers();
   gentestl_out();
#endif
}

void genblezl_idle(void)
{
#ifdef INTERPRET_BLEZL_IDLE
   gencallinterp((native_type)cached_interpreter_table.BLEZL_IDLE, 1);
#else
   if ((dst->addr & 0xFFF) == 0xFFC||no_compiled_jump)
   {
      gencallinterp((native_type)cached_interpreter_table.BLEZL_IDLE, 1);
      return;
   }

   genblez_test();
   gentest_idle();
   genblezl();
#endif
}

void genbgtzl(void)
{
#ifdef INTERPRET_BGTZL
   gencallinterp((native_type)cached_interpreter_table.BGTZL, 1);
#else
   if ((dst->addr & 0xFFF) == 0xFFC||no_compiled_jump)
   {
      gencallinterp((native_type)cached_interpreter_table.BGTZL, 1);
      return;
   }

   genbgtz_test();
   free_all_registers();
   gentestl();
#endif
}

void genbgtzl_out(void)
{
#ifdef INTERPRET_BGTZL_OUT
   gencallinterp((native_type)cached_interpreter_table.BGTZL_OUT, 1);
#else
   if ((dst->addr & 0xFFF) == 0xFFC||no_compiled_jump)
   {
      gencallinterp((native_type)cached_interpreter_table.BGTZL_OUT, 1);
      return;
   }

   genbgtz_test();
   free_all_registers();
   gentestl_out();
#endif
}

void genbgtzl_idle(void)
{
#ifdef INTERPRET_BGTZL_IDLE
   gencallinterp((native_type)cached_interpreter_table.BGTZL_IDLE, 1);
#else
   if ((dst->addr & 0xFFF) == 0xFFC||no_compiled_jump)
   {
      gencallinterp((native_type)cached_interpreter_table.BGTZL_IDLE, 1);
      return;
   }

   genbgtz_test();
   gentest_idle();
   genbgtzl();
#endif
}

void gendaddi(void)
{
#if defined(__x86_64__)
   gentrapping_op64(0, (uint64_t *)dst->f.i.rs, NULL, dst->f.i.immediate,
         (uint64_t *)dst->f.i.rt);
#else
   gencallinterp((native_type)cached_interpreter_table.DADDI, 0);
#endif
}

void gendaddiu(void)
{
#ifdef INTERPRET_DADDIU
   gencallinterp((native_type)cached_interpreter_table.DADDIU, 0);
#else
#ifdef __x86_64__
   int rs = allocate_register_64((uint64_t *)dst->f.i.rs);
   int rt = allocate_register_64_w((uint64_t *)dst->f.i.rt);

   mov_reg64_reg64(rt, rs);
   add_reg64_imm32(rt, (int) dst->f.i.immediate);
#else
   int rs1 = allocate_64_register1((unsigned int *)dst->f.i.rs);
   int rs2 = allocate_64_register2((unsigned int *)dst->f.i.rs);
   int rt1 = allocate_64_register1_w((unsigned int *)dst->f.i.rt);
   int rt2 = allocate_64_register2_w((unsigned int *)dst->f.i.rt);

   mov_reg32_reg32(rt1, rs1);
   mov_reg32_reg32(rt2, rs2);
   add_reg32_imm32(rt1, dst->f.i.immediate);
   adc_reg32_imm32(rt2, (int)dst->f.i.immediate>>31);
#endif
#endif
}

/* CACHE only checks its address (the caches are not modelled), which can
 * raise an address error. */
void gencache(void)
{
   gencallinterp((native_type)cached_interpreter_table.CACHE, 0);
}

void genldl(void)
{
#ifdef INTERPRET_LD
   gencallinterp((unsigned int)cached_interpreter_table.LD, 0);
#else
#ifdef __x86_64__
   gencallinterp((native_type)cached_interpreter_table.LDL, 0);
#else
   free_all_registers();
   simplify_access();
   mov_eax_memoffs32((unsigned int *)dst->f.i.rs);
   add_eax_imm32((int)dst->f.i.immediate);
   mov_reg32_reg32(EBX, EAX);
   if(g_dev.r4300.recomp.fast_memory)
   {
      gencheck_rdram_load(0);
   }
   else
   {
      shr_reg32_imm8(EAX, 16);
      mov_reg32_preg32x4pimm32(EAX, EAX, (unsigned int)readmemd);
      cmp_reg32_imm32(EAX, (unsigned int)read_rdramd);
   }
   je_rj(51);

   mov_m32_imm32((unsigned int *)(&PC), (unsigned int)(dst+1)); // 10
   mov_m32_reg32((unsigned int *)(&address), EBX); // 6
   mov_m32_imm32((unsigned int *)(&rdword), (unsigned int)dst->f.i.rt); // 10
   shr_reg32_imm8(EBX, 16); // 3
   mov_reg32_preg32x4pimm32(EBX, EBX, (unsigned int)readmemd); // 7
   call_reg32(EBX); // 2
   mov_eax_memoffs32((unsigned int *)(dst->f.i.rt)); // 5
   mov_reg32_m32(ECX, (unsigned int *)(dst->f.i.rt)+1); // 6
   jmp_imm_short(18); // 2

   and_reg32_imm32(EBX, 0x7FFFFF); // 6
   mov_reg32_preg32pimm32(EAX, EBX, ((unsigned int)g_dev.ri.rdram.dram)+4); // 6
   mov_reg32_preg32pimm32(ECX, EBX, ((unsigned int)g_dev.ri.rdram.dram)); // 6

   set_64_register_state(EAX, ECX, (unsigned int*)dst->f.i.rt, 1);
#endif
#endif
}

void genldr(void)
{
   gencallinterp((native_type)cached_interpreter_table.LDR, 0);
}

void genlb(void)
{
#ifdef INTERPRET_LB
   gencallinterp((native_type)cached_interpreter_table.LB, 0);
#else

#ifdef __x86_64__
#ifdef DYNAREC_CHECK_BASE_SIGN_EXTENSION
   unsigned int base_check;
#endif
   int gpr1, gpr2, base1, base2 = 0;

   free_registers_move_start();
#ifdef DYNAREC_CHECK_BASE_SIGN_EXTENSION
   base_check = genbase_sign_check((unsigned int *)dst->f.i.rs);
#endif

   ld_register_alloc(&gpr1, &gpr2, &base1, &base2);

   mov_reg64_imm64(base1, (uint64_t) readmemb);
   if(g_dev.r4300.recomp.fast_memory)
   {
      gencheck_rdram_load_reg(gpr1, gpr2, base1, readmemb, 0);
   }
   else
   {
      mov_reg64_imm64(base2, (uint64_t) read_rdramb);
      shr_reg32_imm8(gpr1, 16);
      mov_reg64_preg64x8preg64(gpr1, gpr1, base1);
      cmp_reg64_reg64(gpr1, base2);
   }
   je_rj(0);
   jump_start_rel8();
#ifdef DYNAREC_CHECK_BASE_SIGN_EXTENSION
   patch_jump8(base_check);
#endif

   gencall_interp_flushed(gpr1, (native_type)cached_interpreter_table.LB);
   movsx_xreg32_m8rel(gpr1, (unsigned char *)dst->f.i.rt);
   jmp_imm_short(24);

   jump_end_rel8();
   mov_reg64_imm64(base1, (uint64_t) g_dev.ri.rdram.dram); // 10
   and_reg32_imm32(gpr2, 0x7FFFFF); // 6
   xor_reg8_imm8(gpr2, 3); // 4
   movsx_reg32_8preg64preg64(gpr1, gpr2, base1); // 4

   set_register_state(gpr1, (unsigned int*)dst->f.i.rt, 1, 0);
#else
   free_all_registers();
   simplify_access();
   mov_eax_memoffs32((unsigned int *)dst->f.i.rs);
   add_eax_imm32((int)dst->f.i.immediate);
   mov_reg32_reg32(EBX, EAX);
   if(g_dev.r4300.recomp.fast_memory)
   {
      gencheck_rdram_load(0);
   }
   else
   {
      shr_reg32_imm8(EAX, 16);
      mov_reg32_preg32x4pimm32(EAX, EAX, (unsigned int)readmemb);
      cmp_reg32_imm32(EAX, (unsigned int)read_rdramb);
   }
   je_rj(47);

   mov_m32_imm32((unsigned int *)&PC, (unsigned int)(dst+1)); // 10
   mov_m32_reg32((unsigned int *)(&address), EBX); // 6
   mov_m32_imm32((unsigned int *)(&rdword), (unsigned int)dst->f.i.rt); // 10
   shr_reg32_imm8(EBX, 16); // 3
   mov_reg32_preg32x4pimm32(EBX, EBX, (unsigned int)readmemb); // 7
   call_reg32(EBX); // 2
   movsx_reg32_m8(EAX, (unsigned char *)dst->f.i.rt); // 7
   jmp_imm_short(16); // 2

   and_reg32_imm32(EBX, 0x7FFFFF); // 6
   xor_reg8_imm8(BL, 3); // 3
   movsx_reg32_8preg32pimm32(EAX, EBX, (unsigned int)g_dev.ri.rdram.dram); // 7

   set_register_state(EAX, (unsigned int*)dst->f.i.rt, 1, 0);
#endif
#endif
}

void genlh(void)
{
#ifdef INTERPRET_LH
   gencallinterp((native_type)cached_interpreter_table.LH, 0);
#else
#ifdef __x86_64__
#ifdef DYNAREC_CHECK_BASE_SIGN_EXTENSION
   unsigned int base_check;
#endif
   int gpr1, gpr2, base1, base2 = 0;
   unsigned int misaligned = 0;
   free_registers_move_start();
#ifdef DYNAREC_CHECK_BASE_SIGN_EXTENSION
   base_check = genbase_sign_check((unsigned int *)dst->f.i.rs);
#endif

   ld_register_alloc(&gpr1, &gpr2, &base1, &base2);

   mov_reg64_imm64(base1, (uint64_t) readmemh);
   if(g_dev.r4300.recomp.fast_memory)
   {
      gencheck_rdram_load_reg(gpr1, gpr2, base1, readmemh, 1);
   }
   else
   {
      test_reg32_imm32(gpr1, 1);
      jne_rj(0);
      misaligned = code_length;
      mov_reg64_imm64(base2, (uint64_t) read_rdramh);
      shr_reg32_imm8(gpr1, 16);
      mov_reg64_preg64x8preg64(gpr1, gpr1, base1);
      cmp_reg64_reg64(gpr1, base2);
   }
   je_rj(0);
   jump_start_rel8();
#ifdef DYNAREC_CHECK_BASE_SIGN_EXTENSION
   patch_jump8(base_check);
#endif
   if (!g_dev.r4300.recomp.fast_memory)
      patch_jump8(misaligned);

   gencall_interp_flushed(gpr1, (native_type)cached_interpreter_table.LH);
   movsx_xreg32_m16rel(gpr1, (unsigned short *)dst->f.i.rt);
   jmp_imm_short(24);

   jump_end_rel8();   
   mov_reg64_imm64(base1, (uint64_t) g_dev.ri.rdram.dram); // 10
   and_reg32_imm32(gpr2, 0x7FFFFF); // 6
   xor_reg8_imm8(gpr2, 2); // 4
   movsx_reg32_16preg64preg64(gpr1, gpr2, base1); // 4

   set_register_state(gpr1, (unsigned int*)dst->f.i.rt, 1, 0);
#else
   free_all_registers();
   simplify_access();
   mov_eax_memoffs32((unsigned int *)dst->f.i.rs);
   add_eax_imm32((int)dst->f.i.immediate);
   mov_reg32_reg32(EBX, EAX);
   if(g_dev.r4300.recomp.fast_memory)
   {
      gencheck_rdram_load(0);
   }
   else
   {
      shr_reg32_imm8(EAX, 16);
      mov_reg32_preg32x4pimm32(EAX, EAX, (unsigned int)readmemh);
      cmp_reg32_imm32(EAX, (unsigned int)read_rdramh);
   }
   je_rj(47);

   mov_m32_imm32((unsigned int *)&PC, (unsigned int)(dst+1)); // 10
   mov_m32_reg32((unsigned int *)(&address), EBX); // 6
   mov_m32_imm32((unsigned int *)(&rdword), (unsigned int)dst->f.i.rt); // 10
   shr_reg32_imm8(EBX, 16); // 3
   mov_reg32_preg32x4pimm32(EBX, EBX, (unsigned int)readmemh); // 7
   call_reg32(EBX); // 2
   movsx_reg32_m16(EAX, (unsigned short *)dst->f.i.rt); // 7
   jmp_imm_short(16); // 2

   and_reg32_imm32(EBX, 0x7FFFFF); // 6
   xor_reg8_imm8(BL, 2); // 3
   movsx_reg32_16preg32pimm32(EAX, EBX, (unsigned int)g_dev.ri.rdram.dram); // 7

   set_register_state(EAX, (unsigned int*)dst->f.i.rt, 1, 0);
#endif
#endif
}

void genlwl(void)
{
   gencallinterp((native_type)cached_interpreter_table.LWL, 0);
}

#ifdef __x86_64__
static void compile_generic_word_access(void)
{
   PC->reg_cache_infos.generic_word_access = 1;
   dynarec_compile_entry();
}

/* The direct path tests the address alone. With the RDP access guard on
 * (ri/rdram_guard.h) an access to a marked page has to reach its bank
 * handler, which the ordinary emitters' test arranges, so they compile every
 * access then. The guard is switched at content load, before any block. */
static int direct_word_access_enabled(void)
{
   return g_dev.r4300.recomp.fast_memory && !rdram_guard_enabled();
}

/* Keep the lexical register cache across direct data RAM accesses. A slow
 * access may call a device or write running code. Commit registers before
 * retrying the same instruction with its ordinary native emitter. */
static void gen_direct_word_access(int store, int cop1)
{
   unsigned int handler = 0, fast, unusable = 0;
   int offset;
   uint32_t *rs = cop1 ? (uint32_t *)&reg[dst->f.lf.base] : (uint32_t *)dst->f.i.rs;
   int base = allocate_register_32(rs);
   if (cop1)
   {
      test_m32rel_imm32(&g_cp0_regs[CP0_STATUS_REG], CP0_STATUS_CU1);
      je_rj(0);
      unusable = code_length;
   }
   put8(0x44); put8(0x8d); put8(0x90 + base); /* LEA R10D, [base+disp32] */
   put32(cop1 ? (int16_t)dst->f.lf.offset : (int16_t)dst->f.i.immediate);
   put8(0x45); put8(0x89); put8(0xd3); /* MOV R11D, R10D */
   if (store)   /* AND R11D, [R15+disp32]: the MI repeat mode gate */
      and_xreg32_m32rel(11, &g_dev.r4300.recomp.rdram_store_mask[2]);
   else
   {
      put8(0x41); and_reg32_imm32(3, RDRAM_GUARD_SEGMENT_MASK | 3);
   }
   put8(0x41); cmp_reg32_imm32(3, 0x80000000);
   if (store) {
      jne_rj(0);
      handler = code_length;
      put8(0x45); put8(0x89); put8(0xd3);
      put8(0x41); shr_reg32_imm8(3, 12); /* R11D = virtual page */
      /* CMP byte [R15 + R11 + disp32], 0 */
      put8(0x43); put8(0x80); put8(0xbc); put8(0x1f);
      put32(rel_r15_offset(invalid_code, "store page"));
      put8(0);
      jne_rj(0);
   } else {
      je_rj(0);
   }
   fast = code_length;
   if (store)
      patch_jump8(handler);
   if (cop1)
      patch_jump8(unusable);
   spill_dirty_registers_for_exit();
   mov_reg64_imm64(RAX, (uintptr_t)dst);
   mov_m64rel_xreg64((uint64_t *)&PC, RAX);
   mov_reg64_imm64(RAX, (uintptr_t)compile_generic_word_access);
   call_reg64(RAX);
   patch_jump8(fast);

   offset = rel_r15_offset(g_dev.ri.rdram.dram, "direct word");
   put8(0x41); and_reg32_imm32(2, 0x7fffff); /* AND R10D, offset mask */
   if (cop1)
   {
      /* MOV R11, FPR pointer. XMM0 transports the unchanged word bits
       * without consuming one of the lexical GPR cache registers. */
      put8(0x4d); put8(0x8b); put8(0x9f);
      put32(rel_r15_offset(&reg_cop1_simple[dst->f.lf.ft], "COP1 word"));
      if (store)
      {
         put8(0xf3); put8(0x41); put8(0x0f); put8(0x10); put8(0x03); /* MOVSS xmm0,[R11] */
      }
      put8(0xf3); put8(0x43); put8(0x0f); put8(store ? 0x11 : 0x10);
      put8(0x84); put8(0x17); put32(offset); /* [R15+R10+disp32] */
      if (!store)
      {
         put8(0xf3); put8(0x41); put8(0x0f); put8(0x11); put8(0x03);
      }
      return;
   }
   if (store) {
      int value = allocate_register_32((uint32_t *)dst->f.i.rt);
      put8(0x43); /* REX.XB: base R15, index R10 */
      mov_preg64preg64pimm32_reg32(7, 2, offset, value);
   } else {
      int value = allocate_register_32_w((uint32_t *)dst->f.i.rt);
      put8(0x43);
      mov_reg32_preg64preg64pimm32(value, 7, 2, offset);
   }
}
#endif

void genlw(void)
{
#ifdef INTERPRET_LW
   gencallinterp((native_type)cached_interpreter_table.LW, 0);
#else
#ifdef __x86_64__
#ifdef DYNAREC_CHECK_BASE_SIGN_EXTENSION
   unsigned int base_check;
#endif
   int gpr1, gpr2, base1, base2 = 0;
   unsigned int misaligned = 0;
#ifndef DYNAREC_CHECK_BASE_SIGN_EXTENSION
   if (!dst->reg_cache_infos.generic_word_access && !emitting_delay_slot &&
       direct_word_access_enabled() && near_register_file(g_dev.ri.rdram.dram)) {
      gen_direct_word_access(0, 0);
      return;
   }
#endif
   free_registers_move_start();
#ifdef DYNAREC_CHECK_BASE_SIGN_EXTENSION
   base_check = genbase_sign_check((unsigned int *)dst->f.i.rs);
#endif

   ld_register_alloc(&gpr1, &gpr2, &base1, &base2);

   mov_reg64_imm64(base1, (uint64_t) readmem);
   if(g_dev.r4300.recomp.fast_memory)
   {
      gencheck_rdram_load_reg(gpr1, gpr2, base1, readmem, 3);
   }
   else
   {
      test_reg32_imm32(gpr1, 3);
      jne_rj(0);
      misaligned = code_length;
      mov_reg64_imm64(base2, (uint64_t) read_rdram);
      shr_reg32_imm8(gpr1, 16);
      mov_reg64_preg64x8preg64(gpr1, gpr1, base1);
      cmp_reg64_reg64(gpr1, base2);
   }
   jne_rj(21);

   mov_reg64_imm64(base1, (uint64_t) g_dev.ri.rdram.dram); // 10
   and_reg32_imm32(gpr2, 0x7FFFFF); // 6
   mov_reg32_preg64preg64(gpr1, gpr2, base1); // 3
   jmp_imm_short(0); // 2
   jump_start_rel8();
#ifdef DYNAREC_CHECK_BASE_SIGN_EXTENSION
   patch_jump8(base_check);
#endif
   if (!g_dev.r4300.recomp.fast_memory)
      patch_jump8(misaligned);

   gencall_interp_flushed(gpr1, (native_type)cached_interpreter_table.LW);
   mov_xreg32_m32rel(gpr1, (unsigned int *)(dst->f.i.rt));

   jump_end_rel8();

   set_register_state(gpr1, (unsigned int*)dst->f.i.rt, 1, 0);     // set gpr1 state as dirty, and bound to r4300 reg RT
#else
   free_all_registers();
   simplify_access();
   mov_eax_memoffs32((unsigned int *)dst->f.i.rs);
   add_eax_imm32((int)dst->f.i.immediate);
   mov_reg32_reg32(EBX, EAX);
   if(g_dev.r4300.recomp.fast_memory)
   {
      gencheck_rdram_load(0);
   }
   else
   {
      shr_reg32_imm8(EAX, 16);
      mov_reg32_preg32x4pimm32(EAX, EAX, (unsigned int)readmem);
      cmp_reg32_imm32(EAX, (unsigned int)read_rdram);
   }
   je_rj(45);

   mov_m32_imm32((unsigned int *)&PC, (unsigned int)(dst+1)); // 10
   mov_m32_reg32((unsigned int *)(&address), EBX); // 6
   mov_m32_imm32((unsigned int *)(&rdword), (unsigned int)dst->f.i.rt); // 10
   shr_reg32_imm8(EBX, 16); // 3
   mov_reg32_preg32x4pimm32(EBX, EBX, (unsigned int)readmem); // 7
   call_reg32(EBX); // 2
   mov_eax_memoffs32((unsigned int *)(dst->f.i.rt)); // 5
   jmp_imm_short(12); // 2

   and_reg32_imm32(EBX, 0x7FFFFF); // 6
   mov_reg32_preg32pimm32(EAX, EBX, (unsigned int)g_dev.ri.rdram.dram); // 6

   set_register_state(EAX, (unsigned int*)dst->f.i.rt, 1, 0);
#endif
#endif
}

void genlbu(void)
{
#ifdef INTERPRET_LBU
   gencallinterp((native_type)cached_interpreter_table.LBU, 0);
#else
#ifdef __x86_64__
#ifdef DYNAREC_CHECK_BASE_SIGN_EXTENSION
   unsigned int base_check;
#endif
   int gpr1, gpr2, base1, base2 = 0;
   free_registers_move_start();
#ifdef DYNAREC_CHECK_BASE_SIGN_EXTENSION
   base_check = genbase_sign_check((unsigned int *)dst->f.i.rs);
#endif

   ld_register_alloc(&gpr1, &gpr2, &base1, &base2);

   mov_reg64_imm64(base1, (uint64_t) readmemb);
   if(g_dev.r4300.recomp.fast_memory)
   {
      gencheck_rdram_load_reg(gpr1, gpr2, base1, readmemb, 0);
   }
   else
   {
      mov_reg64_imm64(base2, (uint64_t) read_rdramb);
      shr_reg32_imm8(gpr1, 16);
      mov_reg64_preg64x8preg64(gpr1, gpr1, base1);
      cmp_reg64_reg64(gpr1, base2);
   }
   je_rj(0);
   jump_start_rel8();
#ifdef DYNAREC_CHECK_BASE_SIGN_EXTENSION
   patch_jump8(base_check);
#endif

   gencall_interp_flushed(gpr1, (native_type)cached_interpreter_table.LBU);
   mov_xreg32_m32rel(gpr1, (unsigned int *)dst->f.i.rt);
   jmp_imm_short(23);

   jump_end_rel8();
   mov_reg64_imm64(base1, (uint64_t) g_dev.ri.rdram.dram); // 10
   and_reg32_imm32(gpr2, 0x7FFFFF); // 6
   xor_reg8_imm8(gpr2, 3); // 4
   mov_reg32_preg64preg64(gpr1, gpr2, base1); // 3

   and_reg32_imm32(gpr1, 0xFF);
   set_register_state(gpr1, (unsigned int*)dst->f.i.rt, 1, 0);
#else
   free_all_registers();
   simplify_access();
   mov_eax_memoffs32((unsigned int *)dst->f.i.rs);
   add_eax_imm32((int)dst->f.i.immediate);
   mov_reg32_reg32(EBX, EAX);
   if(g_dev.r4300.recomp.fast_memory)
   {
      gencheck_rdram_load(0);
   }
   else
   {
      shr_reg32_imm8(EAX, 16);
      mov_reg32_preg32x4pimm32(EAX, EAX, (unsigned int)readmemb);
      cmp_reg32_imm32(EAX, (unsigned int)read_rdramb);
   }
   je_rj(46);

   mov_m32_imm32((unsigned int *)&PC, (unsigned int)(dst+1)); // 10
   mov_m32_reg32((unsigned int *)(&address), EBX); // 6
   mov_m32_imm32((unsigned int *)(&rdword), (unsigned int)dst->f.i.rt); // 10
   shr_reg32_imm8(EBX, 16); // 3
   mov_reg32_preg32x4pimm32(EBX, EBX, (unsigned int)readmemb); // 7
   call_reg32(EBX); // 2
   mov_reg32_m32(EAX, (unsigned int *)dst->f.i.rt); // 6
   jmp_imm_short(15); // 2

   and_reg32_imm32(EBX, 0x7FFFFF); // 6
   xor_reg8_imm8(BL, 3); // 3
   mov_reg32_preg32pimm32(EAX, EBX, (unsigned int)g_dev.ri.rdram.dram); // 6

   and_eax_imm32(0xFF);

   set_register_state(EAX, (unsigned int*)dst->f.i.rt, 1, 0);
#endif
#endif
}

void genlhu(void)
{
#ifdef INTERPRET_LHU
   gencallinterp((native_type)cached_interpreter_table.LHU, 0);
#else
#ifdef __x86_64__
#ifdef DYNAREC_CHECK_BASE_SIGN_EXTENSION
   unsigned int base_check;
#endif
   int gpr1, gpr2, base1, base2 = 0;
   unsigned int misaligned = 0;
   free_registers_move_start();
#ifdef DYNAREC_CHECK_BASE_SIGN_EXTENSION
   base_check = genbase_sign_check((unsigned int *)dst->f.i.rs);
#endif

   ld_register_alloc(&gpr1, &gpr2, &base1, &base2);

   mov_reg64_imm64(base1, (uint64_t) readmemh);
   if(g_dev.r4300.recomp.fast_memory)
   {
      gencheck_rdram_load_reg(gpr1, gpr2, base1, readmemh, 1);
   }
   else
   {
      test_reg32_imm32(gpr1, 1);
      jne_rj(0);
      misaligned = code_length;
      mov_reg64_imm64(base2, (uint64_t) read_rdramh);
      shr_reg32_imm8(gpr1, 16);
      mov_reg64_preg64x8preg64(gpr1, gpr1, base1);
      cmp_reg64_reg64(gpr1, base2);
   }
   je_rj(0);
   jump_start_rel8();
#ifdef DYNAREC_CHECK_BASE_SIGN_EXTENSION
   patch_jump8(base_check);
#endif
   if (!g_dev.r4300.recomp.fast_memory)
      patch_jump8(misaligned);

   gencall_interp_flushed(gpr1, (native_type)cached_interpreter_table.LHU);
   mov_xreg32_m32rel(gpr1, (unsigned int *)dst->f.i.rt);
   jmp_imm_short(23);

   jump_end_rel8();
   mov_reg64_imm64(base1, (uint64_t) g_dev.ri.rdram.dram); // 10
   and_reg32_imm32(gpr2, 0x7FFFFF); // 6
   xor_reg8_imm8(gpr2, 2); // 4
   mov_reg32_preg64preg64(gpr1, gpr2, base1); // 3

   and_reg32_imm32(gpr1, 0xFFFF);
   set_register_state(gpr1, (unsigned int*)dst->f.i.rt, 1, 0);
#else
   free_all_registers();
   simplify_access();
   mov_eax_memoffs32((unsigned int *)dst->f.i.rs);
   add_eax_imm32((int)dst->f.i.immediate);
   mov_reg32_reg32(EBX, EAX);
   if(g_dev.r4300.recomp.fast_memory)
   {
      gencheck_rdram_load(0);
   }
   else
   {
      shr_reg32_imm8(EAX, 16);
      mov_reg32_preg32x4pimm32(EAX, EAX, (unsigned int)readmemh);
      cmp_reg32_imm32(EAX, (unsigned int)read_rdramh);
   }
   je_rj(46);

   mov_m32_imm32((unsigned int *)&PC, (unsigned int)(dst+1)); // 10
   mov_m32_reg32((unsigned int *)(&address), EBX); // 6
   mov_m32_imm32((unsigned int *)(&rdword), (unsigned int)dst->f.i.rt); // 10
   shr_reg32_imm8(EBX, 16); // 3
   mov_reg32_preg32x4pimm32(EBX, EBX, (unsigned int)readmemh); // 7
   call_reg32(EBX); // 2
   mov_reg32_m32(EAX, (unsigned int *)dst->f.i.rt); // 6
   jmp_imm_short(15); // 2

   and_reg32_imm32(EBX, 0x7FFFFF); // 6
   xor_reg8_imm8(BL, 2); // 3
   mov_reg32_preg32pimm32(EAX, EBX, (unsigned int)g_dev.ri.rdram.dram); // 6

   and_eax_imm32(0xFFFF);

   set_register_state(EAX, (unsigned int*)dst->f.i.rt, 1, 0);
#endif
#endif
}

void genlwr(void)
{
   gencallinterp((native_type)cached_interpreter_table.LWR, 0);
}

void genlwu(void)
{
#ifdef INTERPRET_LWU
   gencallinterp((native_type)cached_interpreter_table.LWU, 0);
#else
#ifdef __x86_64__
#ifdef DYNAREC_CHECK_BASE_SIGN_EXTENSION
   unsigned int base_check;
#endif
   int gpr1, gpr2, base1, base2 = 0;
   unsigned int misaligned = 0;
   free_registers_move_start();
#ifdef DYNAREC_CHECK_BASE_SIGN_EXTENSION
   base_check = genbase_sign_check((unsigned int *)dst->f.i.rs);
#endif

   ld_register_alloc(&gpr1, &gpr2, &base1, &base2);

   mov_reg64_imm64(base1, (uint64_t) readmem);
   if(g_dev.r4300.recomp.fast_memory)
   {
      gencheck_rdram_load_reg(gpr1, gpr2, base1, readmem, 3);
   }
   else
   {
      test_reg32_imm32(gpr1, 3);
      jne_rj(0);
      misaligned = code_length;
      mov_reg64_imm64(base2, (uint64_t) read_rdram);
      shr_reg32_imm8(gpr1, 16);
      mov_reg64_preg64x8preg64(gpr1, gpr1, base1);
      cmp_reg64_reg64(gpr1, base2);
   }
   je_rj(0);
   jump_start_rel8();
#ifdef DYNAREC_CHECK_BASE_SIGN_EXTENSION
   patch_jump8(base_check);
#endif
   if (!g_dev.r4300.recomp.fast_memory)
      patch_jump8(misaligned);

   gencall_interp_flushed(gpr1, (native_type)cached_interpreter_table.LWU);
   mov_xreg32_m32rel(gpr1, (unsigned int *)dst->f.i.rt);
   jmp_imm_short(19);

   jump_end_rel8();
   mov_reg64_imm64(base1, (uint64_t) g_dev.ri.rdram.dram); // 10
   and_reg32_imm32(gpr2, 0x7FFFFF); // 6
   mov_reg32_preg64preg64(gpr1, gpr2, base1); // 3

   set_register_state(gpr1, (unsigned int*)dst->f.i.rt, 1, 1);
#else
   free_all_registers();
   simplify_access();
   mov_eax_memoffs32((unsigned int *)dst->f.i.rs);
   add_eax_imm32((int)dst->f.i.immediate);
   mov_reg32_reg32(EBX, EAX);
   if(g_dev.r4300.recomp.fast_memory)
   {
      gencheck_rdram_load(0);
   }
   else
   {
      shr_reg32_imm8(EAX, 16);
      mov_reg32_preg32x4pimm32(EAX, EAX, (unsigned int)readmem);
      cmp_reg32_imm32(EAX, (unsigned int)read_rdram);
   }
   je_rj(45);

   mov_m32_imm32((unsigned int *)(&PC), (unsigned int)(dst+1)); // 10
   mov_m32_reg32((unsigned int *)(&address), EBX); // 6
   mov_m32_imm32((unsigned int *)(&rdword), (unsigned int)dst->f.i.rt); // 10
   shr_reg32_imm8(EBX, 16); // 3
   mov_reg32_preg32x4pimm32(EBX, EBX, (unsigned int)readmem); // 7
   call_reg32(EBX); // 2
   mov_eax_memoffs32((unsigned int *)(dst->f.i.rt)); // 5
   jmp_imm_short(12); // 2

   and_reg32_imm32(EBX, 0x7FFFFF); // 6
   mov_reg32_preg32pimm32(EAX, EBX, (unsigned int)g_dev.ri.rdram.dram); // 6

   xor_reg32_reg32(EBX, EBX);

   set_64_register_state(EAX, EBX, (unsigned int*)dst->f.i.rt, 1);
#endif
#endif
}

void gensb(void)
{
#ifdef INTERPRET_SB
   gencallinterp((native_type)cached_interpreter_table.SB, 0);
#else
#ifdef __x86_64__
#ifdef DYNAREC_CHECK_BASE_SIGN_EXTENSION
   unsigned int base_check;
#endif
   free_registers_move_start();
#ifdef DYNAREC_CHECK_BASE_SIGN_EXTENSION
   base_check = genbase_sign_check((unsigned int *)dst->f.i.rs);
#endif

   mov_xreg8_m8rel(CL, (unsigned char *)dst->f.i.rt);
   mov_xreg32_m32rel(EAX, (unsigned int *)dst->f.i.rs);
   add_eax_imm32((int)dst->f.i.immediate);
   mov_reg32_reg32(EBX, EAX);
   mov_reg64_imm64(RSI, (uint64_t) writememb);
   if(g_dev.r4300.recomp.fast_memory)
   {
      gencheck_rdram_store(0);
   }
   else
   {
      mov_xreg64_m64rel(RDI, (uint64_t *)&g_dev.r4300.recomp.rdram_store_handler[0]);
      shr_reg32_imm8(EAX, 16);
      mov_reg64_preg64x8preg64(RAX, RAX, RSI);
      cmp_reg64_reg64(RAX, RDI);
   }
   je_rj(0);
   jump_start_rel8();
#ifdef DYNAREC_CHECK_BASE_SIGN_EXTENSION
   patch_jump8(base_check);
#endif

   gencall_interp_flushed(RAX, (native_type)cached_interpreter_table.SB);
   mov_xreg32_m32rel(EAX, (unsigned int *)(&address)); // 7
   jmp_imm_short(25); // 2
   jump_end_rel8();

   mov_reg64_imm64(RSI, (uint64_t) g_dev.ri.rdram.dram); // 10
   mov_reg32_reg32(EAX, EBX); // 2
   and_reg32_imm32(EBX, 0x7FFFFF); // 6
   xor_reg8_imm8(BL, 3); // 4
   mov_preg64preg64_reg8(RBX, RSI, CL); // 3

   gencheck_code_store();
#else
   free_all_registers();
   simplify_access();
   mov_reg8_m8(CL, (unsigned char *)dst->f.i.rt);
   mov_eax_memoffs32((unsigned int *)dst->f.i.rs);
   add_eax_imm32((int)dst->f.i.immediate);
   mov_reg32_reg32(EBX, EAX);
   if(g_dev.r4300.recomp.fast_memory)
   {
      gencheck_rdram_store(0);
   }
   else
   {
      shr_reg32_imm8(EAX, 16);
      mov_reg32_preg32x4pimm32(EAX, EAX, (unsigned int)writememb);
      cmp_reg32_imm32(EAX, (unsigned int)write_rdramb);
   }
   je_rj(41);

   mov_m32_imm32((unsigned int *)(&PC), (unsigned int)(dst+1)); // 10
   mov_m32_reg32((unsigned int *)(&address), EBX); // 6
   mov_m8_reg8((unsigned char *)(&cpu_byte), CL); // 6
   shr_reg32_imm8(EBX, 16); // 3
   mov_reg32_preg32x4pimm32(EBX, EBX, (unsigned int)writememb); // 7
   call_reg32(EBX); // 2
   mov_eax_memoffs32((unsigned int *)(&address)); // 5
   jmp_imm_short(17); // 2

   mov_reg32_reg32(EAX, EBX); // 2
   and_reg32_imm32(EBX, 0x7FFFFF); // 6
   xor_reg8_imm8(BL, 3); // 3
   mov_preg32pimm32_reg8(EBX, (unsigned int)g_dev.ri.rdram.dram, CL); // 6

   gencheck_code_store();
#endif
#endif
}

void gensh(void)
{
#ifdef INTERPRET_SH
   gencallinterp((native_type)cached_interpreter_table.SH, 0);
#else
#if defined(__x86_64__)
#ifdef DYNAREC_CHECK_BASE_SIGN_EXTENSION
   unsigned int base_check;
#endif
   unsigned int misaligned = 0;
   free_registers_move_start();
#ifdef DYNAREC_CHECK_BASE_SIGN_EXTENSION
   base_check = genbase_sign_check((unsigned int *)dst->f.i.rs);
#endif

   mov_xreg16_m16rel(CX, (unsigned short *)dst->f.i.rt);
   mov_xreg32_m32rel(EAX, (unsigned int *)dst->f.i.rs);
   add_eax_imm32((int)dst->f.i.immediate);
   mov_reg32_reg32(EBX, EAX);
   mov_reg64_imm64(RSI, (uint64_t) writememh);
   if(g_dev.r4300.recomp.fast_memory)
   {
      gencheck_rdram_store(1);
   }
   else
   {
      test_reg32_imm32(EAX, 1);
      jne_rj(0);
      misaligned = code_length;
      mov_xreg64_m64rel(RDI, (uint64_t *)&g_dev.r4300.recomp.rdram_store_handler[1]);
      shr_reg32_imm8(EAX, 16);
      mov_reg64_preg64x8preg64(RAX, RAX, RSI);
      cmp_reg64_reg64(RAX, RDI);
   }
   je_rj(0);
   jump_start_rel8();
#ifdef DYNAREC_CHECK_BASE_SIGN_EXTENSION
   patch_jump8(base_check);
#endif
   if (!g_dev.r4300.recomp.fast_memory)
      patch_jump8(misaligned);

   gencall_interp_flushed(RAX, (native_type)cached_interpreter_table.SH);
   mov_xreg32_m32rel(EAX, (unsigned int *)(&address)); // 7
   jmp_imm_short(26); // 2
   jump_end_rel8();

   mov_reg64_imm64(RSI, (uint64_t) g_dev.ri.rdram.dram); // 10
   mov_reg32_reg32(EAX, EBX); // 2
   and_reg32_imm32(EBX, 0x7FFFFF); // 6
   xor_reg8_imm8(BL, 2); // 4
   mov_preg64preg64_reg16(RBX, RSI, CX); // 4

   gencheck_code_store();
#else
   free_all_registers();
   simplify_access();
   mov_reg16_m16(CX, (unsigned short *)dst->f.i.rt);
   mov_eax_memoffs32((unsigned int *)dst->f.i.rs);
   add_eax_imm32((int)dst->f.i.immediate);
   mov_reg32_reg32(EBX, EAX);
   if(g_dev.r4300.recomp.fast_memory)
   {
      gencheck_rdram_store(0);
   }
   else
   {
      shr_reg32_imm8(EAX, 16);
      mov_reg32_preg32x4pimm32(EAX, EAX, (unsigned int)writememh);
      cmp_reg32_imm32(EAX, (unsigned int)write_rdramh);
   }
   je_rj(42);

   mov_m32_imm32((unsigned int *)(&PC), (unsigned int)(dst+1)); // 10
   mov_m32_reg32((unsigned int *)(&address), EBX); // 6
   mov_m16_reg16((unsigned short *)(&cpu_hword), CX); // 7
   shr_reg32_imm8(EBX, 16); // 3
   mov_reg32_preg32x4pimm32(EBX, EBX, (unsigned int)writememh); // 7
   call_reg32(EBX); // 2
   mov_eax_memoffs32((unsigned int *)(&address)); // 5
   jmp_imm_short(18); // 2

   mov_reg32_reg32(EAX, EBX); // 2
   and_reg32_imm32(EBX, 0x7FFFFF); // 6
   xor_reg8_imm8(BL, 2); // 3
   mov_preg32pimm32_reg16(EBX, (unsigned int)g_dev.ri.rdram.dram, CX); // 7

   gencheck_code_store();
#endif
#endif
}

void genswl(void)
{
   gencallinterp((native_type)cached_interpreter_table.SWL, 0);
}

void gensw(void)
{
#ifdef INTERPRET_SW
   gencallinterp((native_type)cached_interpreter_table.SW, 0);
#else
#ifdef __x86_64__
#ifdef DYNAREC_CHECK_BASE_SIGN_EXTENSION
   unsigned int base_check;
#endif
   unsigned int misaligned = 0;
#ifndef DYNAREC_CHECK_BASE_SIGN_EXTENSION
   if (!dst->reg_cache_infos.generic_word_access && !emitting_delay_slot &&
       direct_word_access_enabled() && near_register_file(g_dev.ri.rdram.dram) &&
       near_register_file(invalid_code)) {
      gen_direct_word_access(1, 0);
      return;
   }
#endif
   free_registers_move_start();
#ifdef DYNAREC_CHECK_BASE_SIGN_EXTENSION
   base_check = genbase_sign_check((unsigned int *)dst->f.i.rs);
#endif

   mov_xreg32_m32rel(ECX, (unsigned int *)dst->f.i.rt);
   mov_xreg32_m32rel(EAX, (unsigned int *)dst->f.i.rs);
   add_eax_imm32((int)dst->f.i.immediate);
   mov_reg32_reg32(EBX, EAX);
   mov_reg64_imm64(RSI, (uint64_t) writemem);
   if(g_dev.r4300.recomp.fast_memory)
   {
      gencheck_rdram_store(3);
   }
   else
   {
      test_reg32_imm32(EAX, 3);
      jne_rj(0);
      misaligned = code_length;
      mov_xreg64_m64rel(RDI, (uint64_t *)&g_dev.r4300.recomp.rdram_store_handler[2]);
      shr_reg32_imm8(EAX, 16);
      mov_reg64_preg64x8preg64(RAX, RAX, RSI);
      cmp_reg64_reg64(RAX, RDI);
   }
   je_rj(0);
   jump_start_rel8();
#ifdef DYNAREC_CHECK_BASE_SIGN_EXTENSION
   patch_jump8(base_check);
#endif
   if (!g_dev.r4300.recomp.fast_memory)
      patch_jump8(misaligned);

   gencall_interp_flushed(RAX, (native_type)cached_interpreter_table.SW);
   mov_xreg32_m32rel(EAX, (unsigned int *)(&address)); // 7
   jmp_imm_short(21); // 2
   jump_end_rel8();

   mov_reg64_imm64(RSI, (uint64_t) g_dev.ri.rdram.dram); // 10
   mov_reg32_reg32(EAX, EBX); // 2
   and_reg32_imm32(EBX, 0x7FFFFF); // 6
   mov_preg64preg64_reg32(RBX, RSI, ECX); // 3

   gencheck_code_store();
#else
   free_all_registers();
   simplify_access();
   mov_reg32_m32(ECX, (unsigned int *)dst->f.i.rt);
   mov_eax_memoffs32((unsigned int *)dst->f.i.rs);
   add_eax_imm32((int)dst->f.i.immediate);
   mov_reg32_reg32(EBX, EAX);
   if(g_dev.r4300.recomp.fast_memory)
   {
      gencheck_rdram_store(0);
   }
   else
   {
      shr_reg32_imm8(EAX, 16);
      mov_reg32_preg32x4pimm32(EAX, EAX, (unsigned int)writemem);
      cmp_reg32_imm32(EAX, (unsigned int)write_rdram);
   }
   je_rj(41);

   mov_m32_imm32((unsigned int *)(&PC), (unsigned int)(dst+1)); // 10
   mov_m32_reg32((unsigned int *)(&address), EBX); // 6
   mov_m32_reg32((unsigned int *)(&cpu_word), ECX); // 6
   shr_reg32_imm8(EBX, 16); // 3
   mov_reg32_preg32x4pimm32(EBX, EBX, (unsigned int)writemem); // 7
   call_reg32(EBX); // 2
   mov_eax_memoffs32((unsigned int *)(&address)); // 5
   jmp_imm_short(14); // 2

   mov_reg32_reg32(EAX, EBX); // 2
   and_reg32_imm32(EBX, 0x7FFFFF); // 6
   mov_preg32pimm32_reg32(EBX, (unsigned int)g_dev.ri.rdram.dram, ECX); // 6

   gencheck_code_store();
#endif
#endif
}

void gensdl(void)
{
   gencallinterp((native_type)cached_interpreter_table.SDL, 0);
}

void gensdr(void)
{
   gencallinterp((native_type)cached_interpreter_table.SDR, 0);
}

void genswr(void)
{
   gencallinterp((native_type)cached_interpreter_table.SWR, 0);
}

#ifndef __x86_64__
/* LWC1's slow path. The read handlers store a zero-extended 64-bit value
 * through rdword, so rdword must not point at the 32-bit FPR slot: the upper
 * half would overwrite the neighbouring single register (FR=0) or the upper
 * half of a double (FR=1). As the interpreter does, read into a temporary and
 * leave the register alone when the access raised an exception. */
static float *lwc1_target;

static void lwc1_slow(void)
{
   uint64_t value;
   rdword = &value;
   readmem[address >> 16]();
   if (address)
      *(uint32_t *)lwc1_target = (uint32_t)value;
}
#endif

void genlwc1(void)
{
#ifdef INTERPRET_LWC1
   gencallinterp((native_type)cached_interpreter_table.LWC1, 0);
#else
#if defined(__x86_64__) && !defined(DYNAREC_CHECK_BASE_SIGN_EXTENSION)
   if (!dst->reg_cache_infos.generic_word_access && !emitting_delay_slot &&
       direct_word_access_enabled() && near_register_file(g_dev.ri.rdram.dram))
   {
      gen_direct_word_access(0, 1);
      return;
   }
#endif
   gencheck_cop1_unusable();

#ifdef __x86_64__
#ifdef DYNAREC_CHECK_BASE_SIGN_EXTENSION
   unsigned int base_check;
#endif
   unsigned int misaligned = 0;
#ifdef DYNAREC_CHECK_BASE_SIGN_EXTENSION
   base_check = genbase_sign_check((unsigned int *)&reg[dst->f.lf.base]);
#endif
   mov_xreg32_m32rel(EAX, (unsigned int *)(&reg[dst->f.lf.base]));
   add_eax_imm32((int)dst->f.lf.offset);
   mov_reg32_reg32(EBX, EAX);
   mov_reg64_imm64(RSI, (uint64_t) readmem);
   if(g_dev.r4300.recomp.fast_memory)
   {
      gencheck_rdram_load(3);
   }
   else
   {
      test_reg32_imm32(EAX, 3);
      jne_rj(0);
      misaligned = code_length;
      mov_reg64_imm64(RDI, (uint64_t) read_rdram);
      shr_reg32_imm8(EAX, 16);
      mov_reg64_preg64x8preg64(RAX, RAX, RSI);
      cmp_reg64_reg64(RAX, RDI);
   }
   je_rj(0);
   jump_start_rel8();
#ifdef DYNAREC_CHECK_BASE_SIGN_EXTENSION
   patch_jump8(base_check);
#endif
   if (!g_dev.r4300.recomp.fast_memory)
      patch_jump8(misaligned);

   gencall_interp_flushed(RAX, (native_type)cached_interpreter_table.LWC1);
   jmp_imm_short(28); // 2
   jump_end_rel8();

   mov_reg64_imm64(RSI, (uint64_t) g_dev.ri.rdram.dram); // 10
   and_reg32_imm32(EBX, 0x7FFFFF); // 6
   mov_reg32_preg64preg64(EAX, RBX, RSI); // 3
   mov_xreg64_m64rel(RBX, (uint64_t *)(&reg_cop1_simple[dst->f.lf.ft])); // 7
   mov_preg64_reg32(RBX, EAX); // 2
#else
   unsigned int inline_load, done;

   mov_eax_memoffs32((unsigned int *)(&reg[dst->f.lf.base]));
   add_eax_imm32((int)dst->f.lf.offset);
   mov_reg32_reg32(EBX, EAX);
   if(g_dev.r4300.recomp.fast_memory)
   {
      gencheck_rdram_load(0);
   }
   else
   {
      shr_reg32_imm8(EAX, 16);
      mov_reg32_preg32x4pimm32(EAX, EAX, (unsigned int)readmem);
      cmp_reg32_imm32(EAX, (unsigned int)read_rdram);
   }
   je_rj(0);
   inline_load = code_length;

   mov_m32_imm32((unsigned int *)(&PC), (unsigned int)(dst+1));
   mov_m32_reg32((unsigned int *)(&address), EBX);
   mov_reg32_m32(EDX, (unsigned int*)(&reg_cop1_simple[dst->f.lf.ft]));
   mov_m32_reg32((unsigned int *)(&lwc1_target), EDX);
   mov_reg32_imm32(EAX, (unsigned int)lwc1_slow);
   call_reg32(EAX);
   jmp_imm_short(0);
   done = code_length;

   patch_jump8(inline_load);
   and_reg32_imm32(EBX, 0x7FFFFF);
   mov_reg32_preg32pimm32(EAX, EBX, (unsigned int)g_dev.ri.rdram.dram);
   mov_reg32_m32(EBX, (unsigned int*)(&reg_cop1_simple[dst->f.lf.ft]));
   mov_preg32_reg32(EBX, EAX);
   patch_jump8(done);
#endif
#endif
}

void genldc1(void)
{
#ifdef INTERPRET_LDC1
   gencallinterp((native_type)cached_interpreter_table.LDC1, 0);
#else
   gencheck_cop1_unusable();

#ifdef __x86_64__
#ifdef DYNAREC_CHECK_BASE_SIGN_EXTENSION
   unsigned int base_check;
#endif
   unsigned int misaligned = 0;
#ifdef DYNAREC_CHECK_BASE_SIGN_EXTENSION
   base_check = genbase_sign_check((unsigned int *)&reg[dst->f.lf.base]);
#endif
   mov_xreg32_m32rel(EAX, (unsigned int *)(&reg[dst->f.lf.base]));
   add_eax_imm32((int)dst->f.lf.offset);
   mov_reg32_reg32(EBX, EAX);
   mov_reg64_imm64(RSI, (uint64_t) readmemd);
   if(g_dev.r4300.recomp.fast_memory)
   {
      gencheck_rdram_load(7);
   }
   else
   {
      test_reg32_imm32(EAX, 7);
      jne_rj(0);
      misaligned = code_length;
      mov_reg64_imm64(RDI, (uint64_t) read_rdramd);
      shr_reg32_imm8(EAX, 16);
      mov_reg64_preg64x8preg64(RAX, RAX, RSI);
      cmp_reg64_reg64(RAX, RDI);
   }
   je_rj(0);
   jump_start_rel8();
#ifdef DYNAREC_CHECK_BASE_SIGN_EXTENSION
   patch_jump8(base_check);
#endif
   if (!g_dev.r4300.recomp.fast_memory)
      patch_jump8(misaligned);

   gencall_interp_flushed(RAX, (native_type)cached_interpreter_table.LDC1);
   jmp_imm_short(39); // 2
   jump_end_rel8();

   mov_reg64_imm64(RSI, (uint64_t) g_dev.ri.rdram.dram); // 10
   and_reg32_imm32(EBX, 0x7FFFFF); // 6
   mov_reg64_preg64preg64(RAX, RBX, RSI); // 4
   mov_xreg64_m64rel(RBX, (uint64_t *)(&reg_cop1_double[dst->f.lf.ft])); // 7
   mov_preg64pimm32_reg32(RBX, 4, EAX); // 6
   shr_reg64_imm8(RAX, 32); // 4
   mov_preg64_reg32(RBX, EAX); // 2
#else
   mov_eax_memoffs32((unsigned int *)(&reg[dst->f.lf.base]));
   add_eax_imm32((int)dst->f.lf.offset);
   mov_reg32_reg32(EBX, EAX);
   if(g_dev.r4300.recomp.fast_memory)
   {
      gencheck_rdram_load(0);
   }
   else
   {
      shr_reg32_imm8(EAX, 16);
      mov_reg32_preg32x4pimm32(EAX, EAX, (unsigned int)readmemd);
      cmp_reg32_imm32(EAX, (unsigned int)read_rdramd);
   }
   je_rj(42);

   mov_m32_imm32((unsigned int *)(&PC), (unsigned int)(dst+1)); // 10
   mov_m32_reg32((unsigned int *)(&address), EBX); // 6
   mov_reg32_m32(EDX, (unsigned int*)(&reg_cop1_double[dst->f.lf.ft])); // 6
   mov_m32_reg32((unsigned int *)(&rdword), EDX); // 6
   shr_reg32_imm8(EBX, 16); // 3
   mov_reg32_preg32x4pimm32(EBX, EBX, (unsigned int)readmemd); // 7
   call_reg32(EBX); // 2
   jmp_imm_short(32); // 2

   and_reg32_imm32(EBX, 0x7FFFFF); // 6
   mov_reg32_preg32pimm32(EAX, EBX, ((unsigned int)g_dev.ri.rdram.dram)+4); // 6
   mov_reg32_preg32pimm32(ECX, EBX, ((unsigned int)g_dev.ri.rdram.dram)); // 6
   mov_reg32_m32(EBX, (unsigned int*)(&reg_cop1_double[dst->f.lf.ft])); // 6
   mov_preg32_reg32(EBX, EAX); // 2
   mov_preg32pimm32_reg32(EBX, 4, ECX); // 6
#endif
#endif
}

void genld(void)
{
#if defined(INTERPRET_LD) || !defined(__x86_64__)
   gencallinterp((native_type)cached_interpreter_table.LD, 0);
#else
#ifdef DYNAREC_CHECK_BASE_SIGN_EXTENSION
   unsigned int base_check;
#endif
   unsigned int misaligned = 0;
   free_registers_move_start();
#ifdef DYNAREC_CHECK_BASE_SIGN_EXTENSION
   base_check = genbase_sign_check((unsigned int *)dst->f.i.rs);
#endif

   mov_xreg32_m32rel(EAX, (unsigned int *)dst->f.i.rs);
   add_eax_imm32((int)dst->f.i.immediate);
   mov_reg32_reg32(EBX, EAX);
   mov_reg64_imm64(RSI, (uint64_t) readmemd);
   if(g_dev.r4300.recomp.fast_memory)
   {
      gencheck_rdram_load(7);
   }
   else
   {
      test_reg32_imm32(EAX, 7);
      jne_rj(0);
      misaligned = code_length;
      mov_reg64_imm64(RDI, (uint64_t) read_rdramd);
      shr_reg32_imm8(EAX, 16);
      mov_reg64_preg64x8preg64(RAX, RAX, RSI);
      cmp_reg64_reg64(RAX, RDI);
   }
   je_rj(0);
   jump_start_rel8();
#ifdef DYNAREC_CHECK_BASE_SIGN_EXTENSION
   patch_jump8(base_check);
#endif
   if (!g_dev.r4300.recomp.fast_memory)
      patch_jump8(misaligned);

   gencall_interp_flushed(RAX, (native_type)cached_interpreter_table.LD);
   mov_xreg64_m64rel(RAX, (uint64_t *)(dst->f.i.rt)); // 7
   jmp_imm_short(33); // 2
   jump_end_rel8();

   mov_reg64_imm64(RSI, (uint64_t) g_dev.ri.rdram.dram); // 10
   and_reg32_imm32(EBX, 0x7FFFFF); // 6

   mov_reg32_preg64preg64(EAX, RBX, RSI); // 3
   mov_reg32_preg64preg64pimm32(EBX, RBX, RSI, 4); // 7
   shl_reg64_imm8(RAX, 32); // 4
   or_reg64_reg64(RAX, RBX); // 3

   set_register_state(RAX, (unsigned int*)dst->f.i.rt, 1, 1);
#endif
}

void genswc1(void)
{
#ifdef INTERPRET_SWC1
   gencallinterp((native_type)cached_interpreter_table.SWC1, 0);
#else
#if defined(__x86_64__) && !defined(DYNAREC_CHECK_BASE_SIGN_EXTENSION)
   if (!dst->reg_cache_infos.generic_word_access && !emitting_delay_slot &&
       direct_word_access_enabled() && near_register_file(g_dev.ri.rdram.dram) &&
       near_register_file(invalid_code))
   {
      gen_direct_word_access(1, 1);
      return;
   }
#endif
   gencheck_cop1_unusable();

#ifdef __x86_64__
#ifdef DYNAREC_CHECK_BASE_SIGN_EXTENSION
   unsigned int base_check;
#endif
   unsigned int misaligned = 0;
#ifdef DYNAREC_CHECK_BASE_SIGN_EXTENSION
   base_check = genbase_sign_check((unsigned int *)&reg[dst->f.lf.base]);
#endif
   mov_xreg64_m64rel(RDX, (uint64_t *)(&reg_cop1_simple[dst->f.lf.ft]));
   mov_reg32_preg64(ECX, RDX);
   mov_xreg32_m32rel(EAX, (unsigned int *)(&reg[dst->f.lf.base]));
   add_eax_imm32((int)dst->f.lf.offset);
   mov_reg32_reg32(EBX, EAX);
   mov_reg64_imm64(RSI, (uint64_t) writemem);
   if(g_dev.r4300.recomp.fast_memory)
   {
      gencheck_rdram_store(3);
   }
   else
   {
      test_reg32_imm32(EAX, 3);
      jne_rj(0);
      misaligned = code_length;
      mov_xreg64_m64rel(RDI, (uint64_t *)&g_dev.r4300.recomp.rdram_store_handler[2]);
      shr_reg32_imm8(EAX, 16);
      mov_reg64_preg64x8preg64(RAX, RAX, RSI);
      cmp_reg64_reg64(RAX, RDI);
   }
   je_rj(0);
   jump_start_rel8();
#ifdef DYNAREC_CHECK_BASE_SIGN_EXTENSION
   patch_jump8(base_check);
#endif
   if (!g_dev.r4300.recomp.fast_memory)
      patch_jump8(misaligned);

   gencall_interp_flushed(RAX, (native_type)cached_interpreter_table.SWC1);
   mov_xreg32_m32rel(EAX, (unsigned int *)(&address)); // 7
   jmp_imm_short(21); // 2
   jump_end_rel8();

   mov_reg64_imm64(RSI, (uint64_t) g_dev.ri.rdram.dram); // 10
   mov_reg32_reg32(EAX, EBX); // 2
   and_reg32_imm32(EBX, 0x7FFFFF); // 6
   mov_preg64preg64_reg32(RBX, RSI, ECX); // 3

   gencheck_code_store();
#else
   mov_reg32_m32(EDX, (unsigned int*)(&reg_cop1_simple[dst->f.lf.ft]));
   mov_reg32_preg32(ECX, EDX);
   mov_eax_memoffs32((unsigned int *)(&reg[dst->f.lf.base]));
   add_eax_imm32((int)dst->f.lf.offset);
   mov_reg32_reg32(EBX, EAX);
   if(g_dev.r4300.recomp.fast_memory)
   {
      gencheck_rdram_store(0);
   }
   else
   {
      shr_reg32_imm8(EAX, 16);
      mov_reg32_preg32x4pimm32(EAX, EAX, (unsigned int)writemem);
      cmp_reg32_imm32(EAX, (unsigned int)write_rdram);
   }
   je_rj(41);

   mov_m32_imm32((unsigned int *)(&PC), (unsigned int)(dst+1)); // 10
   mov_m32_reg32((unsigned int *)(&address), EBX); // 6
   mov_m32_reg32((unsigned int *)(&cpu_word), ECX); // 6
   shr_reg32_imm8(EBX, 16); // 3
   mov_reg32_preg32x4pimm32(EBX, EBX, (unsigned int)writemem); // 7
   call_reg32(EBX); // 2
   mov_eax_memoffs32((unsigned int *)(&address)); // 5
   jmp_imm_short(14); // 2

   mov_reg32_reg32(EAX, EBX); // 2
   and_reg32_imm32(EBX, 0x7FFFFF); // 6
   mov_preg32pimm32_reg32(EBX, (unsigned int)g_dev.ri.rdram.dram, ECX); // 6

   gencheck_code_store();
#endif
#endif
}

void gensdc1(void)
{
#ifdef INTERPRET_SDC1
   gencallinterp((native_type)cached_interpreter_table.SDC1, 0);
#else
   gencheck_cop1_unusable();

#ifdef __x86_64__
#ifdef DYNAREC_CHECK_BASE_SIGN_EXTENSION
   unsigned int base_check;
#endif
   unsigned int misaligned = 0;
#ifdef DYNAREC_CHECK_BASE_SIGN_EXTENSION
   base_check = genbase_sign_check((unsigned int *)&reg[dst->f.lf.base]);
#endif
   mov_xreg64_m64rel(RSI, (uint64_t *)(&reg_cop1_double[dst->f.lf.ft]));
   mov_reg32_preg64(ECX, RSI);
   mov_reg32_preg64pimm32(EDX, RSI, 4);
   mov_xreg32_m32rel(EAX, (unsigned int *)(&reg[dst->f.lf.base]));
   add_eax_imm32((int)dst->f.lf.offset);
   mov_reg32_reg32(EBX, EAX);
   mov_reg64_imm64(RSI, (uint64_t) writememd);
   if(g_dev.r4300.recomp.fast_memory)
   {
      gencheck_rdram_store(7);
   }
   else
   {
      test_reg32_imm32(EAX, 7);
      jne_rj(0);
      misaligned = code_length;
      mov_xreg64_m64rel(RDI, (uint64_t *)&g_dev.r4300.recomp.rdram_store_handler[3]);
      shr_reg32_imm8(EAX, 16);
      mov_reg64_preg64x8preg64(RAX, RAX, RSI);
      cmp_reg64_reg64(RAX, RDI);
   }
   je_rj(0);
   jump_start_rel8();
#ifdef DYNAREC_CHECK_BASE_SIGN_EXTENSION
   patch_jump8(base_check);
#endif
   if (!g_dev.r4300.recomp.fast_memory)
      patch_jump8(misaligned);

   gencall_interp_flushed(RAX, (native_type)cached_interpreter_table.SDC1);
   mov_xreg32_m32rel(EAX, (unsigned int *)(&address)); // 7
   jmp_imm_short(28); // 2
   jump_end_rel8();

   mov_reg64_imm64(RSI, (uint64_t) g_dev.ri.rdram.dram); // 10
   mov_reg32_reg32(EAX, EBX); // 2
   and_reg32_imm32(EBX, 0x7FFFFF); // 6
   mov_preg64preg64pimm32_reg32(RBX, RSI, 4, ECX); // 7
   mov_preg64preg64_reg32(RBX, RSI, EDX); // 3

   gencheck_code_store_dword();
#else
   mov_reg32_m32(ESI, (unsigned int*)(&reg_cop1_double[dst->f.lf.ft]));
   mov_reg32_preg32(ECX, ESI);
   mov_reg32_preg32pimm32(EDX, ESI, 4);
   mov_eax_memoffs32((unsigned int *)(&reg[dst->f.lf.base]));
   add_eax_imm32((int)dst->f.lf.offset);
   mov_reg32_reg32(EBX, EAX);
   if(g_dev.r4300.recomp.fast_memory)
   {
      gencheck_rdram_store(0);
   }
   else
   {
      shr_reg32_imm8(EAX, 16);
      mov_reg32_preg32x4pimm32(EAX, EAX, (unsigned int)writememd);
      cmp_reg32_imm32(EAX, (unsigned int)write_rdramd);
   }
   je_rj(47);

   mov_m32_imm32((unsigned int *)(&PC), (unsigned int)(dst+1)); // 10
   mov_m32_reg32((unsigned int *)(&address), EBX); // 6
   mov_m32_reg32((unsigned int *)(&cpu_dword), ECX); // 6
   mov_m32_reg32((unsigned int *)(&cpu_dword)+1, EDX); // 6
   shr_reg32_imm8(EBX, 16); // 3
   mov_reg32_preg32x4pimm32(EBX, EBX, (unsigned int)writememd); // 7
   call_reg32(EBX); // 2
   mov_eax_memoffs32((unsigned int *)(&address)); // 5
   jmp_imm_short(20); // 2

   mov_reg32_reg32(EAX, EBX); // 2
   and_reg32_imm32(EBX, 0x7FFFFF); // 6
   mov_preg32pimm32_reg32(EBX, ((unsigned int)g_dev.ri.rdram.dram)+4, ECX); // 6
   mov_preg32pimm32_reg32(EBX, ((unsigned int)g_dev.ri.rdram.dram)+0, EDX); // 6

   gencheck_code_store_dword();
#endif
#endif
}

void gensd(void)
{
#ifdef INTERPRET_SD
   gencallinterp((native_type)cached_interpreter_table.SD, 0);
#else

#ifdef __x86_64__
#ifdef DYNAREC_CHECK_BASE_SIGN_EXTENSION
   unsigned int base_check;
#endif
   unsigned int misaligned = 0;
   free_registers_move_start();
#ifdef DYNAREC_CHECK_BASE_SIGN_EXTENSION
   base_check = genbase_sign_check((unsigned int *)dst->f.i.rs);
#endif

   mov_xreg32_m32rel(ECX, (unsigned int *)dst->f.i.rt);
   mov_xreg32_m32rel(EDX, ((unsigned int *)dst->f.i.rt)+1);
   mov_xreg32_m32rel(EAX, (unsigned int *)dst->f.i.rs);
   add_eax_imm32((int)dst->f.i.immediate);
   mov_reg32_reg32(EBX, EAX);
   mov_reg64_imm64(RSI, (uint64_t) writememd);
   if(g_dev.r4300.recomp.fast_memory)
   {
      gencheck_rdram_store(7);
   }
   else
   {
      test_reg32_imm32(EAX, 7);
      jne_rj(0);
      misaligned = code_length;
      mov_xreg64_m64rel(RDI, (uint64_t *)&g_dev.r4300.recomp.rdram_store_handler[3]);
      shr_reg32_imm8(EAX, 16);
      mov_reg64_preg64x8preg64(RAX, RAX, RSI);
      cmp_reg64_reg64(RAX, RDI);
   }
   je_rj(0);
   jump_start_rel8();
#ifdef DYNAREC_CHECK_BASE_SIGN_EXTENSION
   patch_jump8(base_check);
#endif
   if (!g_dev.r4300.recomp.fast_memory)
      patch_jump8(misaligned);

   gencall_interp_flushed(RAX, (native_type)cached_interpreter_table.SD);
   mov_xreg32_m32rel(EAX, (unsigned int *)(&address)); // 7
   jmp_imm_short(28); // 2
   jump_end_rel8();

   mov_reg64_imm64(RSI, (uint64_t) g_dev.ri.rdram.dram); // 10
   mov_reg32_reg32(EAX, EBX); // 2
   and_reg32_imm32(EBX, 0x7FFFFF); // 6
   mov_preg64preg64pimm32_reg32(RBX, RSI, 4, ECX); // 7
   mov_preg64preg64_reg32(RBX, RSI, EDX); // 3

   gencheck_code_store_dword();
#else
   free_all_registers();
   simplify_access();

   mov_reg32_m32(ECX, (unsigned int *)dst->f.i.rt);
   mov_reg32_m32(EDX, ((unsigned int *)dst->f.i.rt)+1);
   mov_eax_memoffs32((unsigned int *)dst->f.i.rs);
   add_eax_imm32((int)dst->f.i.immediate);
   mov_reg32_reg32(EBX, EAX);
   if(g_dev.r4300.recomp.fast_memory)
   {
      gencheck_rdram_store(0);
   }
   else
   {
      shr_reg32_imm8(EAX, 16);
      mov_reg32_preg32x4pimm32(EAX, EAX, (unsigned int)writememd);
      cmp_reg32_imm32(EAX, (unsigned int)write_rdramd);
   }
   je_rj(47);

   mov_m32_imm32((unsigned int *)(&PC), (unsigned int)(dst+1)); // 10
   mov_m32_reg32((unsigned int *)(&address), EBX); // 6
   mov_m32_reg32((unsigned int *)(&cpu_dword), ECX); // 6
   mov_m32_reg32((unsigned int *)(&cpu_dword)+1, EDX); // 6
   shr_reg32_imm8(EBX, 16); // 3
   mov_reg32_preg32x4pimm32(EBX, EBX, (unsigned int)writememd); // 7
   call_reg32(EBX); // 2
   mov_eax_memoffs32((unsigned int *)(&address)); // 5
   jmp_imm_short(20); // 2

   mov_reg32_reg32(EAX, EBX); // 2
   and_reg32_imm32(EBX, 0x7FFFFF); // 6
   mov_preg32pimm32_reg32(EBX, ((unsigned int)g_dev.ri.rdram.dram)+4, ECX); // 6
   mov_preg32pimm32_reg32(EBX, ((unsigned int)g_dev.ri.rdram.dram)+0, EDX); // 6

   gencheck_code_store_dword();
#endif
#endif
}

void genll(void)
{
   gencallinterp((native_type)cached_interpreter_table.LL, 0);
}

void gensc(void)
{
   gencallinterp((native_type)cached_interpreter_table.SC, 0);
}

static const unsigned int precomp_instr_size = sizeof(struct precomp_instr);

/* Multiply/Divide instructions */

void gensll(void)
{
#ifdef INTERPRET_SLL
   gencallinterp((native_type)cached_interpreter_table.SLL, 0);
#else
#ifdef __x86_64__
   int rt = allocate_register_32((unsigned int *)dst->f.r.rt);
   int rd = allocate_register_32_w((unsigned int *)dst->f.r.rd);
#else
   int rt = allocate_register((unsigned int *)dst->f.r.rt);
   int rd = allocate_register_w((unsigned int *)dst->f.r.rd);
#endif

   mov_reg32_reg32(rd, rt);
   shl_reg32_imm8(rd, dst->f.r.sa);
#endif
}

void gensrl(void)
{
#ifdef INTERPRET_SRL
   gencallinterp((native_type)cached_interpreter_table.SRL, 0);
#else
#ifdef __x86_64__
   int rt = allocate_register_32((unsigned int *)dst->f.r.rt);
   int rd = allocate_register_32_w((unsigned int *)dst->f.r.rd);
#else
   int rt = allocate_register((unsigned int *)dst->f.r.rt);
   int rd = allocate_register_w((unsigned int *)dst->f.r.rd);
#endif

   mov_reg32_reg32(rd, rt);
   shr_reg32_imm8(rd, dst->f.r.sa);
#endif
}

void gensra(void)
{
#if defined(INTERPRET_SRA) || !defined(__x86_64__)
   gencallinterp((native_type)cached_interpreter_table.SRA, 0);
#else
   int rt = allocate_register_64((uint64_t *)dst->f.r.rt);
   int rd = allocate_register_64_w((uint64_t *)dst->f.r.rd);

   mov_reg64_reg64(rd, rt);
   sar_reg64_imm8(rd, dst->f.r.sa);
   movsxd_reg64_reg32(rd, rd);
#endif
}

void gensllv(void)
{
#ifdef INTERPRET_SLLV
   gencallinterp((native_type)cached_interpreter_table.SLLV, 0);
#else
   int rt, rd;
#ifdef __x86_64__
   allocate_register_32_manually(ECX, (unsigned int *)dst->f.r.rs);

   rt = allocate_register_32((unsigned int *)dst->f.r.rt);
   rd = allocate_register_32_w((unsigned int *)dst->f.r.rd);
#else
   allocate_register_manually(ECX, (unsigned int *)dst->f.r.rs);

   rt = allocate_register((unsigned int *)dst->f.r.rt);
   rd = allocate_register_w((unsigned int *)dst->f.r.rd);
#endif

   if (rd != ECX)
   {
      mov_reg32_reg32(rd, rt);
      shl_reg32_cl(rd);
   }
   else
   {
      int temp = lru_register();
      free_register(temp);
      mov_reg32_reg32(temp, rt);
      shl_reg32_cl(temp);
      mov_reg32_reg32(rd, temp);
   }
#endif
}

void gensrlv(void)
{
#ifdef INTERPRET_SRLV
   gencallinterp((native_type)cached_interpreter_table.SRLV, 0);
#else
   int rt, rd;
#ifdef __x86_64__
   allocate_register_32_manually(ECX, (unsigned int *)dst->f.r.rs);

   rt = allocate_register_32((unsigned int *)dst->f.r.rt);
   rd = allocate_register_32_w((unsigned int *)dst->f.r.rd);
#else
   allocate_register_manually(ECX, (unsigned int *)dst->f.r.rs);

   rt = allocate_register((unsigned int *)dst->f.r.rt);
   rd = allocate_register_w((unsigned int *)dst->f.r.rd);
#endif

   if (rd != ECX)
   {
      mov_reg32_reg32(rd, rt);
      shr_reg32_cl(rd);
   }
   else
   {
      int temp = lru_register();
      free_register(temp);
      mov_reg32_reg32(temp, rt);
      shr_reg32_cl(temp);
      mov_reg32_reg32(rd, temp);
   }
#endif
}

void gensrav(void)
{
#if defined(INTERPRET_SRAV) || !defined(__x86_64__)
   gencallinterp((native_type)cached_interpreter_table.SRAV, 0);
#else
   int rt, rd;
   allocate_register_32_manually(ECX, (unsigned int *)dst->f.r.rs);

   rt = allocate_register_64((uint64_t *)dst->f.r.rt);
   rd = allocate_register_64_w((uint64_t *)dst->f.r.rd);

   if (rd != ECX)
   {
      mov_reg64_reg64(rd, rt);
      /* A 64-bit host shift uses six count bits; SRAV uses only five.
       * Flush the cached source before masking its scratch copy in ECX. */
      free_register(ECX);
      and_reg32_imm32(ECX, 0x1F);
      sar_reg64_cl(rd);
      movsxd_reg64_reg32(rd, rd);
   }
   else
   {
      int temp = lru_register();
      free_register(temp);
      mov_reg64_reg64(temp, rt);
      and_reg32_imm32(ECX, 0x1F);
      sar_reg64_cl(temp);
      movsxd_reg64_reg32(rd, temp);
   }
#endif
}

void genjr(void)
{
#ifdef INTERPRET_JR
   gencallinterp((native_type)cached_interpreter_table.JR, 1);
#else
#ifdef __x86_64__
   unsigned int diff = (unsigned int) offsetof(struct precomp_instr, local_addr);
   unsigned int diff_need = (unsigned int) offsetof(struct precomp_instr, reg_cache_infos.need_map);
   unsigned int diff_wrap = (unsigned int) offsetof(struct precomp_instr, reg_cache_infos.jump_wrapper);

   if ((dst->addr & 0xFFF) == 0xFFC||no_compiled_jump)
   {
      gencallinterp((native_type)cached_interpreter_table.JR, 1);
      return;
   }

   free_registers_move_start();

   mov_xreg32_m32rel(EAX, (unsigned int *)dst->f.i.rs);
   mov_m32rel_xreg32((unsigned int *)&local_rs, EAX);

   gendelayslot();

   mov_xreg32_m32rel(EAX, (unsigned int *)&local_rs);
   mov_m32rel_xreg32((unsigned int *)&last_addr, EAX);

   gencheck_interrupt_reg();

   mov_xreg32_m32rel(EAX, (unsigned int *)&local_rs);
   mov_reg32_reg32(EBX, EAX);
   /* An unaligned target fails the same-page test (bits 1:0 kept) and
    * reaches jump_to_func, which raises the fetch address error. */
   and_eax_imm32(0xFFFFF003);
   cmp_eax_imm32(dst_block->start & 0xFFFFF000);
   je_near_rj(0);

   jump_start_rel32();

   mov_m32rel_xreg32(&jump_to_address, EBX);
   mov_reg64_imm64(RAX, (uint64_t) (dst+1));
   mov_m64rel_xreg64((uint64_t *)(&PC), RAX);
   mov_reg64_imm64(RAX, (uint64_t) jump_to_func);
   call_reg64(RAX);  /* will never return from call */

   jump_end_rel32();

   mov_reg64_imm64(RSI, (uint64_t) dst_block->block);
   mov_reg32_reg32(EAX, EBX);
   sub_eax_imm32(dst_block->start);
   shr_reg32_imm8(EAX, 2);
   mul_m32rel((unsigned int *)(&precomp_instr_size));

   mov_reg32_preg64preg64pimm32(EBX, RAX, RSI, diff_need);
   cmp_reg32_imm32(EBX, 1);
   jne_rj(11);

   add_reg32_imm32(EAX, diff_wrap); // 6
   add_reg64_reg64(RAX, RSI); // 3
   jmp_reg64(RAX); // 2

   mov_reg32_preg64preg64pimm32(EBX, RAX, RSI, diff);
   mov_rax_memoffs64((uint64_t *) &dst_block->code);
   add_reg64_reg64(RAX, RBX);
   jmp_reg64(RAX);
#else
   unsigned int diff =
      (unsigned int)(&dst->local_addr) - (unsigned int)(dst);
   unsigned int diff_need =
      (unsigned int)(&dst->reg_cache_infos.need_map) - (unsigned int)(dst);
   unsigned int diff_wrap =
      (unsigned int)(&dst->reg_cache_infos.jump_wrapper) - (unsigned int)(dst);

   if ((dst->addr & 0xFFF) == 0xFFC||no_compiled_jump)
   {
      gencallinterp((unsigned int)cached_interpreter_table.JR, 1);
      return;
   }

   free_all_registers();
   simplify_access();
   mov_eax_memoffs32((unsigned int *)dst->f.i.rs);
   mov_memoffs32_eax((unsigned int *)&local_rs);

   gendelayslot();

   mov_eax_memoffs32((unsigned int *)&local_rs);
   mov_memoffs32_eax((unsigned int *)&last_addr);

   gencheck_interrupt_reg();

   mov_eax_memoffs32((unsigned int *)&local_rs);
   mov_reg32_reg32(EBX, EAX);
   /* An unaligned target fails the same-page test (bits 1:0 kept) and
    * reaches jump_to_func, which raises the fetch address error. */
   and_eax_imm32(0xFFFFF003);
   cmp_eax_imm32(dst_block->start & 0xFFFFF000);
   je_near_rj(0);

   jump_start_rel32();

   mov_m32_reg32(&jump_to_address, EBX);
   mov_m32_imm32((unsigned int*)(&PC), (unsigned int)(dst+1));
   mov_reg32_imm32(EAX, (unsigned int)jump_to_func);
   call_reg32(EAX);

   jump_end_rel32();

   mov_reg32_reg32(EAX, EBX);
   sub_eax_imm32(dst_block->start);
   shr_reg32_imm8(EAX, 2);
   mul_m32((unsigned int *)(&precomp_instr_size));

   mov_reg32_preg32pimm32(EBX, EAX, (unsigned int)(dst_block->block)+diff_need);
   cmp_reg32_imm32(EBX, 1);
   jne_rj(7);

   add_eax_imm32((unsigned int)(dst_block->block)+diff_wrap); // 5
   jmp_reg32(EAX); // 2

   mov_reg32_preg32pimm32(EAX, EAX, (unsigned int)(dst_block->block)+diff);
   add_reg32_m32(EAX, (unsigned int *)(&dst_block->code));

   jmp_reg32(EAX);
#endif
#endif
}

void genjalr(void)
{
#ifdef INTERPRET_JALR
   gencallinterp((native_type)cached_interpreter_table.JALR, 0);
#else
#ifdef __x86_64__
   unsigned int diff = (unsigned int) offsetof(struct precomp_instr, local_addr);
   unsigned int diff_need = (unsigned int) offsetof(struct precomp_instr, reg_cache_infos.need_map);
   unsigned int diff_wrap = (unsigned int) offsetof(struct precomp_instr, reg_cache_infos.jump_wrapper);

   if ((dst->addr & 0xFFF) == 0xFFC||no_compiled_jump)
   {
      gencallinterp((native_type)cached_interpreter_table.JALR, 1);
      return;
   }

   free_registers_move_start();

   mov_xreg32_m32rel(EAX, (unsigned int *)dst->f.r.rs);
   mov_m32rel_xreg32((unsigned int *)&local_rs, EAX);

   /* rd is written after rs is read and before the delay slot runs
    * (n64-systemtest "JALR: Read RA within delay slot"). */
   if (dst->f.r.rd != &reg[0])
   {
      mov_m32rel_imm32((unsigned int *)dst->f.r.rd, dst->addr+8);
      mov_m32rel_imm32(((unsigned int *)dst->f.r.rd)+1, ((dst->addr+8) & 0x80000000) ? 0xFFFFFFFF : 0);
   }

   gendelayslot();

   mov_xreg32_m32rel(EAX, (unsigned int *)&local_rs);
   mov_m32rel_xreg32((unsigned int *)&last_addr, EAX);

   gencheck_interrupt_reg();

   mov_xreg32_m32rel(EAX, (unsigned int *)&local_rs);
   mov_reg32_reg32(EBX, EAX);
   /* An unaligned target fails the same-page test (bits 1:0 kept) and
    * reaches jump_to_func, which raises the fetch address error. */
   and_eax_imm32(0xFFFFF003);
   cmp_eax_imm32(dst_block->start & 0xFFFFF000);
   je_near_rj(0);

   jump_start_rel32();

   mov_m32rel_xreg32(&jump_to_address, EBX);
   mov_reg64_imm64(RAX, (uint64_t) (dst+1));
   mov_m64rel_xreg64((uint64_t *)(&PC), RAX);
   mov_reg64_imm64(RAX, (uint64_t) jump_to_func);
   call_reg64(RAX);  /* will never return from call */

   jump_end_rel32();

   mov_reg64_imm64(RSI, (uint64_t) dst_block->block);
   mov_reg32_reg32(EAX, EBX);
   sub_eax_imm32(dst_block->start);
   shr_reg32_imm8(EAX, 2);
   mul_m32rel((unsigned int *)(&precomp_instr_size));

   mov_reg32_preg64preg64pimm32(EBX, RAX, RSI, diff_need);
   cmp_reg32_imm32(EBX, 1);
   jne_rj(11);

   add_reg32_imm32(EAX, diff_wrap); // 6
   add_reg64_reg64(RAX, RSI); // 3
   jmp_reg64(RAX); // 2

   mov_reg32_preg64preg64pimm32(EBX, RAX, RSI, diff);
   mov_rax_memoffs64((uint64_t *) &dst_block->code);
   add_reg64_reg64(RAX, RBX);
   jmp_reg64(RAX);
#else
   unsigned int diff =
      (unsigned int)(&dst->local_addr) - (unsigned int)(dst);
   unsigned int diff_need =
      (unsigned int)(&dst->reg_cache_infos.need_map) - (unsigned int)(dst);
   unsigned int diff_wrap =
      (unsigned int)(&dst->reg_cache_infos.jump_wrapper) - (unsigned int)(dst);

   if ((dst->addr & 0xFFF) == 0xFFC||no_compiled_jump)
   {
      gencallinterp((unsigned int)cached_interpreter_table.JALR, 1);
      return;
   }

   free_all_registers();
   simplify_access();
   mov_eax_memoffs32((unsigned int *)dst->f.r.rs);
   mov_memoffs32_eax((unsigned int *)&local_rs);

   /* rd is written after rs is read and before the delay slot runs
    * (n64-systemtest "JALR: Read RA within delay slot"). */
   if (dst->f.r.rd != &reg[0])
   {
      mov_m32_imm32((unsigned int *)dst->f.r.rd, dst->addr+8);
      mov_m32_imm32(((unsigned int *)dst->f.r.rd)+1, ((dst->addr+8) & 0x80000000) ? 0xFFFFFFFF : 0);
   }

   gendelayslot();

   mov_eax_memoffs32((unsigned int *)&local_rs);
   mov_memoffs32_eax((unsigned int *)&last_addr);

   gencheck_interrupt_reg();

   mov_eax_memoffs32((unsigned int *)&local_rs);
   mov_reg32_reg32(EBX, EAX);
   /* An unaligned target fails the same-page test (bits 1:0 kept) and
    * reaches jump_to_func, which raises the fetch address error. */
   and_eax_imm32(0xFFFFF003);
   cmp_eax_imm32(dst_block->start & 0xFFFFF000);
   je_near_rj(0);

   jump_start_rel32();

   mov_m32_reg32(&jump_to_address, EBX);
   mov_m32_imm32((unsigned int*)(&PC), (unsigned int)(dst+1));
   mov_reg32_imm32(EAX, (unsigned int)jump_to_func);
   call_reg32(EAX);

   jump_end_rel32();

   mov_reg32_reg32(EAX, EBX);
   sub_eax_imm32(dst_block->start);
   shr_reg32_imm8(EAX, 2);
   mul_m32((unsigned int *)(&precomp_instr_size));

   mov_reg32_preg32pimm32(EBX, EAX, (unsigned int)(dst_block->block)+diff_need);
   cmp_reg32_imm32(EBX, 1);
   jne_rj(7);

   add_eax_imm32((unsigned int)(dst_block->block)+diff_wrap); // 5
   jmp_reg32(EAX); // 2

   mov_reg32_preg32pimm32(EAX, EAX, (unsigned int)(dst_block->block)+diff);
   add_reg32_m32(EAX, (unsigned int *)(&dst_block->code));

   jmp_reg32(EAX);
#endif
#endif
}

void gensyscall(void)
{
   /* The interpreter sets Cause without dropping pending interrupts. */
   gencallinterp((native_type)cached_interpreter_table.SYSCALL, 0);
}

void genbreak(void)
{
   gencallinterp((native_type)cached_interpreter_table.BREAK, 0);
}

void gensync(void)
{
}

void genmfhi(void)
{
#ifdef INTERPRET_MFHI
   gencallinterp((native_type)cached_interpreter_table.MFHI, 0);
#else
#ifdef __x86_64__
   int rd = allocate_register_64_w((uint64_t *) dst->f.r.rd);
   int _hi = allocate_register_64((uint64_t *) &hi);

   mov_reg64_reg64(rd, _hi);
#else
   int rd1 = allocate_64_register1_w((unsigned int*)dst->f.r.rd);
   int rd2 = allocate_64_register2_w((unsigned int*)dst->f.r.rd);
   int hi1 = allocate_64_register1((unsigned int*)&hi);
   int hi2 = allocate_64_register2((unsigned int*)&hi);

   mov_reg32_reg32(rd1, hi1);
   mov_reg32_reg32(rd2, hi2);
#endif
#endif
}

void genmthi(void)
{
#ifdef INTERPRET_MTHI
   gencallinterp((native_type)cached_interpreter_table.MTHI, 0);
#else
#ifdef __x86_64__
   int _hi = allocate_register_64_w((uint64_t *) &hi);
   int rs = allocate_register_64((uint64_t *) dst->f.r.rs);

   mov_reg64_reg64(_hi, rs);
#else
   int hi1 = allocate_64_register1_w((unsigned int*)&hi);
   int hi2 = allocate_64_register2_w((unsigned int*)&hi);
   int rs1 = allocate_64_register1((unsigned int*)dst->f.r.rs);
   int rs2 = allocate_64_register2((unsigned int*)dst->f.r.rs);

   mov_reg32_reg32(hi1, rs1);
   mov_reg32_reg32(hi2, rs2);
#endif
#endif
}

void genmflo(void)
{
#ifdef INTERPRET_MFLO
   gencallinterp((native_type)cached_interpreter_table.MFLO, 0);
#else
#ifdef __x86_64__
   int rd = allocate_register_64_w((uint64_t *) dst->f.r.rd);
   int _lo = allocate_register_64((uint64_t *) &lo);

   mov_reg64_reg64(rd, _lo);
#else
   int rd1 = allocate_64_register1_w((unsigned int*)dst->f.r.rd);
   int rd2 = allocate_64_register2_w((unsigned int*)dst->f.r.rd);
   int lo1 = allocate_64_register1((unsigned int*)&lo);
   int lo2 = allocate_64_register2((unsigned int*)&lo);

   mov_reg32_reg32(rd1, lo1);
   mov_reg32_reg32(rd2, lo2);
#endif
#endif
}

void genmtlo(void)
{
#ifdef INTERPRET_MTLO
   gencallinterp((native_type)cached_interpreter_table.MTLO, 0);
#else
#ifdef __x86_64__
   int _lo = allocate_register_64_w((uint64_t *)&lo);
   int rs = allocate_register_64((uint64_t *)dst->f.r.rs);

   mov_reg64_reg64(_lo, rs);
#else
   int lo1 = allocate_64_register1_w((unsigned int*)&lo);
   int lo2 = allocate_64_register2_w((unsigned int*)&lo);
   int rs1 = allocate_64_register1((unsigned int*)dst->f.r.rs);
   int rs2 = allocate_64_register2((unsigned int*)dst->f.r.rs);

   mov_reg32_reg32(lo1, rs1);
   mov_reg32_reg32(lo2, rs2);
#endif
#endif
}

void gendsllv(void)
{
#ifdef INTERPRET_DSLLV
   gencallinterp((native_type)cached_interpreter_table.DSLLV, 0);
#else
#ifdef __x86_64__
   int rt, rd;
   allocate_register_32_manually(ECX, (unsigned int *)dst->f.r.rs);

   rt = allocate_register_64((uint64_t *)dst->f.r.rt);
   rd = allocate_register_64_w((uint64_t *)dst->f.r.rd);

   if (rd != ECX)
   {
      mov_reg64_reg64(rd, rt);
      shl_reg64_cl(rd);
   }
   else
   {
      int temp;
      temp = lru_register();
      free_register(temp);

      mov_reg64_reg64(temp, rt);
      shl_reg64_cl(temp);
      mov_reg64_reg64(rd, temp);
   }
#else
   int rt1, rt2, rd1, rd2;
   allocate_register_manually(ECX, (unsigned int *)dst->f.r.rs);

   rt1 = allocate_64_register1((unsigned int *)dst->f.r.rt);
   rt2 = allocate_64_register2((unsigned int *)dst->f.r.rt);
   rd1 = allocate_64_register1_w((unsigned int *)dst->f.r.rd);
   rd2 = allocate_64_register2_w((unsigned int *)dst->f.r.rd);

   if (rd1 != ECX && rd2 != ECX)
   {
      mov_reg32_reg32(rd1, rt1);
      mov_reg32_reg32(rd2, rt2);
      shld_reg32_reg32_cl(rd2,rd1);
      shl_reg32_cl(rd1);
      test_reg32_imm32(ECX, 0x20);
      je_rj(4);
      mov_reg32_reg32(rd2, rd1); // 2
      xor_reg32_reg32(rd1, rd1); // 2
   }
   else
   {
      int temp1, temp2;
      temp1 = lru_register();
      temp2 = lru_register_exc1(temp1);
      free_register(temp1);
      free_register(temp2);

      mov_reg32_reg32(temp1, rt1);
      mov_reg32_reg32(temp2, rt2);
      shld_reg32_reg32_cl(temp2, temp1);
      shl_reg32_cl(temp1);
      test_reg32_imm32(ECX, 0x20);
      je_rj(4);
      mov_reg32_reg32(temp2, temp1); // 2
      xor_reg32_reg32(temp1, temp1); // 2

      mov_reg32_reg32(rd1, temp1);
      mov_reg32_reg32(rd2, temp2);
   }
#endif
#endif
}

void gendsrlv(void)
{
#ifdef INTERPRET_DSRLV
   gencallinterp((native_type)cached_interpreter_table.DSRLV, 0);
#else
#ifdef __x86_64__
   int rt, rd;
   allocate_register_32_manually(ECX, (unsigned int *)dst->f.r.rs);

   rt = allocate_register_64((uint64_t *)dst->f.r.rt);
   rd = allocate_register_64_w((uint64_t *)dst->f.r.rd);

   if (rd != ECX)
   {
      mov_reg64_reg64(rd, rt);
      shr_reg64_cl(rd);
   }
   else
   {
      int temp;
      temp = lru_register();
      free_register(temp);

      mov_reg64_reg64(temp, rt);
      shr_reg64_cl(temp);
      mov_reg64_reg64(rd, temp);
   }
#else
   int rt1, rt2, rd1, rd2;
   allocate_register_manually(ECX, (unsigned int *)dst->f.r.rs);

   rt1 = allocate_64_register1((unsigned int *)dst->f.r.rt);
   rt2 = allocate_64_register2((unsigned int *)dst->f.r.rt);
   rd1 = allocate_64_register1_w((unsigned int *)dst->f.r.rd);
   rd2 = allocate_64_register2_w((unsigned int *)dst->f.r.rd);

   if (rd1 != ECX && rd2 != ECX)
   {
      mov_reg32_reg32(rd1, rt1);
      mov_reg32_reg32(rd2, rt2);
      shrd_reg32_reg32_cl(rd1,rd2);
      shr_reg32_cl(rd2);
      test_reg32_imm32(ECX, 0x20);
      je_rj(4);
      mov_reg32_reg32(rd1, rd2); // 2
      xor_reg32_reg32(rd2, rd2); // 2
   }
   else
   {
      int temp1, temp2;
      temp1 = lru_register();
      temp2 = lru_register_exc1(temp1);
      free_register(temp1);
      free_register(temp2);

      mov_reg32_reg32(temp1, rt1);
      mov_reg32_reg32(temp2, rt2);
      shrd_reg32_reg32_cl(temp1, temp2);
      shr_reg32_cl(temp2);
      test_reg32_imm32(ECX, 0x20);
      je_rj(4);
      mov_reg32_reg32(temp1, temp2); // 2
      xor_reg32_reg32(temp2, temp2); // 2

      mov_reg32_reg32(rd1, temp1);
      mov_reg32_reg32(rd2, temp2);
   }
#endif
#endif
}

void gendsrav(void)
{
#ifdef INTERPRET_DSRAV
   gencallinterp((native_type)cached_interpreter_table.DSRAV, 0);
#else
#ifdef __x86_64__
   int rt, rd;
   allocate_register_32_manually(ECX, (unsigned int *)dst->f.r.rs);

   rt = allocate_register_64((uint64_t *)dst->f.r.rt);
   rd = allocate_register_64_w((uint64_t *)dst->f.r.rd);

   if (rd != ECX)
   {
      mov_reg64_reg64(rd, rt);
      sar_reg64_cl(rd);
   }
   else
   {
      int temp;
      temp = lru_register();
      free_register(temp);

      mov_reg64_reg64(temp, rt);
      sar_reg64_cl(temp);
      mov_reg64_reg64(rd, temp);
   }
#else
   int rt1, rt2, rd1, rd2;
   allocate_register_manually(ECX, (unsigned int *)dst->f.r.rs);

   rt1 = allocate_64_register1((unsigned int *)dst->f.r.rt);
   rt2 = allocate_64_register2((unsigned int *)dst->f.r.rt);
   rd1 = allocate_64_register1_w((unsigned int *)dst->f.r.rd);
   rd2 = allocate_64_register2_w((unsigned int *)dst->f.r.rd);

   if (rd1 != ECX && rd2 != ECX)
   {
      mov_reg32_reg32(rd1, rt1);
      mov_reg32_reg32(rd2, rt2);
      shrd_reg32_reg32_cl(rd1,rd2);
      sar_reg32_cl(rd2);
      test_reg32_imm32(ECX, 0x20);
      je_rj(5);
      mov_reg32_reg32(rd1, rd2); // 2
      sar_reg32_imm8(rd2, 31); // 3
   }
   else
   {
      int temp1, temp2;
      temp1 = lru_register();
      temp2 = lru_register_exc1(temp1);
      free_register(temp1);
      free_register(temp2);

      mov_reg32_reg32(temp1, rt1);
      mov_reg32_reg32(temp2, rt2);
      shrd_reg32_reg32_cl(temp1, temp2);
      sar_reg32_cl(temp2);
      test_reg32_imm32(ECX, 0x20);
      je_rj(5);
      mov_reg32_reg32(temp1, temp2); // 2
      sar_reg32_imm8(temp2, 31); // 3

      mov_reg32_reg32(rd1, temp1);
      mov_reg32_reg32(rd2, temp2);
   }
#endif
#endif
}

void genmult(void)
{
#if defined(INTERPRET_MULT) || !defined(__x86_64__)
   gencallinterp((native_type)cached_interpreter_table.MULT, 0);
#else
   /* rs (64 bits) times rt sign-extended from bit 34, as the interpreter's
    * MULT; lo and hi take the low and high words of the 64-bit product and
    * are sign-extended when written back. */
   int rs, rt;
   allocate_register_32_manually_w(EAX, (unsigned int *)&lo); /* these must be done first so they are not assigned by allocate_register() */
   allocate_register_32_manually_w(EDX, (unsigned int *)&hi);
   rs = allocate_register_64((uint64_t *)dst->f.r.rs);
   rt = allocate_register_64((uint64_t *)dst->f.r.rt);
   mov_reg64_reg64(RAX, rt);
   shl_reg64_imm8(RAX, 29);
   sar_reg64_imm8(RAX, 29);
   imul_reg64_reg64(RAX, rs);
   mov_reg64_reg64(RDX, RAX);
   shr_reg64_imm8(RDX, 32);
#endif
}

void genmultu(void)
{
#ifdef INTERPRET_MULTU
   gencallinterp((native_type)cached_interpreter_table.MULTU, 0);
#else
   int rs, rt;
#ifdef __x86_64__
   allocate_register_32_manually_w(EAX, (unsigned int *)&lo);
   allocate_register_32_manually_w(EDX, (unsigned int *)&hi);
   rs = allocate_register_32((unsigned int*)dst->f.r.rs);
   rt = allocate_register_32((unsigned int*)dst->f.r.rt);
#else
   allocate_register_manually_w(EAX, (unsigned int *)&lo, 0);
   allocate_register_manually_w(EDX, (unsigned int *)&hi, 0);
   rs = allocate_register((unsigned int*)dst->f.r.rs);
   rt = allocate_register((unsigned int*)dst->f.r.rt);
#endif
   mov_reg32_reg32(EAX, rs);
   mul_reg32(rt);
#endif
}

void gendiv(void)
{
   /* Share the interpreter's overflow and divide-by-zero results. */
   gencallinterp((native_type)cached_interpreter_table.DIV, 0);
}

void gendivu(void)
{
   /* Share the interpreter's overflow and divide-by-zero results. */
   gencallinterp((native_type)cached_interpreter_table.DIVU, 0);
}

void gendmult(void)
{
   gencallinterp((native_type)cached_interpreter_table.DMULT, 0);
}

void gendmultu(void)
{
#ifdef INTERPRET_DMULTU
   gencallinterp((native_type)cached_interpreter_table.DMULTU, 0);
#else
#ifdef __x86_64__
   free_registers_move_start();

   mov_xreg64_m64rel(RAX, (uint64_t *) dst->f.r.rs);
   mov_xreg64_m64rel(RDX, (uint64_t *) dst->f.r.rt);
   mul_reg64(RDX);
   mov_m64rel_xreg64((uint64_t *) &lo, RAX);
   mov_m64rel_xreg64((uint64_t *) &hi, RDX);
#else
   free_all_registers();
   simplify_access();

   mov_eax_memoffs32((unsigned int *)dst->f.r.rs);
   mul_m32((unsigned int *)dst->f.r.rt); // EDX:EAX = temp1
   mov_memoffs32_eax((unsigned int *)(&lo));

   mov_reg32_reg32(EBX, EDX); // EBX = temp1>>32
   mov_eax_memoffs32((unsigned int *)dst->f.r.rs);
   mul_m32((unsigned int *)(dst->f.r.rt)+1);
   add_reg32_reg32(EBX, EAX);
   adc_reg32_imm32(EDX, 0);
   mov_reg32_reg32(ECX, EDX); // ECX:EBX = temp2

   mov_eax_memoffs32((unsigned int *)(dst->f.r.rs)+1);
   mul_m32((unsigned int *)dst->f.r.rt); // EDX:EAX = temp3

   add_reg32_reg32(EBX, EAX);
   adc_reg32_imm32(ECX, 0); // ECX:EBX = result2
   mov_m32_reg32((unsigned int*)(&lo)+1, EBX);

   mov_reg32_reg32(ESI, EDX); // ESI = temp3>>32
   mov_eax_memoffs32((unsigned int *)(dst->f.r.rs)+1);
   mul_m32((unsigned int *)(dst->f.r.rt)+1);
   add_reg32_reg32(EAX, ESI);
   adc_reg32_imm32(EDX, 0); // EDX:EAX = temp4

   add_reg32_reg32(EAX, ECX);
   adc_reg32_imm32(EDX, 0); // EDX:EAX = result3
   mov_memoffs32_eax((unsigned int *)(&hi));
   mov_m32_reg32((unsigned int *)(&hi)+1, EDX);
#endif
#endif
}

void genddiv(void)
{
   gencallinterp((native_type)cached_interpreter_table.DDIV, 0);
}

void genddivu(void)
{
   gencallinterp((native_type)cached_interpreter_table.DDIVU, 0);
}

void genadd(void)
{
#if defined(__x86_64__)
   gentrapping_op32(0, (unsigned int *)dst->f.r.rs, (unsigned int *)dst->f.r.rt, 0,
         (unsigned int *)dst->f.r.rd);
#else
   gencallinterp((native_type)cached_interpreter_table.ADD, 0);
#endif
}

void genaddu(void)
{
#ifdef INTERPRET_ADDU
   gencallinterp((native_type)cached_interpreter_table.ADDU, 0);
#else
#ifdef __x86_64__
   int rs = allocate_register_32((unsigned int *)dst->f.r.rs);
   int rt = allocate_register_32((unsigned int *)dst->f.r.rt);
   int rd = allocate_register_32_w((unsigned int *)dst->f.r.rd);

   if (rs == rd)
      add_reg32_reg32(rd, rt);
   else if (rt == rd)
      add_reg32_reg32(rd, rs);
   else
   {
      mov_reg32_reg32(rd, rs);
      add_reg32_reg32(rd, rt);
   }
#else
   int rs = allocate_register((unsigned int *)dst->f.r.rs);
   int rt = allocate_register((unsigned int *)dst->f.r.rt);
   int rd = allocate_register_w((unsigned int *)dst->f.r.rd);

   if (rt != rd && rs != rd)
   {
      mov_reg32_reg32(rd, rs);
      add_reg32_reg32(rd, rt);
   }
   else
   {
      int temp = lru_register();
      free_register(temp);
      mov_reg32_reg32(temp, rs);
      add_reg32_reg32(temp, rt);
      mov_reg32_reg32(rd, temp);
   }
#endif
#endif
}

void gensub(void)
{
#if defined(__x86_64__)
   gentrapping_op32(1, (unsigned int *)dst->f.r.rs, (unsigned int *)dst->f.r.rt, 0,
         (unsigned int *)dst->f.r.rd);
#else
   gencallinterp((native_type)cached_interpreter_table.SUB, 0);
#endif
}

void gensubu(void)
{
#ifdef INTERPRET_SUBU
   gencallinterp((native_type)cached_interpreter_table.SUBU, 0);
#else
#ifdef __x86_64__
   int rs = allocate_register_32((unsigned int *)dst->f.r.rs);
   int rt = allocate_register_32((unsigned int *)dst->f.r.rt);
   int rd = allocate_register_32_w((unsigned int *)dst->f.r.rd);

   if (rs == rd)
      sub_reg32_reg32(rd, rt);
   else if (rt == rd)
   {
      neg_reg32(rd);
      add_reg32_reg32(rd, rs);
   }
   else
   {
      mov_reg32_reg32(rd, rs);
      sub_reg32_reg32(rd, rt);
   }
#else
   int rs = allocate_register((unsigned int *)dst->f.r.rs);
   int rt = allocate_register((unsigned int *)dst->f.r.rt);
   int rd = allocate_register_w((unsigned int *)dst->f.r.rd);

   if (rt != rd && rs != rd)
   {
      mov_reg32_reg32(rd, rs);
      sub_reg32_reg32(rd, rt);
   }
   else
   {
      int temp = lru_register();
      free_register(temp);
      mov_reg32_reg32(temp, rs);
      sub_reg32_reg32(temp, rt);
      mov_reg32_reg32(rd, temp);
   }
#endif
#endif
}

void genand(void)
{
#ifdef INTERPRET_AND
   gencallinterp((native_type)cached_interpreter_table.AND, 0);
#else
#ifdef __x86_64__
   int rs = allocate_register_64((uint64_t *)dst->f.r.rs);
   int rt = allocate_register_64((uint64_t *)dst->f.r.rt);
   int rd = allocate_register_64_w((uint64_t *)dst->f.r.rd);

   if (rs == rd)
      and_reg64_reg64(rd, rt);
   else if (rt == rd)
      and_reg64_reg64(rd, rs);
   else
   {
      mov_reg64_reg64(rd, rs);
      and_reg64_reg64(rd, rt);
   }
#else
   int rs1 = allocate_64_register1((unsigned int *)dst->f.r.rs);
   int rs2 = allocate_64_register2((unsigned int *)dst->f.r.rs);
   int rt1 = allocate_64_register1((unsigned int *)dst->f.r.rt);
   int rt2 = allocate_64_register2((unsigned int *)dst->f.r.rt);
   int rd1 = allocate_64_register1_w((unsigned int *)dst->f.r.rd);
   int rd2 = allocate_64_register2_w((unsigned int *)dst->f.r.rd);

   if (rt1 != rd1 && rs1 != rd1)
   {
      mov_reg32_reg32(rd1, rs1);
      mov_reg32_reg32(rd2, rs2);
      and_reg32_reg32(rd1, rt1);
      and_reg32_reg32(rd2, rt2);
   }
   else
   {
      int temp = lru_register();
      free_register(temp);
      mov_reg32_reg32(temp, rs1);
      and_reg32_reg32(temp, rt1);
      mov_reg32_reg32(rd1, temp);
      mov_reg32_reg32(temp, rs2);
      and_reg32_reg32(temp, rt2);
      mov_reg32_reg32(rd2, temp);
   }
#endif
#endif
}

void genor(void)
{
#ifdef INTERPRET_OR
   gencallinterp((native_type)cached_interpreter_table.OR, 0);
#else
#ifdef __x86_64__
   int rs = allocate_register_64((uint64_t *)dst->f.r.rs);
   int rt = allocate_register_64((uint64_t *)dst->f.r.rt);
   int rd = allocate_register_64_w((uint64_t *)dst->f.r.rd);

   if (rs == rd)
      or_reg64_reg64(rd, rt);
   else if (rt == rd)
      or_reg64_reg64(rd, rs);
   else
   {
      mov_reg64_reg64(rd, rs);
      or_reg64_reg64(rd, rt);
   }
#else
   int rs1 = allocate_64_register1((unsigned int *)dst->f.r.rs);
   int rs2 = allocate_64_register2((unsigned int *)dst->f.r.rs);
   int rt1 = allocate_64_register1((unsigned int *)dst->f.r.rt);
   int rt2 = allocate_64_register2((unsigned int *)dst->f.r.rt);
   int rd1 = allocate_64_register1_w((unsigned int *)dst->f.r.rd);
   int rd2 = allocate_64_register2_w((unsigned int *)dst->f.r.rd);

   if (rt1 != rd1 && rs1 != rd1)
   {
      mov_reg32_reg32(rd1, rs1);
      mov_reg32_reg32(rd2, rs2);
      or_reg32_reg32(rd1, rt1);
      or_reg32_reg32(rd2, rt2);
   }
   else
   {
      int temp = lru_register();
      free_register(temp);
      mov_reg32_reg32(temp, rs1);
      or_reg32_reg32(temp, rt1);
      mov_reg32_reg32(rd1, temp);
      mov_reg32_reg32(temp, rs2);
      or_reg32_reg32(temp, rt2);
      mov_reg32_reg32(rd2, temp);
   }
#endif
#endif
}

void genxor(void)
{
#ifdef INTERPRET_XOR
   gencallinterp((native_type)cached_interpreter_table.XOR, 0);
#else
#ifdef __x86_64__
   int rs = allocate_register_64((uint64_t *)dst->f.r.rs);
   int rt = allocate_register_64((uint64_t *)dst->f.r.rt);
   int rd = allocate_register_64_w((uint64_t *)dst->f.r.rd);

   if (rs == rd)
      xor_reg64_reg64(rd, rt);
   else if (rt == rd)
      xor_reg64_reg64(rd, rs);
   else
   {
      mov_reg64_reg64(rd, rs);
      xor_reg64_reg64(rd, rt);
   }
#else
   int rs1 = allocate_64_register1((unsigned int *)dst->f.r.rs);
   int rs2 = allocate_64_register2((unsigned int *)dst->f.r.rs);
   int rt1 = allocate_64_register1((unsigned int *)dst->f.r.rt);
   int rt2 = allocate_64_register2((unsigned int *)dst->f.r.rt);
   int rd1 = allocate_64_register1_w((unsigned int *)dst->f.r.rd);
   int rd2 = allocate_64_register2_w((unsigned int *)dst->f.r.rd);

   if (rt1 != rd1 && rs1 != rd1)
   {
      mov_reg32_reg32(rd1, rs1);
      mov_reg32_reg32(rd2, rs2);
      xor_reg32_reg32(rd1, rt1);
      xor_reg32_reg32(rd2, rt2);
   }
   else
   {
      int temp = lru_register();
      free_register(temp);
      mov_reg32_reg32(temp, rs1);
      xor_reg32_reg32(temp, rt1);
      mov_reg32_reg32(rd1, temp);
      mov_reg32_reg32(temp, rs2);
      xor_reg32_reg32(temp, rt2);
      mov_reg32_reg32(rd2, temp);
   }
#endif
#endif
}

void gennor(void)
{
#ifdef INTERPRET_NOR
   gencallinterp((native_type)cached_interpreter_table.NOR, 0);
#else
#ifdef __x86_64__
   int rs = allocate_register_64((uint64_t *)dst->f.r.rs);
   int rt = allocate_register_64((uint64_t *)dst->f.r.rt);
   int rd = allocate_register_64_w((uint64_t *)dst->f.r.rd);

   if (rs == rd)
   {
      or_reg64_reg64(rd, rt);
      not_reg64(rd);
   }
   else if (rt == rd)
   {
      or_reg64_reg64(rd, rs);
      not_reg64(rd);
   }
   else
   {
      mov_reg64_reg64(rd, rs);
      or_reg64_reg64(rd, rt);
      not_reg64(rd);
   }
#else
   int rs1 = allocate_64_register1((unsigned int *)dst->f.r.rs);
   int rs2 = allocate_64_register2((unsigned int *)dst->f.r.rs);
   int rt1 = allocate_64_register1((unsigned int *)dst->f.r.rt);
   int rt2 = allocate_64_register2((unsigned int *)dst->f.r.rt);
   int rd1 = allocate_64_register1_w((unsigned int *)dst->f.r.rd);
   int rd2 = allocate_64_register2_w((unsigned int *)dst->f.r.rd);

   if (rt1 != rd1 && rs1 != rd1)
   {
      mov_reg32_reg32(rd1, rs1);
      mov_reg32_reg32(rd2, rs2);
      or_reg32_reg32(rd1, rt1);
      or_reg32_reg32(rd2, rt2);
      not_reg32(rd1);
      not_reg32(rd2);
   }
   else
   {
      int temp = lru_register();
      free_register(temp);
      mov_reg32_reg32(temp, rs1);
      or_reg32_reg32(temp, rt1);
      mov_reg32_reg32(rd1, temp);
      mov_reg32_reg32(temp, rs2);
      or_reg32_reg32(temp, rt2);
      mov_reg32_reg32(rd2, temp);
      not_reg32(rd1);
      not_reg32(rd2);
   }
#endif
#endif
}

void genslt(void)
{
#ifdef INTERPRET_SLT
   gencallinterp((native_type)cached_interpreter_table.SLT, 0);
#else
#ifdef __x86_64__
   int rs = allocate_register_64((uint64_t *)dst->f.r.rs);
   int rt = allocate_register_64((uint64_t *)dst->f.r.rt);
   int rd = allocate_register_64_w((uint64_t *)dst->f.r.rd);

   cmp_reg64_reg64(rs, rt);
   setl_reg8(rd);
   and_reg64_imm8(rd, 1);
#else
   int rs1 = allocate_64_register1((unsigned int *)dst->f.r.rs);
   int rs2 = allocate_64_register2((unsigned int *)dst->f.r.rs);
   int rt1 = allocate_64_register1((unsigned int *)dst->f.r.rt);
   int rt2 = allocate_64_register2((unsigned int *)dst->f.r.rt);
   int rd = allocate_register_w((unsigned int *)dst->f.r.rd);

   cmp_reg32_reg32(rs2, rt2);
   jl_rj(13);
   jne_rj(4); // 2
   cmp_reg32_reg32(rs1, rt1); // 2
   jl_rj(7); // 2
   mov_reg32_imm32(rd, 0); // 5
   jmp_imm_short(5); // 2
   mov_reg32_imm32(rd, 1); // 5
#endif
#endif
}

void gensltu(void)
{
#ifdef INTERPRET_SLTU
   gencallinterp((native_type)cached_interpreter_table.SLTU, 0);
#else
#ifdef __x86_64__
   int rs = allocate_register_64((uint64_t *)dst->f.r.rs);
   int rt = allocate_register_64((uint64_t *)dst->f.r.rt);
   int rd = allocate_register_64_w((uint64_t *)dst->f.r.rd);

   cmp_reg64_reg64(rs, rt);
   setb_reg8(rd);
   and_reg64_imm8(rd, 1);
#else
   int rs1 = allocate_64_register1((unsigned int *)dst->f.r.rs);
   int rs2 = allocate_64_register2((unsigned int *)dst->f.r.rs);
   int rt1 = allocate_64_register1((unsigned int *)dst->f.r.rt);
   int rt2 = allocate_64_register2((unsigned int *)dst->f.r.rt);
   int rd = allocate_register_w((unsigned int *)dst->f.r.rd);

   cmp_reg32_reg32(rs2, rt2);
   jb_rj(13);
   jne_rj(4); // 2
   cmp_reg32_reg32(rs1, rt1); // 2
   jb_rj(7); // 2
   mov_reg32_imm32(rd, 0); // 5
   jmp_imm_short(5); // 2
   mov_reg32_imm32(rd, 1); // 5
#endif
#endif
}

void gendadd(void)
{
#if defined(__x86_64__)
   gentrapping_op64(0, (uint64_t *)dst->f.r.rs, (uint64_t *)dst->f.r.rt, 0,
         (uint64_t *)dst->f.r.rd);
#else
   gencallinterp((native_type)cached_interpreter_table.DADD, 0);
#endif
}

void gendaddu(void)
{
#ifdef INTERPRET_DADDU
   gencallinterp((native_type)cached_interpreter_table.DADDU, 0);
#else
#ifdef __x86_64__
   int rs = allocate_register_64((uint64_t *)dst->f.r.rs);
   int rt = allocate_register_64((uint64_t *)dst->f.r.rt);
   int rd = allocate_register_64_w((uint64_t *)dst->f.r.rd);

   if (rs == rd)
      add_reg64_reg64(rd, rt);
   else if (rt == rd)
      add_reg64_reg64(rd, rs);
   else
   {
      mov_reg64_reg64(rd, rs);
      add_reg64_reg64(rd, rt);
   }
#else
   int rs1 = allocate_64_register1((unsigned int *)dst->f.r.rs);
   int rs2 = allocate_64_register2((unsigned int *)dst->f.r.rs);
   int rt1 = allocate_64_register1((unsigned int *)dst->f.r.rt);
   int rt2 = allocate_64_register2((unsigned int *)dst->f.r.rt);
   int rd1 = allocate_64_register1_w((unsigned int *)dst->f.r.rd);
   int rd2 = allocate_64_register2_w((unsigned int *)dst->f.r.rd);

   if (rt1 != rd1 && rs1 != rd1)
   {
      mov_reg32_reg32(rd1, rs1);
      mov_reg32_reg32(rd2, rs2);
      add_reg32_reg32(rd1, rt1);
      adc_reg32_reg32(rd2, rt2);
   }
   else
   {
      int temp = lru_register();
      free_register(temp);
      mov_reg32_reg32(temp, rs1);
      add_reg32_reg32(temp, rt1);
      mov_reg32_reg32(rd1, temp);
      mov_reg32_reg32(temp, rs2);
      adc_reg32_reg32(temp, rt2);
      mov_reg32_reg32(rd2, temp);
   }
#endif
#endif
}

void gendsub(void)
{
#if defined(__x86_64__)
   gentrapping_op64(1, (uint64_t *)dst->f.r.rs, (uint64_t *)dst->f.r.rt, 0,
         (uint64_t *)dst->f.r.rd);
#else
   gencallinterp((native_type)cached_interpreter_table.DSUB, 0);
#endif
}

void gendsubu(void)
{
#ifdef INTERPRET_DSUBU
   gencallinterp((native_type)cached_interpreter_table.DSUBU, 0);
#else
#ifdef __x86_64__
   int rs = allocate_register_64((uint64_t *)dst->f.r.rs);
   int rt = allocate_register_64((uint64_t *)dst->f.r.rt);
   int rd = allocate_register_64_w((uint64_t *)dst->f.r.rd);

   if (rs == rd)
      sub_reg64_reg64(rd, rt);
   else if (rt == rd)
   {
      neg_reg64(rd);
      add_reg64_reg64(rd, rs);
   }
   else
   {
      mov_reg64_reg64(rd, rs);
      sub_reg64_reg64(rd, rt);
   }
#else
   int rs1 = allocate_64_register1((unsigned int *)dst->f.r.rs);
   int rs2 = allocate_64_register2((unsigned int *)dst->f.r.rs);
   int rt1 = allocate_64_register1((unsigned int *)dst->f.r.rt);
   int rt2 = allocate_64_register2((unsigned int *)dst->f.r.rt);
   int rd1 = allocate_64_register1_w((unsigned int *)dst->f.r.rd);
   int rd2 = allocate_64_register2_w((unsigned int *)dst->f.r.rd);

   if (rt1 != rd1 && rs1 != rd1)
   {
      mov_reg32_reg32(rd1, rs1);
      mov_reg32_reg32(rd2, rs2);
      sub_reg32_reg32(rd1, rt1);
      sbb_reg32_reg32(rd2, rt2);
   }
   else
   {
      int temp = lru_register();
      free_register(temp);
      mov_reg32_reg32(temp, rs1);
      sub_reg32_reg32(temp, rt1);
      mov_reg32_reg32(rd1, temp);
      mov_reg32_reg32(temp, rs2);
      sbb_reg32_reg32(temp, rt2);
      mov_reg32_reg32(rd2, temp);
   }
#endif
#endif
}

void genteq(void)
{
   gencallinterp((native_type)cached_interpreter_table.TEQ, 0);
}

void gentne(void)
{
   gencallinterp((native_type)cached_interpreter_table.TNE, 0);
}

void gentge(void)
{
   gencallinterp((native_type)cached_interpreter_table.TGE, 0);
}

void gentgeu(void)
{
   gencallinterp((native_type)cached_interpreter_table.TGEU, 0);
}

void gentlt(void)
{
   gencallinterp((native_type)cached_interpreter_table.TLT, 0);
}

void gentltu(void)
{
   gencallinterp((native_type)cached_interpreter_table.TLTU, 0);
}

void genteqi(void)
{
   gencallinterp((native_type)cached_interpreter_table.TEQI, 0);
}

void gentnei(void)
{
   gencallinterp((native_type)cached_interpreter_table.TNEI, 0);
}

void gentgei(void)
{
   gencallinterp((native_type)cached_interpreter_table.TGEI, 0);
}

void gentgeiu(void)
{
   gencallinterp((native_type)cached_interpreter_table.TGEIU, 0);
}

void gentlti(void)
{
   gencallinterp((native_type)cached_interpreter_table.TLTI, 0);
}

void gentltiu(void)
{
   gencallinterp((native_type)cached_interpreter_table.TLTIU, 0);
}

void gendsll(void)
{
#ifdef INTERPRET_DSLL
   gencallinterp((native_type)cached_interpreter_table.DSLL, 0);
#else
#ifdef __x86_64__
   int rt = allocate_register_64((uint64_t *)dst->f.r.rt);
   int rd = allocate_register_64_w((uint64_t *)dst->f.r.rd);

   mov_reg64_reg64(rd, rt);
   shl_reg64_imm8(rd, dst->f.r.sa);
#else
   int rt1 = allocate_64_register1((unsigned int *)dst->f.r.rt);
   int rt2 = allocate_64_register2((unsigned int *)dst->f.r.rt);
   int rd1 = allocate_64_register1_w((unsigned int *)dst->f.r.rd);
   int rd2 = allocate_64_register2_w((unsigned int *)dst->f.r.rd);

   mov_reg32_reg32(rd1, rt1);
   mov_reg32_reg32(rd2, rt2);
   shld_reg32_reg32_imm8(rd2, rd1, dst->f.r.sa);
   shl_reg32_imm8(rd1, dst->f.r.sa);
   if (dst->f.r.sa & 0x20)
   {
      mov_reg32_reg32(rd2, rd1);
      xor_reg32_reg32(rd1, rd1);
   }
#endif
#endif
}

void gendsrl(void)
{
#ifdef INTERPRET_DSRL
   gencallinterp((native_type)cached_interpreter_table.DSRL, 0);
#else
#ifdef __x86_64__
   int rt = allocate_register_64((uint64_t *)dst->f.r.rt);
   int rd = allocate_register_64_w((uint64_t *)dst->f.r.rd);

   mov_reg64_reg64(rd, rt);
   shr_reg64_imm8(rd, dst->f.r.sa);
#else
   int rt1 = allocate_64_register1((unsigned int *)dst->f.r.rt);
   int rt2 = allocate_64_register2((unsigned int *)dst->f.r.rt);
   int rd1 = allocate_64_register1_w((unsigned int *)dst->f.r.rd);
   int rd2 = allocate_64_register2_w((unsigned int *)dst->f.r.rd);

   mov_reg32_reg32(rd1, rt1);
   mov_reg32_reg32(rd2, rt2);
   shrd_reg32_reg32_imm8(rd1, rd2, dst->f.r.sa);
   shr_reg32_imm8(rd2, dst->f.r.sa);
   if (dst->f.r.sa & 0x20)
   {
      mov_reg32_reg32(rd1, rd2);
      xor_reg32_reg32(rd2, rd2);
   }
#endif
#endif
}

void gendsra(void)
{
#ifdef INTERPRET_DSRA
   gencallinterp((native_type)cached_interpreter_table.DSRA, 0);
#else
#ifdef __x86_64__
   int rt = allocate_register_64((uint64_t *)dst->f.r.rt);
   int rd = allocate_register_64_w((uint64_t *)dst->f.r.rd);

   mov_reg64_reg64(rd, rt);
   sar_reg64_imm8(rd, dst->f.r.sa);
#else
   int rt1 = allocate_64_register1((unsigned int *)dst->f.r.rt);
   int rt2 = allocate_64_register2((unsigned int *)dst->f.r.rt);
   int rd1 = allocate_64_register1_w((unsigned int *)dst->f.r.rd);
   int rd2 = allocate_64_register2_w((unsigned int *)dst->f.r.rd);

   mov_reg32_reg32(rd1, rt1);
   mov_reg32_reg32(rd2, rt2);
   shrd_reg32_reg32_imm8(rd1, rd2, dst->f.r.sa);
   sar_reg32_imm8(rd2, dst->f.r.sa);
   if (dst->f.r.sa & 0x20)
   {
      mov_reg32_reg32(rd1, rd2);
      sar_reg32_imm8(rd2, 31);
   }
#endif
#endif
}

void gendsll32(void)
{
#ifdef INTERPRET_DSLL32
   gencallinterp((native_type)cached_interpreter_table.DSLL32, 0);
#else
#ifdef __x86_64__
   int rt = allocate_register_64((uint64_t *)dst->f.r.rt);
   int rd = allocate_register_64_w((uint64_t *)dst->f.r.rd);

   mov_reg64_reg64(rd, rt);
   shl_reg64_imm8(rd, dst->f.r.sa + 32);
#else
   int rt1 = allocate_64_register1((unsigned int *)dst->f.r.rt);
   int rd1 = allocate_64_register1_w((unsigned int *)dst->f.r.rd);
   int rd2 = allocate_64_register2_w((unsigned int *)dst->f.r.rd);

   mov_reg32_reg32(rd2, rt1);
   shl_reg32_imm8(rd2, dst->f.r.sa);
   xor_reg32_reg32(rd1, rd1);
#endif
#endif
}

void gendsrl32(void)
{
#ifdef INTERPRET_DSRL32
   gencallinterp((native_type)cached_interpreter_table.DSRL32, 0);
#else
#ifdef __x86_64__
   int rt = allocate_register_64((uint64_t *)dst->f.r.rt);
   int rd = allocate_register_64_w((uint64_t *)dst->f.r.rd);

   mov_reg64_reg64(rd, rt);
   shr_reg64_imm8(rd, dst->f.r.sa + 32);
#else
   int rt2 = allocate_64_register2((unsigned int *)dst->f.r.rt);
   int rd1 = allocate_64_register1_w((unsigned int *)dst->f.r.rd);
   int rd2 = allocate_64_register2_w((unsigned int *)dst->f.r.rd);

   mov_reg32_reg32(rd1, rt2);
   shr_reg32_imm8(rd1, dst->f.r.sa);
   xor_reg32_reg32(rd2, rd2);
#endif
#endif
}

void gendsra32(void)
{
#ifdef INTERPRET_DSRA32
   gencallinterp((native_type)cached_interpreter_table.DSRA32, 0);
#else
#ifdef __x86_64__
   int rt = allocate_register_64((uint64_t *)dst->f.r.rt);
   int rd = allocate_register_64_w((uint64_t *)dst->f.r.rd);

   mov_reg64_reg64(rd, rt);
   sar_reg64_imm8(rd, dst->f.r.sa + 32);
#else
   int rt2 = allocate_64_register2((unsigned int *)dst->f.r.rt);
   int rd = allocate_register_w((unsigned int *)dst->f.r.rd);

   mov_reg32_reg32(rd, rt2);
   sar_reg32_imm8(rd, dst->f.r.sa);
#endif
#endif
}

/* Global functions */

static void genbc1f_test(void)
{
#if defined(__x86_64__)
   test_m32rel_imm32((uint32_t*)&FCR31, 0x800000);
   sete_m8rel((uint8_t *) &branch_taken);
#else
   test_m32_imm32((uint32_t*)&FCR31, 0x800000);
   jne_rj(12);
   mov_m32_imm32((uint32_t*)(&branch_taken), 1); // 10
   jmp_imm_short(10); // 2
   mov_m32_imm32((uint32_t*)(&branch_taken), 0); // 10
#endif
}

static void genbc1t_test(void)
{
#if defined(__x86_64__)
   test_m32rel_imm32((uint32_t*)&FCR31, 0x800000);
   setne_m8rel((uint8_t *) &branch_taken);
#else
   test_m32_imm32((uint32_t*)&FCR31, 0x800000);
   je_rj(12);
   mov_m32_imm32((uint32_t*)(&branch_taken), 1); // 10
   jmp_imm_short(10); // 2
   mov_m32_imm32((uint32_t*)(&branch_taken), 0); // 10
#endif
}

void genbc1f(void)
{
#ifdef INTERPRET_BC1F
   gencallinterp((native_type)cached_interpreter_table.BC1F, 1);
#else
   if ((dst->addr & 0xFFF) == 0xFFC||no_compiled_jump)
   {
      gencallinterp((native_type)cached_interpreter_table.BC1F, 1);
      return;
   }
   
   gencheck_cop1_unusable();
   genbc1f_test();
   gendelayslot();
   gentest();
#endif
}

void genbc1f_out(void)
{
#ifdef INTERPRET_BC1F_OUT
   gencallinterp((native_type)cached_interpreter_table.BC1F_OUT, 1);
#else
   if ((dst->addr & 0xFFF) == 0xFFC||no_compiled_jump)
   {
      gencallinterp((native_type)cached_interpreter_table.BC1F_OUT, 1);
      return;
   }

   gencheck_cop1_unusable();
   genbc1f_test();
   gendelayslot();
   gentest_out();
#endif
}

void genbc1f_idle(void)
{
#ifdef INTERPRET_BC1F_IDLE
   gencallinterp((native_type)cached_interpreter_table.BC1F_IDLE, 1);
#else
   if ((dst->addr & 0xFFF) == 0xFFC||no_compiled_jump)
   {
      gencallinterp((native_type)cached_interpreter_table.BC1F_IDLE, 1);
      return;
   }

   gencheck_cop1_unusable();
   genbc1f_test();
   gentest_idle();
   genbc1f();
#endif
}

void genbc1t(void)
{
#ifdef INTERPRET_BC1T
   gencallinterp((native_type)cached_interpreter_table.BC1T, 1);
#else
   if ((dst->addr & 0xFFF) == 0xFFC||no_compiled_jump)
   {
      gencallinterp((native_type)cached_interpreter_table.BC1T, 1);
      return;
   }

   gencheck_cop1_unusable();
   genbc1t_test();
   gendelayslot();
   gentest();
#endif
}

void genbc1t_out(void)
{
#ifdef INTERPRET_BC1T_OUT
   gencallinterp((native_type)cached_interpreter_table.BC1T_OUT, 1);
#else
   if ((dst->addr & 0xFFF) == 0xFFC||no_compiled_jump)
   {
      gencallinterp((native_type)cached_interpreter_table.BC1T_OUT, 1);
      return;
   }

   gencheck_cop1_unusable();
   genbc1t_test();
   gendelayslot();
   gentest_out();
#endif
}

void genbc1t_idle(void)
{
#ifdef INTERPRET_BC1T_IDLE
   gencallinterp((native_type)cached_interpreter_table.BC1T_IDLE, 1);
#else
   if ((dst->addr & 0xFFF) == 0xFFC||no_compiled_jump)
   {
      gencallinterp((native_type)cached_interpreter_table.BC1T_IDLE, 1);
      return;
   }

   gencheck_cop1_unusable();
   genbc1t_test();
   gentest_idle();
   genbc1t();
#endif
}

void genbc1fl(void)
{
#ifdef INTERPRET_BC1FL
   gencallinterp((native_type)cached_interpreter_table.BC1FL, 1);
#else
   if ((dst->addr & 0xFFF) == 0xFFC||no_compiled_jump)
   {
      gencallinterp((native_type)cached_interpreter_table.BC1FL, 1);
      return;
   }

   gencheck_cop1_unusable();
   genbc1f_test();
   free_all_registers();
   gentestl();
#endif
}

void genbc1fl_out(void)
{
#ifdef INTERPRET_BC1FL_OUT
   gencallinterp((native_type)cached_interpreter_table.BC1FL_OUT, 1);
#else
   if ((dst->addr & 0xFFF) == 0xFFC||no_compiled_jump)
   {
      gencallinterp((native_type)cached_interpreter_table.BC1FL_OUT, 1);
      return;
   }

   gencheck_cop1_unusable();
   genbc1f_test();
   free_all_registers();
   gentestl_out();
#endif
}

void genbc1fl_idle(void)
{
#ifdef INTERPRET_BC1FL_IDLE
   gencallinterp((native_type)cached_interpreter_table.BC1FL_IDLE, 1);
#else
   if ((dst->addr & 0xFFF) == 0xFFC||no_compiled_jump)
   {
      gencallinterp((native_type)cached_interpreter_table.BC1FL_IDLE, 1);
      return;
   }

   gencheck_cop1_unusable();
   genbc1f_test();
   gentest_idle();
   genbc1fl();
#endif
}

void genbc1tl(void)
{
#ifdef INTERPRET_BC1TL
   gencallinterp((native_type)cached_interpreter_table.BC1TL, 1);
#else
   if ((dst->addr & 0xFFF) == 0xFFC||no_compiled_jump)
   {
      gencallinterp((native_type)cached_interpreter_table.BC1TL, 1);
      return;
   }

   gencheck_cop1_unusable();
   genbc1t_test();
   free_all_registers();
   gentestl();
#endif
}

void genbc1tl_out(void)
{
#ifdef INTERPRET_BC1TL_OUT
   gencallinterp((native_type)cached_interpreter_table.BC1TL_OUT, 1);
#else
   if ((dst->addr & 0xFFF) == 0xFFC||no_compiled_jump)
   {
      gencallinterp((native_type)cached_interpreter_table.BC1TL_OUT, 1);
      return;
   }

   gencheck_cop1_unusable();
   genbc1t_test();
   free_all_registers();
   gentestl_out();
#endif
}

void genbc1tl_idle(void)
{
#ifdef INTERPRET_BC1TL_IDLE
   gencallinterp((native_type)cached_interpreter_table.BC1TL_IDLE, 1);
#else
   if ((dst->addr & 0xFFF) == 0xFFC||no_compiled_jump)
   {
      gencallinterp((native_type)cached_interpreter_table.BC1TL_IDLE, 1);
      return;
   }

   gencheck_cop1_unusable();
   genbc1t_test();
   gentest_idle();
   genbc1tl();
#endif
}

static void genbltz_test(void)
{
   int rs_64bit = is64((unsigned int *)dst->f.i.rs);

   if (rs_64bit == 0)
   {
#ifdef __x86_64__
      int rs = allocate_register_32((unsigned int *)dst->f.i.rs);
#else
      int rs = allocate_register((unsigned int *)dst->f.i.rs);
#endif

      cmp_reg32_imm32(rs, 0);
#ifdef __x86_64__
      setl_m8rel((unsigned char *) &branch_taken);
#else
      jge_rj(12);
      mov_m32_imm32((unsigned int *)(&branch_taken), 1); // 10
      jmp_imm_short(10); // 2
      mov_m32_imm32((unsigned int *)(&branch_taken), 0); // 10
#endif
   }
   else if (rs_64bit == -1)
   {
#ifdef __x86_64__
      cmp_m32rel_imm32(((unsigned int *)dst->f.i.rs)+1, 0);
      setl_m8rel((unsigned char *) &branch_taken);
#else
      cmp_m32_imm32(((unsigned int *)dst->f.i.rs)+1, 0);
      jge_rj(12);
      mov_m32_imm32((unsigned int *)(&branch_taken), 1); // 10
      jmp_imm_short(10); // 2
      mov_m32_imm32((unsigned int *)(&branch_taken), 0); // 10
#endif
   }
   else
   {
#ifdef __x86_64__
      int rs = allocate_register_64((uint64_t*)dst->f.i.rs);

      cmp_reg64_imm8(rs, 0);
      setl_m8rel((unsigned char *) &branch_taken);
#else
      int rs2 = allocate_64_register2((unsigned int *)dst->f.i.rs);

      cmp_reg32_imm32(rs2, 0);
      jge_rj(12);
      mov_m32_imm32((unsigned int *)(&branch_taken), 1); // 10
      jmp_imm_short(10); // 2
      mov_m32_imm32((unsigned int *)(&branch_taken), 0); // 10
#endif
   }
}

void genbltz(void)
{
#ifdef INTERPRET_BLTZ
   gencallinterp((native_type)cached_interpreter_table.BLTZ, 1);
#else
   if ((dst->addr & 0xFFF) == 0xFFC||no_compiled_jump)
   {
      gencallinterp((native_type)cached_interpreter_table.BLTZ, 1);
      return;
   }

   genbltz_test();
   gendelayslot();
   gentest();
#endif
}

void genbltz_out(void)
{
#ifdef INTERPRET_BLTZ_OUT
   gencallinterp((native_type)cached_interpreter_table.BLTZ_OUT, 1);
#else
   if ((dst->addr & 0xFFF) == 0xFFC||no_compiled_jump)
   {
      gencallinterp((native_type)cached_interpreter_table.BLTZ_OUT, 1);
      return;
   }

   genbltz_test();
   gendelayslot();
   gentest_out();
#endif
}

void genbltz_idle(void)
{
#ifdef INTERPRET_BLTZ_IDLE
   gencallinterp((native_type)cached_interpreter_table.BLTZ_IDLE, 1);
#else
   if ((dst->addr & 0xFFF) == 0xFFC||no_compiled_jump)
   {
      gencallinterp((native_type)cached_interpreter_table.BLTZ_IDLE, 1);
      return;
   }

   genbltz_test();
   gentest_idle();
   genbltz();
#endif
}

static void genbgez_test(void)
{
   int rs_64bit = is64((unsigned int *)dst->f.i.rs);

   if (rs_64bit == 0)
   {
#ifdef __x86_64__
      int rs = allocate_register_32((unsigned int *)dst->f.i.rs);
      cmp_reg32_imm32(rs, 0);
      setge_m8rel((unsigned char *) &branch_taken);
#else
      int rs = allocate_register((unsigned int*)dst->f.i.rs);
      cmp_reg32_imm32(rs, 0);
      jl_rj(12);
      mov_m32_imm32((unsigned int *)(&branch_taken), 1); // 10
      jmp_imm_short(10); // 2
      mov_m32_imm32((unsigned int *)(&branch_taken), 0); // 10
#endif
   }
   else if (rs_64bit == -1)
   {
#ifdef __x86_64__
      cmp_m32rel_imm32(((unsigned int *)dst->f.i.rs)+1, 0);
      setge_m8rel((unsigned char *) &branch_taken);
#else
      cmp_m32_imm32(((unsigned int *)dst->f.i.rs)+1, 0);
      jl_rj(12);
      mov_m32_imm32((unsigned int *)(&branch_taken), 1); // 10
      jmp_imm_short(10); // 2
      mov_m32_imm32((unsigned int *)(&branch_taken), 0); // 10
#endif
   }
   else
   {
#ifdef __x86_64__
      int rs = allocate_register_64((uint64_t*)dst->f.i.rs);
      cmp_reg64_imm8(rs, 0);
      setge_m8rel((unsigned char *) &branch_taken);
#else
      int rs2 = allocate_64_register2((unsigned int *)dst->f.i.rs);

      cmp_reg32_imm32(rs2, 0);
      jl_rj(12);
      mov_m32_imm32((unsigned int *)(&branch_taken), 1); // 10
      jmp_imm_short(10); // 2
      mov_m32_imm32((unsigned int *)(&branch_taken), 0); // 10
#endif
   }
}

void genbgez(void)
{
#ifdef INTERPRET_BGEZ
   gencallinterp((native_type)cached_interpreter_table.BGEZ, 1);
#else
   if ((dst->addr & 0xFFF) == 0xFFC||no_compiled_jump)
   {
      gencallinterp((native_type)cached_interpreter_table.BGEZ, 1);
      return;
   }

   genbgez_test();
   gendelayslot();
   gentest();
#endif
}

void genbgez_out(void)
{
#ifdef INTERPRET_BGEZ_OUT
   gencallinterp((native_type)cached_interpreter_table.BGEZ_OUT, 1);
#else
   if ((dst->addr & 0xFFF) == 0xFFC||no_compiled_jump)
   {
      gencallinterp((native_type)cached_interpreter_table.BGEZ_OUT, 1);
      return;
   }

   genbgez_test();
   gendelayslot();
   gentest_out();
#endif
}

void genbgez_idle(void)
{
#ifdef INTERPRET_BGEZ_IDLE
   gencallinterp((native_type)cached_interpreter_table.BGEZ_IDLE, 1);
#else
   if ((dst->addr & 0xFFF) == 0xFFC||no_compiled_jump)
   {
      gencallinterp((native_type)cached_interpreter_table.BGEZ_IDLE, 1);
      return;
   }

   genbgez_test();
   gentest_idle();
   genbgez();
#endif
}

void genbltzl(void)
{
#ifdef INTERPRET_BLTZL
   gencallinterp((native_type)cached_interpreter_table.BLTZL, 1);
#else
   if ((dst->addr & 0xFFF) == 0xFFC||no_compiled_jump)
   {
      gencallinterp((native_type)cached_interpreter_table.BLTZL, 1);
      return;
   }

   genbltz_test();
   free_all_registers();
   gentestl();
#endif
}

void genbltzl_out(void)
{
#ifdef INTERPRET_BLTZL_OUT
   gencallinterp((native_type)cached_interpreter_table.BLTZL_OUT, 1);
#else
   if ((dst->addr & 0xFFF) == 0xFFC||no_compiled_jump)
   {
      gencallinterp((native_type)cached_interpreter_table.BLTZL_OUT, 1);
      return;
   }

   genbltz_test();
   free_all_registers();
   gentestl_out();
#endif
}

void genbltzl_idle(void)
{
#ifdef INTERPRET_BLTZL_IDLE
   gencallinterp((native_type)cached_interpreter_table.BLTZL_IDLE, 1);
#else
   if ((dst->addr & 0xFFF) == 0xFFC||no_compiled_jump)
   {
      gencallinterp((native_type)cached_interpreter_table.BLTZL_IDLE, 1);
      return;
   }

   genbltz_test();
   gentest_idle();
   genbltzl();
#endif
}

void genbgezl(void)
{
#ifdef INTERPRET_BGEZL
   gencallinterp((native_type)cached_interpreter_table.BGEZL, 1);
#else
   if ((dst->addr & 0xFFF) == 0xFFC||no_compiled_jump)
   {
      gencallinterp((native_type)cached_interpreter_table.BGEZL, 1);
      return;
   }

   genbgez_test();
   free_all_registers();
   gentestl();
#endif
}

void genbgezl_out(void)
{
#ifdef INTERPRET_BGEZL_OUT
   gencallinterp((native_type)cached_interpreter_table.BGEZL_OUT, 1);
#else
   if ((dst->addr & 0xFFF) == 0xFFC||no_compiled_jump)
   {
      gencallinterp((native_type)cached_interpreter_table.BGEZL_OUT, 1);
      return;
   }

   genbgez_test();
   free_all_registers();
   gentestl_out();
#endif
}

void genbgezl_idle(void)
{
#ifdef INTERPRET_BGEZL_IDLE
   gencallinterp((native_type)cached_interpreter_table.BGEZL_IDLE, 1);
#else
   if ((dst->addr & 0xFFF) == 0xFFC||no_compiled_jump)
   {
      gencallinterp((native_type)cached_interpreter_table.BGEZL_IDLE, 1);
      return;
   }

   genbgez_test();
   gentest_idle();
   genbgezl();
#endif
}

static void genbranchlink(void)
{
   int r31_64bit = is64((unsigned int*)&reg[31]);

   if (r31_64bit == 0)
   {
#ifdef __x86_64__
      int r31 = allocate_register_32_w((unsigned int *)&reg[31]);

      mov_reg32_imm32(r31, dst->addr+8);
#else
      int r31 = allocate_register_w((unsigned int *)&reg[31]);

      mov_reg32_imm32(r31, dst->addr+8);
#endif
   }
   else if (r31_64bit == -1)
   {
#ifdef __x86_64__
      mov_m32rel_imm32((unsigned int *)&reg[31], dst->addr + 8);
      if (dst->addr & 0x80000000)
         mov_m32rel_imm32(((unsigned int *)&reg[31])+1, 0xFFFFFFFF);
      else
         mov_m32rel_imm32(((unsigned int *)&reg[31])+1, 0);
#else
      mov_m32_imm32((unsigned int *)&reg[31], dst->addr + 8);
      if (dst->addr & 0x80000000)
         mov_m32_imm32(((unsigned int *)&reg[31])+1, 0xFFFFFFFF);
      else
         mov_m32_imm32(((unsigned int *)&reg[31])+1, 0);
#endif
   }
   else
   {
#ifdef __x86_64__
      int r31 = allocate_register_64_w((uint64_t*)&reg[31]);

      mov_reg32_imm32(r31, dst->addr+8);
      movsxd_reg64_reg32(r31, r31);
#else
      int r311 = allocate_64_register1_w((unsigned int *)&reg[31]);
      int r312 = allocate_64_register2_w((unsigned int *)&reg[31]);

      mov_reg32_imm32(r311, dst->addr+8);
      if (dst->addr & 0x80000000)
         mov_reg32_imm32(r312, 0xFFFFFFFF);
      else
         mov_reg32_imm32(r312, 0);
#endif
   }
}

void genbltzal(void)
{
#ifdef INTERPRET_BLTZAL
   gencallinterp((native_type)cached_interpreter_table.BLTZAL, 1);
#else
   if ((dst->addr & 0xFFF) == 0xFFC||no_compiled_jump)
   {
      gencallinterp((native_type)cached_interpreter_table.BLTZAL, 1);
      return;
   }

   genbltz_test();
   genbranchlink();
   gendelayslot();
   gentest();
#endif
}

void genbltzal_out(void)
{
#ifdef INTERPRET_BLTZAL_OUT
   gencallinterp((native_type)cached_interpreter_table.BLTZAL_OUT, 1);
#else
   if ((dst->addr & 0xFFF) == 0xFFC||no_compiled_jump)
   {
      gencallinterp((native_type)cached_interpreter_table.BLTZAL_OUT, 1);
      return;
   }

   genbltz_test();
   genbranchlink();
   gendelayslot();
   gentest_out();
#endif
}

void genbltzal_idle(void)
{
#ifdef INTERPRET_BLTZAL_IDLE
   gencallinterp((native_type)cached_interpreter_table.BLTZAL_IDLE, 1);
#else
   if ((dst->addr & 0xFFF) == 0xFFC||no_compiled_jump)
   {
      gencallinterp((native_type)cached_interpreter_table.BLTZAL_IDLE, 1);
      return;
   }

   genbltz_test();
   genbranchlink();
   gentest_idle();
   genbltzal();
#endif
}

void genbgezal(void)
{
#ifdef INTERPRET_BGEZAL
   gencallinterp((native_type)cached_interpreter_table.BGEZAL, 1);
#else
   if ((dst->addr & 0xFFF) == 0xFFC||no_compiled_jump)
   {
      gencallinterp((native_type)cached_interpreter_table.BGEZAL, 1);
      return;
   }

   genbgez_test();
   genbranchlink();
   gendelayslot();
   gentest();
#endif
}

void genbgezal_out(void)
{
#ifdef INTERPRET_BGEZAL_OUT
   gencallinterp((native_type)cached_interpreter_table.BGEZAL_OUT, 1);
#else
   if ((dst->addr & 0xFFF) == 0xFFC||no_compiled_jump)
   {
      gencallinterp((native_type)cached_interpreter_table.BGEZAL_OUT, 1);
      return;
   }

   genbgez_test();
   genbranchlink();
   gendelayslot();
   gentest_out();
#endif
}

void genbgezal_idle(void)
{
#ifdef INTERPRET_BGEZAL_IDLE
   gencallinterp((native_type)cached_interpreter_table.BGEZAL_IDLE, 1);
#else
   if ((dst->addr & 0xFFF) == 0xFFC||no_compiled_jump)
   {
      gencallinterp((native_type)cached_interpreter_table.BGEZAL_IDLE, 1);
      return;
   }

   genbgez_test();
   genbranchlink();
   gentest_idle();
   genbgezal();
#endif
}

void genbltzall(void)
{
#ifdef INTERPRET_BLTZALL
   gencallinterp((native_type)cached_interpreter_table.BLTZALL, 1);
#else
   if ((dst->addr & 0xFFF) == 0xFFC||no_compiled_jump)
   {
      gencallinterp((native_type)cached_interpreter_table.BLTZALL, 1);
      return;
   }

   genbltz_test();
   genbranchlink();
   free_all_registers();
   gentestl();
#endif
}

void genbltzall_out(void)
{
#ifdef INTERPRET_BLTZALL_OUT
   gencallinterp((native_type)cached_interpreter_table.BLTZALL_OUT, 1);
#else
   if ((dst->addr & 0xFFF) == 0xFFC||no_compiled_jump)
   {
      gencallinterp((native_type)cached_interpreter_table.BLTZALL_OUT, 1);
      return;
   }

   genbltz_test();
   genbranchlink();
   free_all_registers();
   gentestl_out();
#endif
}

void genbltzall_idle(void)
{
#ifdef INTERPRET_BLTZALL_IDLE
   gencallinterp((native_type)cached_interpreter_table.BLTZALL_IDLE, 1);
#else
   if ((dst->addr & 0xFFF) == 0xFFC||no_compiled_jump)
   {
      gencallinterp((native_type)cached_interpreter_table.BLTZALL_IDLE, 1);
      return;
   }

   genbltz_test();
   genbranchlink();
   gentest_idle();
   genbltzall();
#endif
}

void genbgezall(void)
{
#ifdef INTERPRET_BGEZALL
   gencallinterp((native_type)cached_interpreter_table.BGEZALL, 1);
#else
   if ((dst->addr & 0xFFF) == 0xFFC||no_compiled_jump)
   {
      gencallinterp((native_type)cached_interpreter_table.BGEZALL, 1);
      return;
   }

   genbgez_test();
   genbranchlink();
   free_all_registers();
   gentestl();
#endif
}

void genbgezall_out(void)
{
#ifdef INTERPRET_BGEZALL_OUT
   gencallinterp((native_type)cached_interpreter_table.BGEZALL_OUT, 1);
#else
   if ((dst->addr & 0xFFF) == 0xFFC||no_compiled_jump)
   {
      gencallinterp((native_type)cached_interpreter_table.BGEZALL_OUT, 1);
      return;
   }

   genbgez_test();
   genbranchlink();
   free_all_registers();
   gentestl_out();
#endif
}

void genbgezall_idle(void)
{
#ifdef INTERPRET_BGEZALL_IDLE
   gencallinterp((native_type)cached_interpreter_table.BGEZALL_IDLE, 1);
#else
   if ((dst->addr & 0xFFF) == 0xFFC||no_compiled_jump)
   {
      gencallinterp((native_type)cached_interpreter_table.BGEZALL_IDLE, 1);
      return;
   }

   genbgez_test();
   genbranchlink();
   gentest_idle();
   genbgezall();
#endif
}


/* TLB instructions */

void gentlbp(void)
{
   gencallinterp((native_type)cached_interpreter_table.TLBP, 0);
}

void gentlbr(void)
{
   gencallinterp((native_type)cached_interpreter_table.TLBR, 0);
}

void gentlbwr(void)
{
   gencallinterp((native_type)cached_interpreter_table.TLBWR, 0);
}

void gentlbwi(void)
{
   gencallinterp((native_type)cached_interpreter_table.TLBWI, 0);
}

/* special instructions */

void generet(void)
{
   /* ERET redirects through generic_jump_to; its native continuation is bypassed. */
   gencallinterp((native_type)cached_interpreter_table.ERET, 0);
}

/* COP1 D instructions */

/* DYNAREC_FPU_INLINE (on by default; Makefile DYNAREC_FPU_INLINE=0 turns it
 * off): ADD/SUB/MUL/DIV.S/D run natively on SSE when the shared implementation
 * (fpu_ops.c) would do nothing but the plain operation, and call it otherwise.
 * The operation runs under the guest MXCSR (fpu_guest_mxcsr) between saves
 * and restores of the host's; its flags then hold exactly this operation's
 * conditions. Operand classes need no test: a subnormal operand raises DE
 * (except in a division by zero, where x86 reports only ZE: hence ZE always
 * takes the shared implementation, found by emu.unit.cpu_fpu_inline), a
 * VR4300 quiet NaN (an x86 signaling NaN) IE, a VR4300 signaling NaN gives a
 * NaN result. The native result stands when no flag of fpu_slow_mask is set
 * (IE, DE, ZE and UE always, OE and PE when enabled) and it is neither
 * subnormal nor NaN; FCR31's causes and flags are then set from the flags,
 * as the shared implementation sets them. Otherwise fd and FCR31 are
 * untouched and the shared instruction runs, taking any exception at this
 * instruction. Off, every operation calls the shared instruction, for
 * comparing the two. */
#ifndef DYNAREC_FPU_INLINE
#define DYNAREC_FPU_INLINE 1
#endif

#if defined(__x86_64__) && DYNAREC_FPU_INLINE
/* A binary32 product has at most 48 significant bits. For addition,
 * aligning two 24-bit significands with an exponent gap of 0..28 takes
 * at most 52 bits plus a carry. At a gap of 29 their bits are disjoint.
 * Both operations are then exact in binary64, under any host rounding
 * mode, with no host exception flags raised.
 * For a wider gap the smaller nonzero operand is below half an ulp on
 * either side of the larger operand, including at a power of two.
 *
 * Use integer round-to-nearest-even to narrow the exact result. Defer
 * other rounding modes, exceptional inputs/results and enabled inexact
 * to the same instruction as the interpreter. */
static inline uint64_t nearest_single(uint32_t a, uint32_t b, int multiply)
{
   uint32_t magnitude_a = a & 0x7fffffffu, magnitude_b = b & 0x7fffffffu;
   unsigned exp_a = magnitude_a >> 23, exp_b = magnitude_b >> 23;
   uint32_t bits;
   int inexact = 0;
   if ((FCR31 & 3) || exp_a == 255 || exp_b == 255
       || (!exp_a && magnitude_a) || (!exp_b && magnitude_b))
      return UINT64_MAX;

   if (!magnitude_a || !magnitude_b)
   {
      if (multiply)
         bits = (a ^ b) & 0x80000000u;
      else if (!magnitude_a && !magnitude_b)
         bits = a & b;
      else
         bits = magnitude_a ? a : b;
   }
   else if (!multiply && (exp_a > exp_b + 29 || exp_b > exp_a + 29))
   {
      bits = exp_a > exp_b ? a : b;
      inexact = 1;
   }
   else if (!multiply && (a ^ b) == 0x80000000u)
      bits = 0;
   else
   {
      double exact, double_b;
      uint64_t wide, magnitude;
      uint32_t sign;
      float float_a, float_b;
      memcpy(&float_a, &a, sizeof(float_a));
      memcpy(&float_b, &b, sizeof(float_b));
      /* Keep the floating operations inside the proven operand range even
       * under -ffast-math. Subnormal operands must never reach CVTSS2SD. */
      __asm__ volatile("cvtss2sd %1, %0" : "=x"(exact) : "x"(float_a));
      __asm__ volatile("cvtss2sd %1, %0" : "=x"(double_b) : "x"(float_b));
      if (multiply)
         __asm__ volatile("mulsd %1, %0" : "+x"(exact) : "x"(double_b));
      else
         __asm__ volatile("addsd %1, %0" : "+x"(exact) : "x"(double_b));
      memcpy(&wide, &exact, sizeof(wide));
      magnitude = wide & UINT64_C(0x7fffffffffffffff);
      /* Keep both the exact and rounded result in the normal binary32
       * range. Values at the upper boundary use the shared overflow rule. */
      if (magnitude < ((UINT64_C(1023) - 126) << 52) || magnitude >= ((UINT64_C(1023) + 127) << 52))
         return UINT64_MAX;
      sign = (uint32_t)(wide >> 32) & 0x80000000u;
      inexact = (magnitude & ((UINT64_C(1) << 29) - 1)) != 0;
      magnitude += ((UINT64_C(1) << 28) - 1) + ((magnitude >> 29) & 1);
      bits = sign | ((uint32_t)(magnitude >> 29) - ((1023u - 127u) << 23));
   }
   if (inexact && (FCR31 & 0x80))
      return UINT64_MAX;
   FCR31 = (FCR31 & ~0x3f000u) | (inexact ? 0x1004u : 0);
   return bits;
}

static uint64_t single_add(uint32_t a, uint32_t b)
{
   return nearest_single(a, b, 0);
}

static uint64_t single_sub(uint32_t a, uint32_t b)
{
   return nearest_single(a, b ^ 0x80000000u, 0);
}

static uint64_t single_mul(uint32_t a, uint32_t b)
{
   return nearest_single(a, b, 1);
}

/* A single result occupies the low word of the whole destination FGR.
 * UINT64_MAX requests the shared instruction with both operands untouched. */
static void gen_nearest_single(native_type arithmetic, native_type interp)
{
#ifdef _WIN32
   const unsigned int a = RCX, b = RDX;
#else
   const unsigned int a = RDI, b = RSI;
#endif
   unsigned int slow, done;
   gencheck_cop1_unusable();
   mov_xreg64_m64rel(a, (uint64_t *)&reg_cop1_fs_simple[dst->f.cf.fs]);
   mov_reg32_preg64(a, a);
   mov_xreg64_m64rel(b, (uint64_t *)&reg_cop1_fgr[dst->f.cf.ft]);
   mov_reg32_preg64(b, b);
   mov_reg64_imm64(RAX, arithmetic);
#ifdef _WIN32
   sub_reg64_imm32(RSP, 32); /* Win64 argument home space. */
#endif
   call_reg64(RAX);
#ifdef _WIN32
   add_reg64_imm32(RSP, 32);
#endif
   put8(0x48); test_reg32_reg32(EAX, EAX); /* TEST RAX, RAX */
   js_rj(0);
   slow = code_length;
   mov_xreg64_m64rel(RCX, (uint64_t *)&reg_cop1_fgr[dst->f.cf.fd]);
   put8(0x48); mov_preg64_reg32(RCX, EAX); /* MOV [RCX], RAX */
   jmp_imm_short(0);
   done = code_length;
   patch_jump8(slow);
   gencall_interp_flushed(RAX, interp);
   patch_jump8(done);
}

static void gen_fpu_arithmetic(int is_double, unsigned char sse_opcode, native_type interp)
{
   unsigned int slow_flags, slow_subnormal, slow_nan, done;
   gencheck_cop1_unusable();
   if (is_double)
      mov_xreg64_m64rel(RAX, (uint64_t *)(&reg_cop1_double[dst->f.cf.fs]));
   else
      mov_xreg64_m64rel(RAX, (uint64_t *)(&reg_cop1_fs_simple[dst->f.cf.fs]));
   movs_xmm_preg64(is_double, 0, RAX);
   if (sse_opcode != 0x51 && sse_opcode != 0x5a) /* SQRT and CVT have one input. */
   {
      mov_xreg64_m64rel(RAX, (uint64_t *)(&reg_cop1_fgr[dst->f.cf.ft]));
      movs_xmm_preg64(is_double, 1, RAX);
   }
   stmxcsr_m32rel(&fpu_host_mxcsr);
   ldmxcsr_m32rel(&fpu_guest_mxcsr);
   sse_arith_xmm_xmm(is_double, sse_opcode, 0, sse_opcode == 0x51 || sse_opcode == 0x5a ? 0 : 1);
   if (sse_opcode == 0x5a)
      is_double = !is_double; /* conversion reverses the result precision */
   stmxcsr_m32rel(&fpu_mxcsr_after);
   ldmxcsr_m32rel(&fpu_host_mxcsr);
   mov_xreg32_m32rel(EAX, &fpu_mxcsr_after);
   mov_xreg32_m32rel(ECX, &fpu_slow_mask);
   test_reg32_reg32(EAX, ECX);
   jne_rj(0);
   slow_flags = code_length;
   if (is_double)
   {
      /* t = 2 |bits|: subnormal for t - 2 below 0x1FFFFFFFFFFFFD, NaN above 0xFFE0... */
      movq_reg64_xmm(RCX, 0);
      shl_reg64_imm8(RCX, 1);
      mov_reg64_reg64(RDX, RCX);
      sub_reg64_imm32(RDX, 2);
      mov_reg64_imm64(RSI, UINT64_C(0x001FFFFFFFFFFFFD));
      cmp_reg64_reg64(RDX, RSI);
      jb_rj(0);
      slow_subnormal = code_length;
      mov_reg64_imm64(RSI, UINT64_C(0xFFE0000000000000));
      cmp_reg64_reg64(RCX, RSI);
      ja_rj(0);
      slow_nan = code_length;
   }
   else
   {
      /* t = |bits|: subnormal for t - 1 below 0x7FFFFF, NaN above 0x7F800000 */
      movd_reg32_xmm(ECX, 0);
      and_reg32_imm32(ECX, 0x7FFFFFFF);
      mov_reg32_reg32(EDX, ECX);
      sub_reg64_imm32(RDX, 1);
      cmp_reg32_imm32(EDX, 0x007FFFFF);
      jb_rj(0);
      slow_subnormal = code_length;
      cmp_reg32_imm32(ECX, 0x7F800000);
      ja_rj(0);
      slow_nan = code_length;
   }
   and_reg32_imm32(EAX, 0x3F);
   mov_reg64_imm64(RDX, (uint64_t)fpu_fcsr_of_mxcsr);
   mov_reg64_preg64x8preg64(RAX, RAX, RDX);
   mov_xreg32_m32rel(ECX, (unsigned int *)&FCR31);
   and_reg32_imm32(ECX, ~UINT32_C(0x3F000));
   or_reg64_reg64(RCX, RAX);
   mov_m32rel_xreg32((unsigned int *)&FCR31, ECX);
   mov_xreg64_m64rel(RAX, (uint64_t *)(&reg_cop1_fgr[dst->f.cf.fd]));
   movs_preg64_xmm(is_double, RAX, 0);
   if (!is_double)
      mov_preg64pimm8_imm32(RAX, 4, 0); /* a 32-bit result clears bits 63:32 */
   jmp_imm_short(0);
   done = code_length;
   patch_jump8(slow_flags);
   patch_jump8(slow_subnormal);
   patch_jump8(slow_nan);
   gencall_interp_flushed(RAX, interp);
   patch_jump8(done);
}

/* Every signed word fits exactly in binary64. In binary32 the contiguous
 * interval [-2^24, 2^24] is exact under any host rounding mode. Other
 * words use the shared operation for guest rounding and exception flags. */
static void gen_cvt_from_word(int dbl)
{
   unsigned int slow = 0, done;
   gencheck_cop1_unusable();
   mov_xreg64_m64rel(RAX, (uint64_t *)&reg_cop1_fs_simple[dst->f.cf.fs]);
   mov_reg32_preg64(EAX, RAX);
   if (!dbl)
   {
      mov_reg32_reg32(ECX, EAX);
      add_reg32_imm32(ECX, 1u << 24);
      cmp_reg32_imm32(ECX, 1u << 25);
      ja_rj(0);
      slow = code_length;
   }
   /* CVTSI2SS/SD xmm0, eax */
   put8(dbl ? 0xf2 : 0xf3); put8(0x0f); put8(0x2a); put8(0xc0);
   and_m32rel_imm32(&FCR31, ~0x3f000u);
   mov_xreg64_m64rel(RAX, (uint64_t *)&reg_cop1_fgr[dst->f.cf.fd]);
   movs_preg64_xmm(dbl, RAX, 0);
   if (!dbl)
   {
      mov_preg64pimm8_imm32(RAX, 4, 0);
      jmp_imm_short(0);
      done = code_length;
      patch_jump8(slow);
      gencall_interp_flushed(RAX, (native_type)cached_interpreter_table.CVT_S_W);
      patch_jump8(done);
   }
}

/* Keep subnormal/NaN handling in the shared instruction. On normal inputs
 * ABS/NEG are exact bit operations independent of rounding and enables. */
static void gen_fpu_sign(int dbl, int negate, native_type interp)
{
   unsigned int slow, done;
   gencheck_cop1_unusable();
   mov_xreg64_m64rel(RAX, dbl ? (uint64_t *)&reg_cop1_double[dst->f.cf.fs] :
                                (uint64_t *)&reg_cop1_fs_simple[dst->f.cf.fs]);
   mov_reg32_preg64(EDX, RAX);
   if (dbl)
      mov_reg32_preg64pimm32(EAX, RAX, 4);
   else
      mov_reg32_reg32(EAX, EDX);
   mov_reg32_reg32(ECX, EAX);
   shr_reg32_imm8(ECX, dbl ? 20 : 23);
   and_reg32_imm32(ECX, dbl ? 2047 : 255);
   add_reg32_imm32(ECX, -1);
   cmp_reg32_imm32(ECX, dbl ? 2045 : 253);
   ja_rj(0);
   slow = code_length;
   if (negate)
      xor_reg32_imm32(EAX, 0x80000000);
   else
      and_reg32_imm32(EAX, 0x7fffffff);
   and_m32rel_imm32(&FCR31, ~0x3f000u);
   mov_xreg64_m64rel(RCX, (uint64_t *)&reg_cop1_fgr[dst->f.cf.fd]);
   mov_preg64_reg32(RCX, dbl ? EDX : EAX);
   if (dbl)
      mov_preg64pimm32_reg32(RCX, 4, EAX);
   else
      mov_preg64pimm8_imm32(RCX, 4, 0);
   jmp_imm_short(0);
   done = code_length;
   patch_jump8(slow);
   gencall_interp_flushed(RAX, interp);
   patch_jump8(done);
}

/* CVT and TRUNC to word. x86 can round an out-of-range negative input
 * to INT_MIN, representable on x86 but rejected by the VR4300. Recheck that
 * sentinel in C. Subnormal inputs must trap even when x86 truncates to 0. */
static void gen_fpu_to_word(int dbl, int truncate, native_type interp)
{
   unsigned int slow_input, slow_range, slow_flags, done;
   gencheck_cop1_unusable();
   mov_xreg64_m64rel(RAX, dbl ? (uint64_t *)&reg_cop1_double[dst->f.cf.fs] :
                                (uint64_t *)&reg_cop1_fs_simple[dst->f.cf.fs]);
   if (dbl)
      mov_reg32_preg64pimm32(ECX, RAX, 4);
   else
      mov_reg32_preg64(ECX, RAX);
   test_reg32_imm32(ECX, dbl ? 0x7ff00000 : 0x7f800000);
   je_rj(0);
   slow_input = code_length;
   stmxcsr_m32rel(&fpu_host_mxcsr);
   ldmxcsr_m32rel(&fpu_guest_mxcsr);
   /* CVT[T]SS/SD2SI edx,[rax] */
   put8(dbl ? 0xf2 : 0xf3); put8(0x0f); put8(truncate ? 0x2c : 0x2d); put8(0x10);
   stmxcsr_m32rel(&fpu_mxcsr_after);
   ldmxcsr_m32rel(&fpu_host_mxcsr);
   cmp_reg32_imm32(EDX, 0x80000000);
   je_rj(0);
   slow_range = code_length;
   mov_xreg32_m32rel(EAX, &fpu_mxcsr_after);
   mov_xreg32_m32rel(ECX, &fpu_slow_mask);
   test_reg32_reg32(EAX, ECX);
   jne_rj(0);
   slow_flags = code_length;
   /* Only the inexact flag (PE) is possible on the accepted range. */
   shr_reg32_imm8(EAX, 5);
   and_reg32_imm32(EAX, 1);
   put8(0x69); put8(0xc0); put32(0x1004); /* IMUL eax,eax,cause_I | flag_I */
   mov_xreg32_m32rel(ECX, &FCR31);
   and_reg32_imm32(ECX, ~0x3f000u);
   or_reg64_reg64(RAX, RCX);
   mov_m32rel_xreg32(&FCR31, EAX);
   mov_xreg64_m64rel(RAX, (uint64_t *)&reg_cop1_fgr[dst->f.cf.fd]);
   mov_preg64_reg32(RAX, EDX);
   mov_preg64pimm8_imm32(RAX, 4, 0);
   jmp_imm_short(0);
   done = code_length;
   patch_jump8(slow_input);
   patch_jump8(slow_range);
   patch_jump8(slow_flags);
   gencall_interp_flushed(RAX, interp);
   patch_jump8(done);
}

#endif

void genadd_d(void)
{
#if defined(__x86_64__) && DYNAREC_FPU_INLINE
   gen_fpu_arithmetic(1, 0x58, (native_type)cached_interpreter_table.ADD_D);
#else
   gencallinterp((native_type)cached_interpreter_table.ADD_D, 0);
#endif
}

void gensub_d(void)
{
#if defined(__x86_64__) && DYNAREC_FPU_INLINE
   gen_fpu_arithmetic(1, 0x5C, (native_type)cached_interpreter_table.SUB_D);
#else
   gencallinterp((native_type)cached_interpreter_table.SUB_D, 0);
#endif
}

void genmul_d(void)
{
#if defined(__x86_64__) && DYNAREC_FPU_INLINE
   gen_fpu_arithmetic(1, 0x59, (native_type)cached_interpreter_table.MUL_D);
#else
   gencallinterp((native_type)cached_interpreter_table.MUL_D, 0);
#endif
}

void gendiv_d(void)
{
#if defined(__x86_64__) && DYNAREC_FPU_INLINE
   gen_fpu_arithmetic(1, 0x5E, (native_type)cached_interpreter_table.DIV_D);
#else
   gencallinterp((native_type)cached_interpreter_table.DIV_D, 0);
#endif
}

void gensqrt_d(void)
{
#if defined(__x86_64__) && DYNAREC_FPU_INLINE
   gen_fpu_arithmetic(1, 0x51, (native_type)cached_interpreter_table.SQRT_D);
#else
   gencallinterp((native_type)cached_interpreter_table.SQRT_D, 0);
#endif
}

void genabs_d(void)
{
#if defined(__x86_64__) && DYNAREC_FPU_INLINE
   gen_fpu_sign(1, 0, (native_type)cached_interpreter_table.ABS_D);
#else
   gencallinterp((native_type)cached_interpreter_table.ABS_D, 0);
#endif
}

void genmov_d(void)
{
#ifdef INTERPRET_MOV_D
   gencallinterp((native_type)cached_interpreter_table.MOV_D, 0);
#else
   gencheck_cop1_unusable();
#ifdef __x86_64__
   mov_xreg64_m64rel(RAX, (uint64_t *)(&reg_cop1_double[dst->f.cf.fs]));
   mov_reg32_preg64(EBX, RAX);
   mov_reg32_preg64pimm32(ECX, RAX, 4);
   mov_xreg64_m64rel(RAX, (uint64_t *)(&reg_cop1_fgr[dst->f.cf.fd]));
   mov_preg64_reg32(RAX, EBX);
   mov_preg64pimm32_reg32(RAX, 4, ECX);
#else
   mov_eax_memoffs32((unsigned int *)(&reg_cop1_double[dst->f.cf.fs]));
   mov_reg32_preg32(EBX, EAX);
   mov_reg32_preg32pimm32(ECX, EAX, 4);
   mov_eax_memoffs32((unsigned int *)(&reg_cop1_double[dst->f.cf.fd]));
   mov_preg32_reg32(EAX, EBX);
   mov_preg32pimm32_reg32(EAX, 4, ECX);
#endif
#endif
}

void genneg_d(void)
{
#if defined(__x86_64__) && DYNAREC_FPU_INLINE
   gen_fpu_sign(1, 1, (native_type)cached_interpreter_table.NEG_D);
#else
   gencallinterp((native_type)cached_interpreter_table.NEG_D, 0);
#endif
}

void genround_l_d(void)
{
   gencallinterp((native_type)cached_interpreter_table.ROUND_L_D, 0);
}

void gentrunc_l_d(void)
{
   gencallinterp((native_type)cached_interpreter_table.TRUNC_L_D, 0);
}

void genceil_l_d(void)
{
   gencallinterp((native_type)cached_interpreter_table.CEIL_L_D, 0);
}

void genfloor_l_d(void)
{
   gencallinterp((native_type)cached_interpreter_table.FLOOR_L_D, 0);
}

void genround_w_d(void)
{
   gencallinterp((native_type)cached_interpreter_table.ROUND_W_D, 0);
}

void gentrunc_w_d(void)
{
#if defined(__x86_64__) && DYNAREC_FPU_INLINE
   gen_fpu_to_word(1, 1, (native_type)cached_interpreter_table.TRUNC_W_D);
#else
   gencallinterp((native_type)cached_interpreter_table.TRUNC_W_D, 0);
#endif
}

void genceil_w_d(void)
{
   gencallinterp((native_type)cached_interpreter_table.CEIL_W_D, 0);
}

void genfloor_w_d(void)
{
   gencallinterp((native_type)cached_interpreter_table.FLOOR_W_D, 0);
}

void gencvt_s_d(void)
{
#if defined(__x86_64__) && DYNAREC_FPU_INLINE
   gen_fpu_arithmetic(1, 0x5a, (native_type)cached_interpreter_table.CVT_S_D);
#else
   gencallinterp((native_type)cached_interpreter_table.CVT_S_D, 0);
#endif
}

void gencvt_w_d(void)
{
#if defined(__x86_64__) && DYNAREC_FPU_INLINE
   gen_fpu_to_word(1, 0, (native_type)cached_interpreter_table.CVT_W_D);
#else
   gencallinterp((native_type)cached_interpreter_table.CVT_W_D, 0);
#endif
}

void gencvt_l_d(void)
{
   gencallinterp((native_type)cached_interpreter_table.CVT_L_D, 0);
}

/* Native FPU compare, x86-64: ft then fs on the x87 stack, FUCOMIP, and the
 * condition from ZF/CF for ordered operands. Unordered operands (a NaN, PF
 * set) are the exceptional case: the shared instruction handles them (the
 * Invalid Operation cause, flag and exception, see fpu_compare_unordered),
 * placed before the ordered code and skipped by a JNP that replaces the JP
 * the ordered path took before, so that path costs what it did. */
enum fpu_compare_kind { FPU_COMPARE_FALSE, FPU_COMPARE_EQ, FPU_COMPARE_LT, FPU_COMPARE_LE };

#ifdef __x86_64__
static void gencompare(int is_double, enum fpu_compare_kind kind, native_type interp)
{
   unsigned int ordered, done;
   /* Every compare clears the causes (ares fpuCheckStart); before FUCOMIP,
    * whose flags the branches below read. */
   and_m32rel_imm32((unsigned int*)&FCR31, ~0x3F000);
   if (is_double)
   {
      mov_xreg64_m64rel(RAX, (uint64_t *)(&reg_cop1_fgr[dst->f.cf.ft]));
      fld_preg64_qword(RAX);
      mov_xreg64_m64rel(RAX, (uint64_t *)(&reg_cop1_double[dst->f.cf.fs]));
      fld_preg64_qword(RAX);
   }
   else
   {
      mov_xreg64_m64rel(RAX, (uint64_t *)(&reg_cop1_fgr[dst->f.cf.ft]));
      fld_preg64_dword(RAX);
      mov_xreg64_m64rel(RAX, (uint64_t *)(&reg_cop1_fs_simple[dst->f.cf.fs]));
      fld_preg64_dword(RAX);
   }
   fucomip_fpreg(1);
   ffree_fpreg(0);
   jnp_rj(0);
   ordered = code_length;
   gencall_interp_flushed(RAX, interp);
   jmp_imm_short(0);
   done = code_length;
   patch_jump8(ordered);
   if (kind == FPU_COMPARE_FALSE)
      and_m32rel_imm32((unsigned int*)&FCR31, ~0x800000);
   else
   {
      if (kind == FPU_COMPARE_EQ)
         jne_rj(13); /* not equal: clear */
      else if (kind == FPU_COMPARE_LT)
         jae_rj(13);
      else
         ja_rj(13);
      or_m32rel_imm32((unsigned int*)&FCR31, 0x800000); // 11
      jmp_imm_short(11); // 2
      and_m32rel_imm32((unsigned int*)&FCR31, ~0x800000); // 11
   }
   patch_jump8(done);
}
#endif

void genc_f_d(void)
{
#ifdef INTERPRET_C_F_D
   gencallinterp((native_type)cached_interpreter_table.C_F_D, 0);
#else
   gencheck_cop1_unusable();
#ifdef __x86_64__
   gencompare(1, FPU_COMPARE_FALSE, (native_type)cached_interpreter_table.C_F_D);
#else
   and_m32_imm32((unsigned int*)&FCR31, ~0x800000);
#endif
#endif
}

void genc_un_d(void)
{
#ifdef INTERPRET_C_UN_D
   gencallinterp((native_type)cached_interpreter_table.C_UN_D, 0);
#else
   gencheck_cop1_unusable();
#ifdef __x86_64__
   gencompare(1, FPU_COMPARE_FALSE, (native_type)cached_interpreter_table.C_UN_D);
#else
   mov_eax_memoffs32((unsigned int*)(&reg_cop1_double[dst->f.cf.ft]));
   fld_preg32_qword(EAX);
   mov_eax_memoffs32((unsigned int*)(&reg_cop1_double[dst->f.cf.fs]));
   fld_preg32_qword(EAX);
   fucomip_fpreg(1);
   ffree_fpreg(0);
   jp_rj(12);
   and_m32_imm32((unsigned int*)&FCR31, ~0x800000); // 10
   jmp_imm_short(10); // 2
   or_m32_imm32((unsigned int*)&FCR31, 0x800000); // 10
#endif
#endif
}

void genc_eq_d(void)
{
#ifdef INTERPRET_C_EQ_D
   gencallinterp((native_type)cached_interpreter_table.C_EQ_D, 0);
#else
   gencheck_cop1_unusable();
#ifdef __x86_64__
   gencompare(1, FPU_COMPARE_EQ, (native_type)cached_interpreter_table.C_EQ_D);
#else
   mov_eax_memoffs32((unsigned int*)(&reg_cop1_double[dst->f.cf.ft]));
   fld_preg32_qword(EAX);
   mov_eax_memoffs32((unsigned int*)(&reg_cop1_double[dst->f.cf.fs]));
   fld_preg32_qword(EAX);
   fucomip_fpreg(1);
   ffree_fpreg(0);
   jp_rj(14); /* unordered: clear */
   jne_rj(12); // 2
   or_m32_imm32((unsigned int*)&FCR31, 0x800000); // 10
   jmp_imm_short(10); // 2
   and_m32_imm32((unsigned int*)&FCR31, ~0x800000); // 10
#endif
#endif
}

void genc_ueq_d(void)
{
#ifdef INTERPRET_C_UEQ_D
   gencallinterp((native_type)cached_interpreter_table.C_UEQ_D, 0);
#else
   gencheck_cop1_unusable();
#ifdef __x86_64__
   gencompare(1, FPU_COMPARE_EQ, (native_type)cached_interpreter_table.C_UEQ_D);
#else
   mov_eax_memoffs32((unsigned int*)(&reg_cop1_double[dst->f.cf.ft]));
   fld_preg32_qword(EAX);
   mov_eax_memoffs32((unsigned int*)(&reg_cop1_double[dst->f.cf.fs]));
   fld_preg32_qword(EAX);
   fucomip_fpreg(1);
   ffree_fpreg(0);
   jp_rj(2); /* unordered: set */
   jne_rj(12);
   or_m32_imm32((unsigned int*)&FCR31, 0x800000); // 10
   jmp_imm_short(10); // 2
   and_m32_imm32((unsigned int*)&FCR31, ~0x800000); // 10
#endif
#endif
}

void genc_olt_d(void)
{
#ifdef INTERPRET_C_OLT_D
   gencallinterp((native_type)cached_interpreter_table.C_OLT_D, 0);
#else
   gencheck_cop1_unusable();
#ifdef __x86_64__
   gencompare(1, FPU_COMPARE_LT, (native_type)cached_interpreter_table.C_OLT_D);
#else
   mov_eax_memoffs32((unsigned int*)(&reg_cop1_double[dst->f.cf.ft]));
   fld_preg32_qword(EAX);
   mov_eax_memoffs32((unsigned int*)(&reg_cop1_double[dst->f.cf.fs]));
   fld_preg32_qword(EAX);
   fucomip_fpreg(1);
   ffree_fpreg(0);
   jp_rj(14); /* unordered: clear */
   jae_rj(12); // 2
   or_m32_imm32((unsigned int*)&FCR31, 0x800000); // 10
   jmp_imm_short(10); // 2
   and_m32_imm32((unsigned int*)&FCR31, ~0x800000); // 10
#endif
#endif
}

void genc_ult_d(void)
{
#ifdef INTERPRET_C_ULT_D
   gencallinterp((native_type)cached_interpreter_table.C_ULT_D, 0);
#else
   gencheck_cop1_unusable();
#ifdef __x86_64__
   gencompare(1, FPU_COMPARE_LT, (native_type)cached_interpreter_table.C_ULT_D);
#else
   mov_eax_memoffs32((unsigned int*)(&reg_cop1_double[dst->f.cf.ft]));
   fld_preg32_qword(EAX);
   mov_eax_memoffs32((unsigned int*)(&reg_cop1_double[dst->f.cf.fs]));
   fld_preg32_qword(EAX);
   fucomip_fpreg(1);
   ffree_fpreg(0);
   jp_rj(2); /* unordered: set */
   jae_rj(12); // 2
   or_m32_imm32((unsigned int*)&FCR31, 0x800000); // 10
   jmp_imm_short(10); // 2
   and_m32_imm32((unsigned int*)&FCR31, ~0x800000); // 10
#endif
#endif
}

void genc_ole_d(void)
{
#ifdef INTERPRET_C_OLE_D
   gencallinterp((native_type)cached_interpreter_table.C_OLE_D, 0);
#else
   gencheck_cop1_unusable();
#ifdef __x86_64__
   gencompare(1, FPU_COMPARE_LE, (native_type)cached_interpreter_table.C_OLE_D);
#else
   mov_eax_memoffs32((unsigned int*)(&reg_cop1_double[dst->f.cf.ft]));
   fld_preg32_qword(EAX);
   mov_eax_memoffs32((unsigned int*)(&reg_cop1_double[dst->f.cf.fs]));
   fld_preg32_qword(EAX);
   fucomip_fpreg(1);
   ffree_fpreg(0);
   jp_rj(14); /* unordered: clear */
   ja_rj(12); // 2
   or_m32_imm32((unsigned int*)&FCR31, 0x800000); // 10
   jmp_imm_short(10); // 2
   and_m32_imm32((unsigned int*)&FCR31, ~0x800000); // 10
#endif
#endif
}

void genc_ule_d(void)
{
#ifdef INTERPRET_C_ULE_D
   gencallinterp((native_type)cached_interpreter_table.C_ULE_D, 0);
#else
   gencheck_cop1_unusable();
#ifdef __x86_64__
   gencompare(1, FPU_COMPARE_LE, (native_type)cached_interpreter_table.C_ULE_D);
#else
   mov_eax_memoffs32((unsigned int*)(&reg_cop1_double[dst->f.cf.ft]));
   fld_preg32_qword(EAX);
   mov_eax_memoffs32((unsigned int*)(&reg_cop1_double[dst->f.cf.fs]));
   fld_preg32_qword(EAX);
   fucomip_fpreg(1);
   ffree_fpreg(0);
   jp_rj(2); /* unordered: set */
   ja_rj(12); // 2
   or_m32_imm32((unsigned int*)&FCR31, 0x800000); // 10
   jmp_imm_short(10); // 2
   and_m32_imm32((unsigned int*)&FCR31, ~0x800000); // 10
#endif
#endif
}

void genc_sf_d(void)
{
#ifdef INTERPRET_C_SF_D
   gencallinterp((native_type)cached_interpreter_table.C_SF_D, 0);
#else
   gencheck_cop1_unusable();
#ifdef __x86_64__
   gencompare(1, FPU_COMPARE_FALSE, (native_type)cached_interpreter_table.C_SF_D);
#else
   mov_eax_memoffs32((unsigned int*)(&reg_cop1_double[dst->f.cf.ft]));
   fld_preg32_qword(EAX);
   mov_eax_memoffs32((unsigned int*)(&reg_cop1_double[dst->f.cf.fs]));
   fld_preg32_qword(EAX);
   fcomip_fpreg(1);
   ffree_fpreg(0);
   and_m32_imm32((unsigned int*)&FCR31, ~0x800000);
#endif
#endif
}

void genc_ngle_d(void)
{
#ifdef INTERPRET_C_NGLE_D
   gencallinterp((native_type)cached_interpreter_table.C_NGLE_D, 0);
#else
   gencheck_cop1_unusable();
#ifdef __x86_64__
   gencompare(1, FPU_COMPARE_FALSE, (native_type)cached_interpreter_table.C_NGLE_D);
#else
   mov_eax_memoffs32((unsigned int*)(&reg_cop1_double[dst->f.cf.ft]));
   fld_preg32_qword(EAX);
   mov_eax_memoffs32((unsigned int*)(&reg_cop1_double[dst->f.cf.fs]));
   fld_preg32_qword(EAX);
   fcomip_fpreg(1);
   ffree_fpreg(0);
   jp_rj(12);
   and_m32_imm32((unsigned int*)&FCR31, ~0x800000); // 10
   jmp_imm_short(10); // 2
   or_m32_imm32((unsigned int*)&FCR31, 0x800000); // 10
#endif
#endif
}

void genc_seq_d(void)
{
#ifdef INTERPRET_C_SEQ_D
   gencallinterp((native_type)cached_interpreter_table.C_SEQ_D, 0);
#else
   gencheck_cop1_unusable();
#ifdef __x86_64__
   gencompare(1, FPU_COMPARE_EQ, (native_type)cached_interpreter_table.C_SEQ_D);
#else
   mov_eax_memoffs32((unsigned int*)(&reg_cop1_double[dst->f.cf.ft]));
   fld_preg32_qword(EAX);
   mov_eax_memoffs32((unsigned int*)(&reg_cop1_double[dst->f.cf.fs]));
   fld_preg32_qword(EAX);
   fcomip_fpreg(1);
   ffree_fpreg(0);
   jp_rj(14); /* unordered: clear */
   jne_rj(12); // 2
   or_m32_imm32((unsigned int*)&FCR31, 0x800000); // 10
   jmp_imm_short(10); // 2
   and_m32_imm32((unsigned int*)&FCR31, ~0x800000); // 10
#endif
#endif
}

void genc_ngl_d(void)
{
#ifdef INTERPRET_C_NGL_D
   gencallinterp((native_type)cached_interpreter_table.C_NGL_D, 0);
#else
   gencheck_cop1_unusable();
#ifdef __x86_64__
   gencompare(1, FPU_COMPARE_EQ, (native_type)cached_interpreter_table.C_NGL_D);
#else
   mov_eax_memoffs32((unsigned int*)(&reg_cop1_double[dst->f.cf.ft]));
   fld_preg32_qword(EAX);
   mov_eax_memoffs32((unsigned int*)(&reg_cop1_double[dst->f.cf.fs]));
   fld_preg32_qword(EAX);
   fcomip_fpreg(1);
   ffree_fpreg(0);
   jp_rj(2); /* unordered: set */
   jne_rj(12);
   or_m32_imm32((unsigned int*)&FCR31, 0x800000); // 10
   jmp_imm_short(10); // 2
   and_m32_imm32((unsigned int*)&FCR31, ~0x800000); // 10
#endif
#endif
}

void genc_lt_d(void)
{
#ifdef INTERPRET_C_LT_D
   gencallinterp((native_type)cached_interpreter_table.C_LT_D, 0);
#else
   gencheck_cop1_unusable();
#ifdef __x86_64__
   gencompare(1, FPU_COMPARE_LT, (native_type)cached_interpreter_table.C_LT_D);
#else
   mov_eax_memoffs32((unsigned int*)(&reg_cop1_double[dst->f.cf.ft]));
   fld_preg32_qword(EAX);
   mov_eax_memoffs32((unsigned int*)(&reg_cop1_double[dst->f.cf.fs]));
   fld_preg32_qword(EAX);
   fcomip_fpreg(1);
   ffree_fpreg(0);
   jp_rj(14); /* unordered: clear */
   jae_rj(12); // 2
   or_m32_imm32((unsigned int*)&FCR31, 0x800000); // 10
   jmp_imm_short(10); // 2
   and_m32_imm32((unsigned int*)&FCR31, ~0x800000); // 10
#endif
#endif
}

void genc_nge_d(void)
{
#ifdef INTERPRET_C_NGE_D
   gencallinterp((native_type)cached_interpreter_table.C_NGE_D, 0);
#else
   gencheck_cop1_unusable();
#ifdef __x86_64__
   gencompare(1, FPU_COMPARE_LT, (native_type)cached_interpreter_table.C_NGE_D);
#else
   mov_eax_memoffs32((unsigned int*)(&reg_cop1_double[dst->f.cf.ft]));
   fld_preg32_qword(EAX);
   mov_eax_memoffs32((unsigned int*)(&reg_cop1_double[dst->f.cf.fs]));
   fld_preg32_qword(EAX);
   fcomip_fpreg(1);
   ffree_fpreg(0);
   jp_rj(2); /* unordered: set */
   jae_rj(12); // 2
   or_m32_imm32((unsigned int*)&FCR31, 0x800000); // 10
   jmp_imm_short(10); // 2
   and_m32_imm32((unsigned int*)&FCR31, ~0x800000); // 10
#endif
#endif
}

void genc_le_d(void)
{
#ifdef INTERPRET_C_LE_D
   gencallinterp((native_type)cached_interpreter_table.C_LE_D, 0);
#else
   gencheck_cop1_unusable();
#ifdef __x86_64__
   gencompare(1, FPU_COMPARE_LE, (native_type)cached_interpreter_table.C_LE_D);
#else
   mov_eax_memoffs32((unsigned int*)(&reg_cop1_double[dst->f.cf.ft]));
   fld_preg32_qword(EAX);
   mov_eax_memoffs32((unsigned int*)(&reg_cop1_double[dst->f.cf.fs]));
   fld_preg32_qword(EAX);
   fcomip_fpreg(1);
   ffree_fpreg(0);
   jp_rj(14); /* unordered: clear */
   ja_rj(12); // 2
   or_m32_imm32((unsigned int*)&FCR31, 0x800000); // 10
   jmp_imm_short(10); // 2
   and_m32_imm32((unsigned int*)&FCR31, ~0x800000); // 10
#endif
#endif
}

void genc_ngt_d(void)
{
#ifdef INTERPRET_C_NGT_D
   gencallinterp((native_type)cached_interpreter_table.C_NGT_D, 0);
#else
   gencheck_cop1_unusable();
#ifdef __x86_64__
   gencompare(1, FPU_COMPARE_LE, (native_type)cached_interpreter_table.C_NGT_D);
#else
   mov_eax_memoffs32((unsigned int*)(&reg_cop1_double[dst->f.cf.ft]));
   fld_preg32_qword(EAX);
   mov_eax_memoffs32((unsigned int*)(&reg_cop1_double[dst->f.cf.fs]));
   fld_preg32_qword(EAX);
   fcomip_fpreg(1);
   ffree_fpreg(0);
   jp_rj(2); /* unordered: set */
   ja_rj(12); // 2
   or_m32_imm32((unsigned int*)&FCR31, 0x800000); // 10
   jmp_imm_short(10); // 2
   and_m32_imm32((unsigned int*)&FCR31, ~0x800000); // 10
#endif
#endif
}

/* COP1 L instructions */

void gencvt_s_l(void)
{
   gencallinterp((native_type)cached_interpreter_table.CVT_S_L, 0);
}

void gencvt_d_l(void)
{
   gencallinterp((native_type)cached_interpreter_table.CVT_D_L, 0);
}

/* COP1 S instructions */

void genadd_s(void)
{
#if defined(__x86_64__) && DYNAREC_FPU_INLINE
   gen_nearest_single((native_type)single_add, (native_type)cached_interpreter_table.ADD_S);
#else
   gencallinterp((native_type)cached_interpreter_table.ADD_S, 0);
#endif
}

void gensub_s(void)
{
#if defined(__x86_64__) && DYNAREC_FPU_INLINE
   gen_nearest_single((native_type)single_sub, (native_type)cached_interpreter_table.SUB_S);
#else
   gencallinterp((native_type)cached_interpreter_table.SUB_S, 0);
#endif
}

void genmul_s(void)
{
#if defined(__x86_64__) && DYNAREC_FPU_INLINE
   gen_nearest_single((native_type)single_mul, (native_type)cached_interpreter_table.MUL_S);
#else
   gencallinterp((native_type)cached_interpreter_table.MUL_S, 0);
#endif
}

void gendiv_s(void)
{
#if defined(__x86_64__) && DYNAREC_FPU_INLINE
   gen_fpu_arithmetic(0, 0x5E, (native_type)cached_interpreter_table.DIV_S);
#else
   gencallinterp((native_type)cached_interpreter_table.DIV_S, 0);
#endif
}

void gensqrt_s(void)
{
#if defined(__x86_64__) && DYNAREC_FPU_INLINE
   gen_fpu_arithmetic(0, 0x51, (native_type)cached_interpreter_table.SQRT_S);
#else
   gencallinterp((native_type)cached_interpreter_table.SQRT_S, 0);
#endif
}

void genabs_s(void)
{
#if defined(__x86_64__) && DYNAREC_FPU_INLINE
   gen_fpu_sign(0, 0, (native_type)cached_interpreter_table.ABS_S);
#else
   gencallinterp((native_type)cached_interpreter_table.ABS_S, 0);
#endif
}

void genmov_s(void)
{
#ifdef INTERPRET_MOV_S
   gencallinterp((native_type)cached_interpreter_table.MOV_S, 0);
#else
   gencheck_cop1_unusable();
#ifdef __x86_64__
   /* MOV.S moves all 64 bits, as MOV.D (see MOV_S). */
   mov_xreg64_m64rel(RAX, (uint64_t *)(&reg_cop1_double[dst->f.cf.fs]));
   mov_reg32_preg64(EBX, RAX);
   mov_reg32_preg64pimm32(ECX, RAX, 4);
   mov_xreg64_m64rel(RAX, (uint64_t *)(&reg_cop1_fgr[dst->f.cf.fd]));
   mov_preg64_reg32(RAX, EBX);
   mov_preg64pimm32_reg32(RAX, 4, ECX);
#else
   mov_eax_memoffs32((unsigned int *)(&reg_cop1_simple[dst->f.cf.fs]));
   mov_reg32_preg32(EBX, EAX);
   mov_eax_memoffs32((unsigned int *)(&reg_cop1_simple[dst->f.cf.fd]));
   mov_preg32_reg32(EAX, EBX);
#endif
#endif
}

void genneg_s(void)
{
#if defined(__x86_64__) && DYNAREC_FPU_INLINE
   gen_fpu_sign(0, 1, (native_type)cached_interpreter_table.NEG_S);
#else
   gencallinterp((native_type)cached_interpreter_table.NEG_S, 0);
#endif
}

void genround_l_s(void)
{
   gencallinterp((native_type)cached_interpreter_table.ROUND_L_S, 0);
}

void gentrunc_l_s(void)
{
   gencallinterp((native_type)cached_interpreter_table.TRUNC_L_S, 0);
}

void genceil_l_s(void)
{
   gencallinterp((native_type)cached_interpreter_table.CEIL_L_S, 0);
}

void genfloor_l_s(void)
{
   gencallinterp((native_type)cached_interpreter_table.FLOOR_L_S, 0);
}

void genround_w_s(void)
{
   gencallinterp((native_type)cached_interpreter_table.ROUND_W_S, 0);
}

void gentrunc_w_s(void)
{
#if defined(__x86_64__) && DYNAREC_FPU_INLINE
   gen_fpu_to_word(0, 1, (native_type)cached_interpreter_table.TRUNC_W_S);
#else
   gencallinterp((native_type)cached_interpreter_table.TRUNC_W_S, 0);
#endif
}

void genceil_w_s(void)
{
   gencallinterp((native_type)cached_interpreter_table.CEIL_W_S, 0);
}

void genfloor_w_s(void)
{
   gencallinterp((native_type)cached_interpreter_table.FLOOR_W_S, 0);
}

void gencvt_d_s(void)
{
#if defined(__x86_64__) && DYNAREC_FPU_INLINE
   gen_fpu_arithmetic(0, 0x5a, (native_type)cached_interpreter_table.CVT_D_S);
#else
   gencallinterp((native_type)cached_interpreter_table.CVT_D_S, 0);
#endif
}

void gencvt_w_s(void)
{
#if defined(__x86_64__) && DYNAREC_FPU_INLINE
   gen_fpu_to_word(0, 0, (native_type)cached_interpreter_table.CVT_W_S);
#else
   gencallinterp((native_type)cached_interpreter_table.CVT_W_S, 0);
#endif
}

void gencvt_l_s(void)
{
   gencallinterp((native_type)cached_interpreter_table.CVT_L_S, 0);
}

void genc_f_s(void)
{
#ifdef INTERPRET_C_F_S
   gencallinterp((native_type)cached_interpreter_table.C_F_S, 0);
#else
   gencheck_cop1_unusable();
#ifdef __x86_64__
   gencompare(0, FPU_COMPARE_FALSE, (native_type)cached_interpreter_table.C_F_S);
#else
   and_m32_imm32((unsigned int*)&FCR31, ~0x800000);
#endif
#endif
}

void genc_un_s(void)
{
#ifdef INTERPRET_C_UN_S
   gencallinterp((native_type)cached_interpreter_table.C_UN_S, 0);
#else
   gencheck_cop1_unusable();
#ifdef __x86_64__
   gencompare(0, FPU_COMPARE_FALSE, (native_type)cached_interpreter_table.C_UN_S);
#else
   mov_eax_memoffs32((unsigned int *)(&reg_cop1_simple[dst->f.cf.ft]));
   fld_preg32_dword(EAX);
   mov_eax_memoffs32((unsigned int *)(&reg_cop1_simple[dst->f.cf.fs]));
   fld_preg32_dword(EAX);
   fucomip_fpreg(1);
   ffree_fpreg(0);
   jp_rj(12);
   and_m32_imm32((unsigned int*)&FCR31, ~0x800000); // 10
   jmp_imm_short(10); // 2
   or_m32_imm32((unsigned int*)&FCR31, 0x800000); // 10
#endif
#endif
}

void genc_eq_s(void)
{
#ifdef INTERPRET_C_EQ_S
   gencallinterp((native_type)cached_interpreter_table.C_EQ_S, 0);
#else
   gencheck_cop1_unusable();
#ifdef __x86_64__
   gencompare(0, FPU_COMPARE_EQ, (native_type)cached_interpreter_table.C_EQ_S);
#else
   mov_eax_memoffs32((unsigned int *)(&reg_cop1_simple[dst->f.cf.ft]));
   fld_preg32_dword(EAX);
   mov_eax_memoffs32((unsigned int *)(&reg_cop1_simple[dst->f.cf.fs]));
   fld_preg32_dword(EAX);
   fucomip_fpreg(1);
   ffree_fpreg(0);
   jp_rj(14); /* unordered: clear */
   jne_rj(12);
   or_m32_imm32((unsigned int*)&FCR31, 0x800000); // 10
   jmp_imm_short(10); // 2
   and_m32_imm32((unsigned int*)&FCR31, ~0x800000); // 10
#endif
#endif
}

void genc_ueq_s(void)
{
#ifdef INTERPRET_C_UEQ_S
   gencallinterp((native_type)cached_interpreter_table.C_UEQ_S, 0);
#else
   gencheck_cop1_unusable();
#ifdef __x86_64__
   gencompare(0, FPU_COMPARE_EQ, (native_type)cached_interpreter_table.C_UEQ_S);
#else
   mov_eax_memoffs32((unsigned int *)(&reg_cop1_simple[dst->f.cf.ft]));
   fld_preg32_dword(EAX);
   mov_eax_memoffs32((unsigned int *)(&reg_cop1_simple[dst->f.cf.fs]));
   fld_preg32_dword(EAX);
   fucomip_fpreg(1);
   ffree_fpreg(0);
   jp_rj(2); /* unordered: set */
   jne_rj(12);
   or_m32_imm32((unsigned int*)&FCR31, 0x800000); // 10
   jmp_imm_short(10); // 2
   and_m32_imm32((unsigned int*)&FCR31, ~0x800000); // 10
#endif
#endif
}

void genc_olt_s(void)
{
#ifdef INTERPRET_C_OLT_S
   gencallinterp((native_type)cached_interpreter_table.C_OLT_S, 0);
#else
   gencheck_cop1_unusable();
#ifdef __x86_64__
   gencompare(0, FPU_COMPARE_LT, (native_type)cached_interpreter_table.C_OLT_S);
#else
   mov_eax_memoffs32((unsigned int *)(&reg_cop1_simple[dst->f.cf.ft]));
   fld_preg32_dword(EAX);
   mov_eax_memoffs32((unsigned int *)(&reg_cop1_simple[dst->f.cf.fs]));
   fld_preg32_dword(EAX);
   fucomip_fpreg(1);
   ffree_fpreg(0);
   jp_rj(14); /* unordered: clear */
   jae_rj(12);
   or_m32_imm32((unsigned int*)&FCR31, 0x800000); // 10
   jmp_imm_short(10); // 2
   and_m32_imm32((unsigned int*)&FCR31, ~0x800000); // 10
#endif
#endif
}

void genc_ult_s(void)
{
#ifdef INTERPRET_C_ULT_S
   gencallinterp((native_type)cached_interpreter_table.C_ULT_S, 0);
#else
   gencheck_cop1_unusable();
#ifdef __x86_64__
   gencompare(0, FPU_COMPARE_LT, (native_type)cached_interpreter_table.C_ULT_S);
#else
   mov_eax_memoffs32((unsigned int *)(&reg_cop1_simple[dst->f.cf.ft]));
   fld_preg32_dword(EAX);
   mov_eax_memoffs32((unsigned int *)(&reg_cop1_simple[dst->f.cf.fs]));
   fld_preg32_dword(EAX);
   fucomip_fpreg(1);
   ffree_fpreg(0);
   jp_rj(2); /* unordered: set */
   jae_rj(12);
   or_m32_imm32((unsigned int*)&FCR31, 0x800000); // 10
   jmp_imm_short(10); // 2
   and_m32_imm32((unsigned int*)&FCR31, ~0x800000); // 10
#endif
#endif
}

void genc_ole_s(void)
{
#ifdef INTERPRET_C_OLE_S
   gencallinterp((native_type)cached_interpreter_table.C_OLE_S, 0);
#else
   gencheck_cop1_unusable();
#ifdef __x86_64__
   gencompare(0, FPU_COMPARE_LE, (native_type)cached_interpreter_table.C_OLE_S);
#else
   mov_eax_memoffs32((unsigned int *)(&reg_cop1_simple[dst->f.cf.ft]));
   fld_preg32_dword(EAX);
   mov_eax_memoffs32((unsigned int *)(&reg_cop1_simple[dst->f.cf.fs]));
   fld_preg32_dword(EAX);
   fucomip_fpreg(1);
   ffree_fpreg(0);
   jp_rj(14); /* unordered: clear */
   ja_rj(12);
   or_m32_imm32((unsigned int*)&FCR31, 0x800000); // 10
   jmp_imm_short(10); // 2
   and_m32_imm32((unsigned int*)&FCR31, ~0x800000); // 10
#endif
#endif
}

void genc_ule_s(void)
{
#ifdef INTERPRET_C_ULE_S
   gencallinterp((native_type)cached_interpreter_table.C_ULE_S, 0);
#else
   gencheck_cop1_unusable();
#ifdef __x86_64__
   gencompare(0, FPU_COMPARE_LE, (native_type)cached_interpreter_table.C_ULE_S);
#else
   mov_eax_memoffs32((unsigned int *)(&reg_cop1_simple[dst->f.cf.ft]));
   fld_preg32_dword(EAX);
   mov_eax_memoffs32((unsigned int *)(&reg_cop1_simple[dst->f.cf.fs]));
   fld_preg32_dword(EAX);
   fucomip_fpreg(1);
   ffree_fpreg(0);
   jp_rj(2); /* unordered: set */
   ja_rj(12);
   or_m32_imm32((unsigned int*)&FCR31, 0x800000); // 10
   jmp_imm_short(10); // 2
   and_m32_imm32((unsigned int*)&FCR31, ~0x800000); // 10
#endif
#endif
}

void genc_sf_s(void)
{
#ifdef INTERPRET_C_SF_S
   gencallinterp((native_type)cached_interpreter_table.C_SF_S, 0);
#else
   gencheck_cop1_unusable();
#ifdef __x86_64__
   gencompare(0, FPU_COMPARE_FALSE, (native_type)cached_interpreter_table.C_SF_S);
#else
   mov_eax_memoffs32((unsigned int *)(&reg_cop1_simple[dst->f.cf.ft]));
   fld_preg32_dword(EAX);
   mov_eax_memoffs32((unsigned int *)(&reg_cop1_simple[dst->f.cf.fs]));
   fld_preg32_dword(EAX);
   fcomip_fpreg(1);
   ffree_fpreg(0);
   and_m32_imm32((unsigned int*)&FCR31, ~0x800000);
#endif
#endif
}

void genc_ngle_s(void)
{
#ifdef INTERPRET_C_NGLE_S
   gencallinterp((native_type)cached_interpreter_table.C_NGLE_S, 0);
#else
   gencheck_cop1_unusable();
#ifdef __x86_64__
   gencompare(0, FPU_COMPARE_FALSE, (native_type)cached_interpreter_table.C_NGLE_S);
#else
   mov_eax_memoffs32((unsigned int *)(&reg_cop1_simple[dst->f.cf.ft]));
   fld_preg32_dword(EAX);
   mov_eax_memoffs32((unsigned int *)(&reg_cop1_simple[dst->f.cf.fs]));
   fld_preg32_dword(EAX);
   fcomip_fpreg(1);
   ffree_fpreg(0);
   jp_rj(12);
   and_m32_imm32((unsigned int*)&FCR31, ~0x800000); // 10
   jmp_imm_short(10); // 2
   or_m32_imm32((unsigned int*)&FCR31, 0x800000); // 10
#endif
#endif
}

void genc_seq_s(void)
{
#ifdef INTERPRET_C_SEQ_S
   gencallinterp((native_type)cached_interpreter_table.C_SEQ_S, 0);
#else
   gencheck_cop1_unusable();
#ifdef __x86_64__
   gencompare(0, FPU_COMPARE_EQ, (native_type)cached_interpreter_table.C_SEQ_S);
#else
   mov_eax_memoffs32((unsigned int *)(&reg_cop1_simple[dst->f.cf.ft]));
   fld_preg32_dword(EAX);
   mov_eax_memoffs32((unsigned int *)(&reg_cop1_simple[dst->f.cf.fs]));
   fld_preg32_dword(EAX);
   fcomip_fpreg(1);
   ffree_fpreg(0);
   jp_rj(14); /* unordered: clear */
   jne_rj(12);
   or_m32_imm32((unsigned int*)&FCR31, 0x800000); // 10
   jmp_imm_short(10); // 2
   and_m32_imm32((unsigned int*)&FCR31, ~0x800000); // 10
#endif
#endif
}

void genc_ngl_s(void)
{
#ifdef INTERPRET_C_NGL_S
   gencallinterp((native_type)cached_interpreter_table.C_NGL_S, 0);
#else
   gencheck_cop1_unusable();
#ifdef __x86_64__
   gencompare(0, FPU_COMPARE_EQ, (native_type)cached_interpreter_table.C_NGL_S);
#else
   mov_eax_memoffs32((unsigned int *)(&reg_cop1_simple[dst->f.cf.ft]));
   fld_preg32_dword(EAX);
   mov_eax_memoffs32((unsigned int *)(&reg_cop1_simple[dst->f.cf.fs]));
   fld_preg32_dword(EAX);
   fcomip_fpreg(1);
   ffree_fpreg(0);
   jp_rj(2); /* unordered: set */
   jne_rj(12);
   or_m32_imm32((unsigned int*)&FCR31, 0x800000); // 10
   jmp_imm_short(10); // 2
   and_m32_imm32((unsigned int*)&FCR31, ~0x800000); // 10
#endif
#endif
}

void genc_lt_s(void)
{
#ifdef INTERPRET_C_LT_S
   gencallinterp((native_type)cached_interpreter_table.C_LT_S, 0);
#else
   gencheck_cop1_unusable();
#ifdef __x86_64__
   gencompare(0, FPU_COMPARE_LT, (native_type)cached_interpreter_table.C_LT_S);
#else
   mov_eax_memoffs32((unsigned int *)(&reg_cop1_simple[dst->f.cf.ft]));
   fld_preg32_dword(EAX);
   mov_eax_memoffs32((unsigned int *)(&reg_cop1_simple[dst->f.cf.fs]));
   fld_preg32_dword(EAX);
   fcomip_fpreg(1);
   ffree_fpreg(0);
   jp_rj(14); /* unordered: clear */
   jae_rj(12);
   or_m32_imm32((unsigned int*)&FCR31, 0x800000); // 10
   jmp_imm_short(10); // 2
   and_m32_imm32((unsigned int*)&FCR31, ~0x800000); // 10
#endif
#endif
}

void genc_nge_s(void)
{
#ifdef INTERPRET_C_NGE_S
   gencallinterp((native_type)cached_interpreter_table.C_NGE_S, 0);
#else
   gencheck_cop1_unusable();
#ifdef __x86_64__
   gencompare(0, FPU_COMPARE_LT, (native_type)cached_interpreter_table.C_NGE_S);
#else
   mov_eax_memoffs32((unsigned int *)(&reg_cop1_simple[dst->f.cf.ft]));
   fld_preg32_dword(EAX);
   mov_eax_memoffs32((unsigned int *)(&reg_cop1_simple[dst->f.cf.fs]));
   fld_preg32_dword(EAX);
   fcomip_fpreg(1);
   ffree_fpreg(0);
   jp_rj(2); /* unordered: set */
   jae_rj(12);
   or_m32_imm32((unsigned int*)&FCR31, 0x800000); // 10
   jmp_imm_short(10); // 2
   and_m32_imm32((unsigned int*)&FCR31, ~0x800000); // 10
#endif
#endif
}

void genc_le_s(void)
{
#ifdef INTERPRET_C_LE_S
   gencallinterp((native_type)cached_interpreter_table.C_LE_S, 0);
#else
   gencheck_cop1_unusable();
#ifdef __x86_64__
   gencompare(0, FPU_COMPARE_LE, (native_type)cached_interpreter_table.C_LE_S);
#else
   mov_eax_memoffs32((unsigned int *)(&reg_cop1_simple[dst->f.cf.ft]));
   fld_preg32_dword(EAX);
   mov_eax_memoffs32((unsigned int *)(&reg_cop1_simple[dst->f.cf.fs]));
   fld_preg32_dword(EAX);
   fcomip_fpreg(1);
   ffree_fpreg(0);
   jp_rj(14); /* unordered: clear */
   ja_rj(12);
   or_m32_imm32((unsigned int*)&FCR31, 0x800000); // 10
   jmp_imm_short(10); // 2
   and_m32_imm32((unsigned int*)&FCR31, ~0x800000); // 10
#endif
#endif
}

void genc_ngt_s(void)
{
#ifdef INTERPRET_C_NGT_S
   gencallinterp((native_type)cached_interpreter_table.C_NGT_S, 0);
#else
   gencheck_cop1_unusable();
#ifdef __x86_64__
   gencompare(0, FPU_COMPARE_LE, (native_type)cached_interpreter_table.C_NGT_S);
#else
   mov_eax_memoffs32((unsigned int *)(&reg_cop1_simple[dst->f.cf.ft]));
   fld_preg32_dword(EAX);
   mov_eax_memoffs32((unsigned int *)(&reg_cop1_simple[dst->f.cf.fs]));
   fld_preg32_dword(EAX);
   fcomip_fpreg(1);
   ffree_fpreg(0);
   jp_rj(2); /* unordered: set */
   ja_rj(12);
   or_m32_imm32((unsigned int*)&FCR31, 0x800000); // 10
   jmp_imm_short(10); // 2
   and_m32_imm32((unsigned int*)&FCR31, ~0x800000); // 10
#endif
#endif
}

/* COP1 W instructions */

void gencvt_s_w(void)
{
#if defined(__x86_64__) && DYNAREC_FPU_INLINE
   gen_cvt_from_word(0);
#else
   gencallinterp((native_type)cached_interpreter_table.CVT_S_W, 0);
#endif
}

void gencvt_d_w(void)
{
#if defined(__x86_64__) && DYNAREC_FPU_INLINE
   gen_cvt_from_word(1);
#else
   gencallinterp((native_type)cached_interpreter_table.CVT_D_W, 0);
#endif
}


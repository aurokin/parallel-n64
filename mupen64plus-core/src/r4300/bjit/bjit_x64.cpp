/* Block JIT: x86-64 backend, on asmjit's raw assembler.
 *
 * Register convention inside a block:
 *   rbx   the general registers (bjit_env.reg); the rest of the machine
 *         state is addressed from it by a 32-bit displacement
 *   r15   RDRAM
 *   r14   where a block jumps to leave
 *   r12d  a branch's condition, r13d a register jump's target: both must
 *         survive the delay slot, which may call the interpreter
 *   rax, rcx, rdx and the argument registers are scratch.
 * A guest register lives in memory between instructions: every instruction
 * loads what it reads and stores what it writes. A register cache is the
 * next step and changes nothing outside this file.
 *
 * A block is entered by a jump with the stack aligned for a call, so it
 * needs no frame, and it leaves by `jmp r14`. */
#include <asmjit/core.h>
#include <asmjit/x86.h>

#include <cstdint>
#include <new>
#include <vector>

#include "bjit_emit.h"

using namespace asmjit;

namespace {

#if defined(_WIN32)
const x86::Gp kArg0 = x86::ecx, kArg1 = x86::edx, kArg0Wide = x86::rcx;
#else
const x86::Gp kArg0 = x86::edi, kArg1 = x86::esi, kArg0Wide = x86::rdi;
#endif

/* Records that the assembler refused something; the block is then dropped
 * and runs through the interpreter. */
class FailureFlag : public ErrorHandler
{
public:
   bool failed = false;
   void handle_error(Error, const char *, BaseEmitter *) override { failed = true; }
};

struct Backend
{
   JitRuntime runtime;
   bjit_env env;
   void (*enter)(void *) = nullptr;
   /* Displacements from env.reg. */
   int32_t hi, lo, pc, delay_slot, code_page, readmem[4], writemem[4];
};

Backend *backend;

bool displacement(const void *base, const void *target, int32_t *out)
{
   const intptr_t delta = (intptr_t)target - (intptr_t)base;
   *out = (int32_t)delta;
   return delta == (intptr_t)(int32_t)delta;
}

inline unsigned rs_of(uint32_t op) { return (op >> 21) & 31; }
inline unsigned rt_of(uint32_t op) { return (op >> 16) & 31; }
inline unsigned rd_of(uint32_t op) { return (op >> 11) & 31; }
inline unsigned sa_of(uint32_t op) { return (op >> 6) & 31; }
inline int32_t simm_of(uint32_t op) { return (int16_t)op; }
inline uint32_t uimm_of(uint32_t op) { return (uint16_t)op; }

class BlockEmitter
{
public:
   BlockEmitter(x86::Assembler &assembler, const Backend &b) : a(assembler), be(b) {}

   void emit(const bjit_insn *insns, unsigned count)
   {
      const uint32_t end = insns[count - 1].addr + 4;
      bool falls_through = true;
      leave = a.new_label();
      pc_known = true;
      pc_value = insns[0].addr;

      for (unsigned i = 0; i < count && falls_through; ++i)
      {
         const bjit_insn &insn = insns[i];
         if (BJIT_IS_BRANCH(insn.kind))
         {
            branch(insn, insns[i + 1]);
            falls_through = false;
         }
         else if (insn.kind == BJ_INTERP_END)
         {
            interpreter_call(insn);
            falls_through = false;
         }
         else if (insn.kind == BJ_INTERP)
         {
            interpreter_call(insn);
            a.test(x86::eax, x86::eax);
            a.jnz(leave);
            pc_known = true;
            pc_value = insn.addr + 4;
         }
         else if (BJIT_IS_LOAD(insn.kind) || BJIT_IS_STORE(insn.kind))
            memory(insn, false, Label());
         else
            alu(insn);
      }
      if (falls_through)
         set_pc(end);
      a.bind(leave);
      a.jmp(x86::r14);

      for (const SlowPath &slow : slow_paths)
         slow_path(slow);
   }

private:
   /* An inline memory access that turned out not to be plain RDRAM: the
    * interpreter's instruction does it instead. */
   struct SlowPath
   {
      const bjit_insn *insn;
      Label entry, resume;
      bool in_slot;
      bool pc_is_current;   /* PC already names this instruction */
   };

   x86::Assembler &a;
   const Backend &be;
   Label leave;
   std::vector<SlowPath> slow_paths;
   /* What PC holds at this point of the block, when that is known. PC is
    * written only where C code can see it: before an interpreter call and
    * when the block leaves. */
   bool pc_known = false;
   uint32_t pc_value = 0;

   x86::Mem gpr(unsigned r) const { return x86::qword_ptr(x86::rbx, (int32_t)r * 8); }
   x86::Mem gpr32(unsigned r) const { return x86::dword_ptr(x86::rbx, (int32_t)r * 8); }
   x86::Mem pc() const { return x86::dword_ptr(x86::rbx, be.pc); }

   void load(const x86::Gp &dst, unsigned r)
   {
      if (r == 0)
         a.xor_(dst.r32(), dst.r32());
      else if (dst.size() == 8)
         a.mov(dst, gpr(r));
      else
         a.mov(dst, gpr32(r));
   }

   void set_pc(uint32_t value)
   {
      if (!pc_known || pc_value != value)
         a.mov(pc(), value);
      pc_known = true;
      pc_value = value;
   }

   void call(const void *function)
   {
      a.mov(x86::rax, (uint64_t)(uintptr_t)function);
      a.call(x86::rax);
   }

   /* The interpreter's instruction at insn.addr. eax: nonzero to leave. */
   void interpreter_call(const bjit_insn &insn)
   {
      set_pc(insn.addr);
      a.mov(kArg0, insn.addr + 4);
      call(insn.may_store ? (const void *)be.env.step_store : (const void *)be.env.step);
      pc_known = false;
   }

   void alu(const bjit_insn &insn)
   {
      const uint32_t op = insn.op;
      const unsigned rs = rs_of(op), rt = rt_of(op), rd = rd_of(op), sa = sa_of(op);
      const x86::Gp rax = x86::rax, eax = x86::eax, ecx = x86::ecx;

      switch (insn.kind)
      {
         case BJ_NOP:
            return;

         case BJ_ADDU: case BJ_SUBU:
            load(eax, rs);
            if (rt)
            {
               if (insn.kind == BJ_ADDU) a.add(eax, gpr32(rt));
               else                      a.sub(eax, gpr32(rt));
            }
            a.movsxd(rax, eax);
            a.mov(gpr(rd), rax);
            return;
         case BJ_AND: case BJ_OR: case BJ_XOR: case BJ_NOR:
            load(rax, rs);
            if (insn.kind == BJ_AND)
            {
               if (rt) a.and_(rax, gpr(rt));
               else    a.xor_(eax, eax);
            }
            else if (rt)
            {
               if (insn.kind == BJ_XOR) a.xor_(rax, gpr(rt));
               else                     a.or_(rax, gpr(rt));
            }
            if (insn.kind == BJ_NOR)
               a.not_(rax);
            a.mov(gpr(rd), rax);
            return;
         case BJ_SLT: case BJ_SLTU:
            load(rax, rs);
            if (rt) a.cmp(rax, gpr(rt));
            else    a.cmp(rax, 0);
            if (insn.kind == BJ_SLT) a.setl(x86::al);
            else                     a.setb(x86::al);
            a.movzx(eax, x86::al);
            a.mov(gpr(rd), rax);
            return;
         case BJ_DADDU: case BJ_DSUBU:
            load(rax, rs);
            if (rt)
            {
               if (insn.kind == BJ_DADDU) a.add(rax, gpr(rt));
               else                       a.sub(rax, gpr(rt));
            }
            a.mov(gpr(rd), rax);
            return;

         case BJ_ADDIU:
            load(eax, rs);
            if (simm_of(op))
               a.add(eax, simm_of(op));
            a.movsxd(rax, eax);
            a.mov(gpr(rt), rax);
            return;
         case BJ_SLTI: case BJ_SLTIU:
            /* SLTIU compares with the sign-extended immediate, unsigned. */
            load(rax, rs);
            a.cmp(rax, simm_of(op));
            if (insn.kind == BJ_SLTI) a.setl(x86::al);
            else                      a.setb(x86::al);
            a.movzx(eax, x86::al);
            a.mov(gpr(rt), rax);
            return;
         case BJ_ANDI:
            load(eax, rs);
            a.and_(eax, uimm_of(op));
            a.mov(gpr(rt), rax);
            return;
         case BJ_ORI: case BJ_XORI:
            load(rax, rs);
            if (uimm_of(op))
            {
               if (insn.kind == BJ_ORI) a.or_(rax, uimm_of(op));
               else                     a.xor_(rax, uimm_of(op));
            }
            a.mov(gpr(rt), rax);
            return;
         case BJ_LUI:
            a.mov(gpr(rt), (int32_t)(uimm_of(op) << 16));
            return;
         case BJ_DADDIU:
            load(rax, rs);
            if (simm_of(op))
               a.add(rax, simm_of(op));
            a.mov(gpr(rt), rax);
            return;

         case BJ_SLL: case BJ_SRL:
            load(eax, rt);
            if (sa)
            {
               if (insn.kind == BJ_SLL) a.shl(eax, sa);
               else                     a.shr(eax, sa);
            }
            a.movsxd(rax, eax);
            a.mov(gpr(rd), rax);
            return;
         case BJ_SRA:
            /* The VR4300 shifts all 64 bits and keeps the low word. */
            load(rax, rt);
            if (sa)
               a.sar(rax, sa);
            a.movsxd(rax, eax);
            a.mov(gpr(rd), rax);
            return;
         case BJ_SLLV: case BJ_SRLV:
            load(ecx, rs);
            load(eax, rt);
            if (insn.kind == BJ_SLLV) a.shl(eax, x86::cl);   /* a 32-bit shift uses cl & 31 */
            else                      a.shr(eax, x86::cl);
            a.movsxd(rax, eax);
            a.mov(gpr(rd), rax);
            return;
         case BJ_SRAV:
            load(ecx, rs);
            a.and_(ecx, 31);
            load(rax, rt);
            a.sar(rax, x86::cl);
            a.movsxd(rax, eax);
            a.mov(gpr(rd), rax);
            return;
         case BJ_DSLL: case BJ_DSRL: case BJ_DSRA:
         case BJ_DSLL32: case BJ_DSRL32: case BJ_DSRA32:
         {
            const unsigned amount = sa + (insn.kind >= BJ_DSLL32 ? 32 : 0);
            load(rax, rt);
            if (amount)
            {
               if (insn.kind == BJ_DSLL || insn.kind == BJ_DSLL32)      a.shl(rax, amount);
               else if (insn.kind == BJ_DSRL || insn.kind == BJ_DSRL32) a.shr(rax, amount);
               else                                                     a.sar(rax, amount);
            }
            a.mov(gpr(rd), rax);
            return;
         }
         case BJ_DSLLV: case BJ_DSRLV: case BJ_DSRAV:
            load(ecx, rs);
            load(rax, rt);
            if (insn.kind == BJ_DSLLV)      a.shl(rax, x86::cl);   /* a 64-bit shift uses cl & 63 */
            else if (insn.kind == BJ_DSRLV) a.shr(rax, x86::cl);
            else                            a.sar(rax, x86::cl);
            a.mov(gpr(rd), rax);
            return;

         case BJ_MFHI: case BJ_MFLO:
            a.mov(rax, x86::qword_ptr(x86::rbx, insn.kind == BJ_MFHI ? be.hi : be.lo));
            a.mov(gpr(rd), rax);
            return;
         case BJ_MTHI: case BJ_MTLO:
            load(rax, rs);
            a.mov(x86::qword_ptr(x86::rbx, insn.kind == BJ_MTHI ? be.hi : be.lo), rax);
            return;
         default:
            return;
      }
   }

   /* A load or store. The inline path is taken when the interpreter's
    * instruction would do exactly this: the address is a sign-extended
    * 32-bit value, aligned for the access, and the handler for its 64 KiB
    * region is the plain RDRAM one. (The table is consulted, not assumed:
    * regions change handler while a frame buffer is being tracked.) A store
    * also requires that no block was made from the page it writes.
    * Everything else goes to the interpreter's instruction, out of line.
    * A load into r0 keeps the checks, because the access can still fault,
    * and drops the read, which has no other effect. */
   void memory(const bjit_insn &insn, bool in_slot, const Label &slot_join)
   {
      const uint32_t op = insn.op;
      const unsigned rs = rs_of(op), rt = rt_of(op);
      const bool store = BJIT_IS_STORE(insn.kind);
      const x86::Gp rax = x86::rax, eax = x86::eax, rcx = x86::rcx, ecx = x86::ecx,
                    rdx = x86::rdx, edx = x86::edx;
      unsigned size;   /* log2 of the access size */
      SlowPath slow;

      switch (insn.kind)
      {
         case BJ_LB: case BJ_LBU: case BJ_SB: size = 0; break;
         case BJ_LH: case BJ_LHU: case BJ_SH: size = 1; break;
         case BJ_LD: case BJ_SD: size = 3; break;
         default: size = 2; break;
      }
      slow.insn = &insn;
      slow.entry = a.new_label();
      slow.resume = in_slot ? slot_join : a.new_label();
      slow.in_slot = in_slot;
      slow.pc_is_current = pc_known && pc_value == insn.addr;

      load(rax, rs);
      if (simm_of(op))
         a.add(rax, simm_of(op));
      a.movsxd(rcx, eax);
      a.cmp(rcx, rax);
      a.jne(slow.entry);
      if (size)
      {
         a.test(x86::al, (1 << size) - 1);
         a.jnz(slow.entry);
      }
      a.mov(ecx, eax);
      a.shr(ecx, 16);
      a.mov(rdx, (uint64_t)(uintptr_t)(store ? be.env.write_rdram[size] : be.env.read_rdram[size]));
      a.cmp(x86::qword_ptr(x86::rbx, rcx, 3, store ? be.writemem[size] : be.readmem[size]), rdx);
      a.jne(slow.entry);
      a.and_(eax, 0x7FFFFF);

      if (store)
      {
         a.mov(ecx, eax);
         a.shr(ecx, 12);
         a.cmp(x86::byte_ptr(x86::rbx, rcx, 0, be.code_page), 0);
         a.jne(slow.entry);
      }

      /* RDRAM is host-endian 32-bit words: a byte is at its address ^ 3, a
       * halfword at ^ 2, and a doubleword is two words, high first. */
      switch (insn.kind)
      {
         case BJ_LB: case BJ_LBU:
            if (rt)
            {
               a.xor_(eax, 3);
               if (insn.kind == BJ_LB) a.movsx(rax, x86::byte_ptr(x86::r15, rax));
               else                    a.movzx(eax, x86::byte_ptr(x86::r15, rax));
            }
            break;
         case BJ_LH: case BJ_LHU:
            if (rt)
            {
               a.xor_(eax, 2);
               if (insn.kind == BJ_LH) a.movsx(rax, x86::word_ptr(x86::r15, rax));
               else                    a.movzx(eax, x86::word_ptr(x86::r15, rax));
            }
            break;
         case BJ_LW:
            if (rt) a.movsxd(rax, x86::dword_ptr(x86::r15, rax));
            break;
         case BJ_LWU:
            if (rt) a.mov(eax, x86::dword_ptr(x86::r15, rax));
            break;
         case BJ_LD:
            if (rt)
            {
               a.mov(edx, x86::dword_ptr(x86::r15, rax, 0, 4));
               a.mov(eax, x86::dword_ptr(x86::r15, rax));
               a.shl(rax, 32);
               a.or_(rax, rdx);
            }
            break;
         case BJ_SB:
            a.xor_(eax, 3);
            load(edx, rt);
            a.mov(x86::byte_ptr(x86::r15, rax), x86::dl);
            break;
         case BJ_SH:
            a.xor_(eax, 2);
            load(edx, rt);
            a.mov(x86::word_ptr(x86::r15, rax), x86::dx);
            break;
         case BJ_SW:
            load(edx, rt);
            a.mov(x86::dword_ptr(x86::r15, rax), edx);
            break;
         case BJ_SD:
            load(rdx, rt);
            a.mov(x86::dword_ptr(x86::r15, rax, 0, 4), edx);
            a.shr(rdx, 32);
            a.mov(x86::dword_ptr(x86::r15, rax), edx);
            break;
         default:
            break;
      }
      if (!store && rt)
         a.mov(gpr(rt), rax);

      if (!in_slot)
      {
         a.bind(slow.resume);
         pc_known = false;   /* the two paths leave PC different */
      }
      slow_paths.push_back(slow);
   }

   void slow_path(const SlowPath &slow)
   {
      const bjit_insn &insn = *slow.insn;
      a.bind(slow.entry);
      if (!slow.pc_is_current)
         a.mov(pc(), insn.addr);
      if (slow.in_slot)
      {
         a.mov(x86::dword_ptr(x86::rbx, be.delay_slot), 1);
         call(insn.may_store ? (const void *)be.env.slot_store : (const void *)be.env.slot);
      }
      else
      {
         a.mov(kArg0, insn.addr + 4);
         call(insn.may_store ? (const void *)be.env.step_store : (const void *)be.env.step);
         a.test(x86::eax, x86::eax);
         a.jnz(leave);
      }
      a.jmp(slow.resume);
   }

   /* A branch and its delay slot, in the interpreter's order (DECLARE_JUMP):
    * condition and target from the registers as they are before the slot,
    * then the link register, then the slot, then the tail. */
   void branch(const bjit_insn &insn, const bjit_insn &slot)
   {
      const uint32_t op = insn.op;
      const unsigned rs = rs_of(op), rt = rt_of(op);
      const x86::Gp rax = x86::rax, taken = x86::r12d;
      const Label join = a.new_label();
      Label skipped;

      switch (insn.kind)
      {
         case BJ_BEQ: case BJ_BNE:
            load(rax, rs);
            if (rt) a.cmp(rax, gpr(rt));
            else    a.test(rax, rax);
            if (insn.kind == BJ_BEQ) a.sete(x86::r12b);
            else                     a.setne(x86::r12b);
            a.movzx(taken, x86::r12b);
            break;
         case BJ_BLEZ: case BJ_BGTZ: case BJ_BLTZ: case BJ_BGEZ:
            load(rax, rs);
            a.cmp(rax, 0);
            if (insn.kind == BJ_BLEZ)      a.setle(x86::r12b);
            else if (insn.kind == BJ_BGTZ) a.setg(x86::r12b);
            else if (insn.kind == BJ_BLTZ) a.setl(x86::r12b);
            else                           a.setge(x86::r12b);
            a.movzx(taken, x86::r12b);
            break;
         case BJ_JR:
            load(x86::r13d, rs);
            a.mov(taken, 1);
            break;
         default:   /* BJ_J */
            a.mov(taken, 1);
            break;
      }
      if (insn.link)
         a.mov(gpr(insn.link), (int32_t)(insn.addr + 8));
      if (insn.likely)
      {
         skipped = a.new_label();
         a.test(taken, taken);
         a.jz(skipped);
      }

      if (slot.kind == BJ_INTERP)
      {
         set_pc(slot.addr);
         a.mov(x86::dword_ptr(x86::rbx, be.delay_slot), 1);
         call(slot.may_store ? (const void *)be.env.slot_store : (const void *)be.env.slot);
      }
      else
      {
         if (BJIT_IS_LOAD(slot.kind) || BJIT_IS_STORE(slot.kind))
            memory(slot, true, join);
         else
            alu(slot);
         a.mov(pc(), slot.addr + 4);
      }
      a.bind(join);
      a.mov(kArg0, taken);
      if (insn.kind == BJ_JR) a.mov(kArg1, x86::r13d);
      else                    a.mov(kArg1, insn.target);
      call((const void *)be.env.branch_tail);

      if (insn.likely)
      {
         /* Not taken: the slot is skipped, and the tail does the rest. */
         a.jmp(leave);
         a.bind(skipped);
         a.mov(pc(), slot.addr + 4);
         a.xor_(kArg0, kArg0);
         a.xor_(kArg1, kArg1);
         call((const void *)be.env.branch_tail);
      }
      pc_known = false;
   }
};

/* void enter(void *code): saves what the convention above uses, sets rbx,
 * r15 and r14, and jumps to the block with the stack aligned for a call
 * (and, on Windows, the 32 bytes a callee may write above its return
 * address). */
bool build_trampoline(Backend &b)
{
   CodeHolder code;
   FailureFlag failure;
   if (code.init(b.runtime.environment(), b.runtime.cpu_features()) != Error::kOk)
      return false;
   code.set_error_handler(&failure);
   x86::Assembler a(&code);
   const Label leave = a.new_label();
#if defined(_WIN32)
   static const x86::Gp saved[] = { x86::rbx, x86::rbp, x86::rsi, x86::rdi, x86::r12, x86::r13, x86::r14, x86::r15 };
   const int frame = 40;
#else
   static const x86::Gp saved[] = { x86::rbx, x86::rbp, x86::r12, x86::r13, x86::r14, x86::r15 };
   const int frame = 8;
#endif
   const int count = (int)(sizeof(saved) / sizeof(saved[0]));
   for (int i = 0; i < count; ++i)
      a.push(saved[i]);
   a.sub(x86::rsp, frame);
   a.mov(x86::rbx, (uint64_t)(uintptr_t)b.env.reg);
   a.mov(x86::r15, (uint64_t)(uintptr_t)b.env.rdram);
   a.lea(x86::r14, x86::ptr(leave));
   a.jmp(kArg0Wide);
   a.bind(leave);
   a.add(x86::rsp, frame);
   for (int i = count - 1; i >= 0; --i)
      a.pop(saved[i]);
   a.ret();
   return !failure.failed && b.runtime.add(&b.enter, &code) == Error::kOk && b.enter;
}

} // namespace

extern "C" int bjit_backend_init(const struct bjit_env *env)
{
   Backend *b = new (std::nothrow) Backend;
   bool ok = b != nullptr;
   if (!ok)
      return 0;
   b->env = *env;
   ok = displacement(env->reg, env->hi, &b->hi)
     && displacement(env->reg, env->lo, &b->lo)
     && displacement(env->reg, env->pc, &b->pc)
     && displacement(env->reg, env->delay_slot, &b->delay_slot)
     && displacement(env->reg, env->code_page, &b->code_page);
   for (int i = 0; i < 4 && ok; ++i)
      ok = displacement(env->reg, env->readmem[i], &b->readmem[i])
        && displacement(env->reg, env->writemem[i], &b->writemem[i]);
   if (!ok || !build_trampoline(*b))
   {
      delete b;
      return 0;
   }
   backend = b;
   return 1;
}

extern "C" void bjit_backend_shutdown(void)
{
   delete backend;
   backend = nullptr;
}

extern "C" void *bjit_backend_compile(const struct bjit_insn *insns, unsigned count)
{
   CodeHolder code;
   FailureFlag failure;
   void *entry = nullptr;
   if (!backend || !count)
      return nullptr;
   if (code.init(backend->runtime.environment(), backend->runtime.cpu_features()) != Error::kOk)
      return nullptr;
   code.set_error_handler(&failure);
   x86::Assembler a(&code);
   BlockEmitter(a, *backend).emit(insns, count);
   if (failure.failed || backend->runtime.add(&entry, &code) != Error::kOk)
      return nullptr;
   return entry;
}

extern "C" void bjit_backend_release(void *code)
{
   if (backend && code)
      backend->runtime.release(code);
}

extern "C" void bjit_backend_enter(void *code)
{
   backend->enter(code);
}

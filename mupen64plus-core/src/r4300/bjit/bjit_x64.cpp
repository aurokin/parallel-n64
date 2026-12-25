/* Block JIT: x86-64 backend, on asmjit's raw assembler.
 *
 * Register convention inside a block:
 *   rbx   &reg[16] (bjit_env.reg + 16); the rest of the machine state is
 *         addressed from it by a 32-bit displacement
 *   r15   RDRAM
 *   r14   where a block jumps to leave
 *   rbp   scratch out of line in a costed block: a stub's address, the
 *         virtual address of a mapped access
 *   r12d  a branch's condition, r13d a register jump's target: both must
 *         survive the delay slot, which may call the interpreter
 *   rax, rcx, rdx are scratch; rsi, rdi and r8-r11 hold the register
 *   cache (on Windows the trampoline saves rsi and rdi).
 * A block that reaches the end of a branch without having called C since
 * its last check may jump to the next block instead of leaving: the chain
 * table (bjit_chain_entry) gives the block for a PC. With
 * bjit_env.check_source, every block first compares its source words with
 * memory, however it was entered.
 * Guest registers: memory (reg[]) is always current. Every result is stored
 * when it is produced (write-through), so exits, calls and exceptions need
 * no flush. Within a block, copies of guest registers are kept in the
 * registers listed in kCache: a copy is made when a register is first read
 * or written and dropped at every call into the interpreter, which may
 * change any register. A slow path, which calls the interpreter and then
 * resumes inline code, reloads every copy the inline code expects at the
 * resume point. r0 is never copied: it reads as zero and is never written.
 * rbx points at reg[16], so every register is an 8-bit displacement away.
 *
 * A block is entered by a jump with the stack aligned for a call, so it
 * needs no frame, and it leaves by `jmp r14`. */
#include <asmjit/core.h>
#include <asmjit/x86.h>

#include <cstddef>
#include <cstdint>
#include <new>
#include <vector>

#include "bjit_emit.h"
#include "r4300/cpu_time_private.h"

using namespace asmjit;

namespace {

#if defined(_WIN32)
const x86::Gp kArg0 = x86::ecx, kArg1 = x86::edx, kArg0Wide = x86::rcx;
const x86::Gp kArgs[4] = { x86::rcx, x86::rdx, x86::r8, x86::r9 };
#else
const x86::Gp kArg0 = x86::edi, kArg1 = x86::esi, kArg0Wide = x86::rdi;
const x86::Gp kArgs[4] = { x86::rdi, x86::rsi, x86::rdx, x86::rcx };
#endif

/* Host registers that hold copies of guest registers. Nothing relies on
 * them across a call, and the argument registers among them are written
 * only right before one. */
const x86::Gp kCache[] = { x86::rsi, x86::rdi, x86::r8, x86::r9, x86::r10, x86::r11 };
constexpr int kCacheSize = (int)(sizeof(kCache) / sizeof(kCache[0]));
/* rbx points this many registers into reg[]. */
constexpr int kBaseReg = 16;

/* The guest register each cache register holds; 0 for none (r0 is never
 * held). */
struct CacheMap
{
   uint8_t guest[kCacheSize] = {};
};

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
   int32_t hi, lo, pc, delay_slot, cached_load, code_page, readmem[4], writemem[4];
   int32_t cp0_status, cp0_regs, fpr_simple, fpr_double, fpr_full, fpr_fs_simple, fpu_result, fcr31;
   int32_t tlb_lut_r, tlb_lut_w, rdram_store_handler;
   int32_t count, last_addr, next_interrupt, skip_jump, count_per_op, count_rest, chain, source_changed;
   int32_t cost_state, cost_instructions, mapping_generation;
   /* cost_fetch and cost_data behind a stub that keeps every register the
    * block may have in use (build_cost_stub). */
   void *cost_fetch_stub = nullptr, *cost_data_stub = nullptr;
   /* What a block's loads and stores have in common and seldom need
    * (BlockEmitter::guard_stub, mapped_stub), by store, unaligned and size. */
   void *guard_stubs[2][4] = {}, *mapped_stubs[2][2][4] = {};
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
   BlockEmitter(x86::Assembler &assembler, const Backend &b, unsigned flags) : a(assembler), be(b),
      reports((flags & BJIT_CODE_REPORTS) != 0), costed((flags & BJIT_CODE_COSTED) != 0) {}

   void emit(const bjit_insn *insns, unsigned count,
      const uint32_t *words, uint32_t mapping)
   {
      const uint32_t end = insns[count - 1].addr + 4;
      bool falls_through = true;
      const Label source_changed = a.new_label();
      leave = a.new_label();
      event = a.new_label();
      pc_known = true;
      pc_value = insns[0].addr;

      if (mapping && be.env.chain)
      {
         /* bjit_backend_init checked that the whole table is in reach. */
         a.cmp(state32((int32_t)(be.tlb_lut_r + (pc_value >> 12) * 4)), (int32_t)mapping);
         a.jne(leave);
      }
      if (be.env.check_source)
         check_source(insns, count, words, source_changed);
      if (costed && !BJIT_IS_INTERP(insns[0].kind))
         cost_entry(insns[0]);

      for (unsigned i = 0; i < count && falls_through; ++i)
      {
         const bjit_insn &insn = insns[i];
         charge(insn);
         cost_line(insn);
         if (BJIT_IS_BRANCH(insn.kind))
         {
            branch(insn, insns[i + 1]);
            falls_through = false;
         }
         else if (insn.kind == BJ_INTERP_END)
         {
            interpreter_call(insn);
            if (be.env.chain)
            {
               call((const void *)be.env.next_block);
               a.test(x86::rax, x86::rax);
               a.jz(leave);
               a.jmp(x86::rax);
            }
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
         else
            plain(insn, false, Label());
      }
      if (falls_through)
      {
         if (costed)
            cost_leave(insns[count - 1]);
         set_pc(end);
      }
      a.bind(leave);
      a.jmp(x86::r14);

      if (cost_entry_used)
         cost_entry_cold(insns[0]);
      for (const MappedAccess &access : mapped_accesses)
         mapped_access(access);
      for (const CostCall &cold : cost_calls)
         cost_call(cold);
      for (const SlowPath &slow : slow_paths)
         slow_path(slow);
      for (const FpuCall &cold : fpu_calls)   /* adds to cop1_failures */
         fpu_call_cold(cold);
      for (const Cop1Failure &failure : cop1_failures)
         cop1_failure(failure);
      for (const Cop1Branch &branch : cop1_branches)
         cop1_branch(branch);
      for (const CTail &tail : c_tails)
         c_tail(tail);
      if (event_used)
      {
         a.bind(event);
         const Label out = a.new_label();
         call((const void *)be.env.event);
         a.test(x86::rax, x86::rax);
         a.jz(out);
         a.jmp(x86::rax);
         a.bind(out);
         a.jmp(x86::r14);
      }
      if (be.env.check_source)
      {
         a.bind(source_changed);
         a.mov(state32(be.source_changed), 1);
         a.jmp(x86::r14);
      }
   }

   /* A load or store at eax, with ecx its page index, whose bank's handler is
    * not the plain one: carry set if it may go on inline (guard_check).
    * Keeps eax; rcx and rdx go. */
   void guard_stub(bool store, unsigned size)
   {
      const Label clean = a.new_label(), refused = a.new_label();
      guard_check(store, size, clean, refused);
      a.bind(refused);
      a.clc();
      a.ret();
      a.bind(clean);
      a.stc();
      a.ret();
   }

   /* The same in a costed block that translates mapped accesses, with rcx the
    * bjit_insn: translate() and the cost of the access, which the model looks
    * up by the virtual address. Zero set: paid for, the physical address, kseg0
    * form, in eax. Carry set: not mapped, but it may go on inline, eax as it
    * was. Neither: the interpreter's instruction. rcx, rdx and rbp go. */
   void mapped_stub(bool store, bool unaligned, unsigned size)
   {
      const x86::Gp eax = x86::eax, ecx = x86::ecx, rcx = x86::rcx, edx = x86::edx, rdx = x86::rdx;
      const Label slow = a.new_label(), guarded = a.new_label(), marked = a.new_label(), clean = a.new_label(),
                  plain = a.new_label(), miss = a.new_label(), paid = a.new_label();
      const x86::Mem insn = x86::qword_ptr(x86::rsp);
      a.push(rcx);
      a.mov(x86::ebp, eax);
      a.mov(ecx, eax);
      a.shr(ecx, 16);
      translate(store, unaligned, size, slow, guarded, marked);
      a.bind(plain);
      if (store)
         code_page_test(slow);
      cost_mapped_page(x86::ebp, miss);
      cost_lookup(store, x86::ebp, miss);
      if (store)
      {
         a.mov(rdx, insn);
         a.test(x86::byte_ptr(rdx, offsetof(struct bjit_insn, cost_flags)), BJIT_COST_MARK);
         a.jz(paid);
         cost_mark();
      }
      a.bind(paid);
      a.lea(x86::rsp, x86::ptr(x86::rsp, 8));
      a.xor_(edx, edx);
      a.ret();
      a.bind(miss);
      a.mov(rcx, insn);
      a.mov(edx, x86::ebp);
      a.mov(x86::rbp, (uint64_t)(uintptr_t)be.cost_data_stub);
      a.call(x86::rbp);
      a.jmp(paid);
      /* A mapped page beside a guard's mark has its own check. */
      a.bind(marked);
      guard_check(store, size, plain, slow);
      a.jmp(slow);
      a.bind(guarded);
      guard_check(store, size, clean, slow);
      a.bind(slow);
      a.lea(x86::rsp, x86::ptr(x86::rsp, 8));
      a.or_(edx, -1);
      a.ret();
      a.bind(clean);
      a.lea(x86::rsp, x86::ptr(x86::rsp, 8));
      a.xor_(edx, edx);
      a.cmp(edx, 1);
      a.ret();
   }

private:
   /* bjit_env.check_source: the words the block was made from against
    * memory, two at a time. Nothing has run yet, so a difference leaves
    * with PC at the block. */
   void check_source(const bjit_insn *insns, unsigned count, const uint32_t *words, const Label &changed)
   {
      unsigned i = 0;
      int32_t offset;
      x86::Gp base = x86::r15;
      if (!displacement(be.env.rdram, words, &offset) || offset > INT32_MAX - (int32_t)(4 * count))
      {
         base = x86::rdx;
         a.mov(base, (uint64_t)(uintptr_t)words);
         offset = 0;
      }
      for (; i + 1 < count; i += 2)
      {
         a.mov(x86::rax, (uint64_t)insns[i].op | (uint64_t)insns[i + 1].op << 32);
         a.cmp(x86::qword_ptr(base, offset + (int32_t)(4 * i)), x86::rax);
         a.jne(changed);
      }
      if (i < count)
      {
         a.cmp(x86::dword_ptr(base, offset + (int32_t)(4 * i)), (int32_t)insns[i].op);
         a.jne(changed);
      }
   }

   /* An inline instruction that met the case it does not handle (memory
    * that is not plain RDRAM, an overflow): the interpreter's instruction
    * runs instead, out of line. */
   struct SlowPath
   {
      const bjit_insn *insn;
      Label entry, resume;
      bool in_slot;
      bool pc_is_current;   /* PC already names this instruction */
      CacheMap resume_map;  /* the copies the inline code holds at `resume` */
      /* A load or store whose bank's handler is not the plain one goes to
       * `guarded`, which goes on to `access`, the inline access, or `entry`. */
      bool memory = false, store = false;
      unsigned size = 0;
      bool has_guarded = true;
      Label guarded, access;
   };

   /* What is known about a branch where its tail is emitted. */
   enum class Taken { kNo, kYes, kByFlag /* r12d */ };

   /* The end of a branch through bjit_env.branch_tail. `set_pc` is for a
    * slot that ran inline, `entry` for one the interpreter ran, which has
    * set PC itself (to an exception vector, if the slot raised one). */
   struct CTail
   {
      const bjit_insn *insn, *slot;
      Label set_pc, entry;
      uint32_t after;
      Taken taken;
   };

   /* A costed block's call to cost_fetch or cost_data, out of line. eax is
    * the address for cost_data and is kept. */
   struct CostCall
   {
      const bjit_insn *insn;
      Label entry, resume;
      bool data;
   };

   /* A costed block's load or store through the TLB, out of line. */
   struct MappedAccess
   {
      const bjit_insn *insn;
      Label entry, resume, slow, access;
      bool store, unaligned;
      unsigned size;
   };

   x86::Assembler &a;
   const Backend &be;
   /* How the block pays the cost model: BJIT_CODE_*. */
   const bool reports, costed;
   Label cost_cold, cost_ready, cost_page, cost_other_page, cost_pipe;
   bool cost_entry_used = false;
   std::vector<CostCall> cost_calls;
   std::vector<MappedAccess> mapped_accesses;
   Label leave, event;
   bool event_used = false;
   std::vector<SlowPath> slow_paths;
   std::vector<CTail> c_tails;
   /* What PC holds at this point of the block, when that is known. PC is
    * written only where C code can see it: before an interpreter call and
    * when the block leaves. */
   bool pc_known = false;
   uint32_t pc_value = 0;

   /* The register cache at this point of the block, and when each entry
    * was last used (the least recent is replaced first). */
   CacheMap cache;
   uint32_t last_use[kCacheSize] = {};
   uint32_t use_clock = 0;

   x86::Mem gpr(unsigned r) const { return x86::qword_ptr(x86::rbx, ((int32_t)r - kBaseReg) * 8); }
   x86::Mem pc() const { return x86::dword_ptr(x86::rbx, be.pc); }
   x86::Mem state32(int32_t displacement) const { return x86::dword_ptr(x86::rbx, displacement); }

   int cached(unsigned r) const
   {
      for (int i = 0; i < kCacheSize; ++i)
         if (cache.guest[i] == r)
            return i;
      return -1;
   }

   /* The cache register for guest r, which it may not hold yet: r's own,
    * else a free one, else the least recently used. An instruction reads
    * all its sources before it produces anything, and a source just read
    * is never the least recent, so no source is replaced while needed. */
   int claim(unsigned r)
   {
      int slot = cached(r);
      if (slot < 0)
      {
         slot = 0;
         for (int i = 0; i < kCacheSize; ++i)
         {
            if (!cache.guest[i]) { slot = i; break; }
            if (last_use[i] < last_use[slot]) slot = i;
         }
         cache.guest[slot] = (uint8_t)r;
      }
      last_use[slot] = ++use_clock;
      return slot;
   }

   /* Guest r (not r0) in a host register. It is the cache's copy: read it,
    * never write it. */
   x86::Gp src(unsigned r)
   {
      const bool hit = cached(r) >= 0;
      const int slot = claim(r);
      if (!hit)
         a.mov(kCache[slot], gpr(r));
      return kCache[slot];
   }
   x86::Gp src32(unsigned r) { return src(r).r32(); }

   /* Copies guest r into dst, a scratch register, at dst's width (a 32-bit
    * copy clears the upper half). */
   void load(const x86::Gp &dst, unsigned r)
   {
      if (r == 0)
         a.xor_(dst.r32(), dst.r32());
      else
         a.mov(dst, dst.size() == 8 ? src(r) : src32(r));
   }

   /* An instruction's result for guest r: stored to memory and kept as r's
    * copy. Nothing for r0. Neither move changes the flags. */
   void commit(unsigned r, const x86::Gp &value)
   {
      if (r == 0)
         return;
      a.mov(gpr(r), value);
      a.mov(kCache[claim(r)], value);
   }

   /* The same for a constant, a sign-extended 32-bit value. */
   void commit(unsigned r, int32_t value)
   {
      if (r == 0)
         return;
      a.mov(gpr(r), value);
      a.mov(kCache[claim(r)], (int64_t)value);
   }

   /* After a call into the interpreter, which may have changed any guest
    * register and every caller-saved host register. */
   void forget_cache()
   {
      cache = CacheMap();
   }

   /* Makes the cache registers hold what `map` says, from memory. */
   void reload(const CacheMap &map)
   {
      for (int i = 0; i < kCacheSize; ++i)
         if (map.guest[i])
            a.mov(kCache[i], gpr(map.guest[i]));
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

   /* bjit_insn.charge: the cost model's report for this instruction and
    * the charge - 1 after it. The plan the block was made from outlives the
    * code (bjit_backend_compile), so the call takes its address. A call:
    * nothing in the flags or the scratch registers survives it. */
   void charge(const bjit_insn &insn)
   {
      if (!insn.charge)
         return;
      a.mov(kArgs[0], (uint64_t)(uintptr_t)&insn);
      a.mov(kArgs[1].r32(), (uint32_t)insn.charge);
      call((const void *)be.env.charge);
      forget_cache();
   }

   /* ---- costed blocks (bjit_insn.cost_flags, bjit_env.cost_*) ---- */

   int32_t cost_field(size_t offset) const { return be.cost_state + (int32_t)offset; }
   x86::Mem cost32(size_t offset) const { return state32(cost_field(offset)); }
   x86::Mem cost64(size_t offset) const { return x86::qword_ptr(x86::rbx, cost_field(offset)); }

   x86::Mem itag(uint32_t addr) const
   {
      return cost32(offsetof(struct cpu_time_state, itag) + 4 * ((addr >> 5) & (CPU_TIME_ICACHE_LINES - 1)));
   }

   /* The block starts in a line that is in the I-cache, for mapped code in
    * the page whose lookup the model did last, and with a clean pipeline.
    * cost_entry_cold settles two more cases, the other page of the
    * instruction micro-TLB and a load just before the block; cost_enter does
    * what else there is to do. */
   void cost_entry(const bjit_insn &insn)
   {
      cost_entry_used = true;
      cost_cold = a.new_label();
      cost_ready = a.new_label();
      cost_pipe = a.new_label();
      a.cmp(itag(insn.addr), (int32_t)insn.itag);
      a.jne(cost_cold);
      if ((insn.addr & 0xC0000000u) != 0x80000000u)
      {
         cost_other_page = a.new_label();
         cost_page = a.new_label();
         a.cmp(cost32(offsetof(struct cpu_time_state, fetch_vpn)), (int32_t)(insn.addr >> 12));
         a.jne(cost_other_page);
         a.bind(cost_page);
         a.mov(x86::eax, state32(be.mapping_generation));
         a.cmp(cost32(offsetof(struct cpu_time_state, fetch_generation)), x86::eax);
         a.jne(cost_cold);
      }
      a.cmp(cost32(offsetof(struct cpu_time_state, pipe)), (int32_t)CPU_TIME_PIPE_CLEAN);
      a.jne(cost_pipe);
      a.bind(cost_ready);
   }

   void cost_entry_cold(const bjit_insn &insn)
   {
      const x86::Gp eax = x86::eax, ecx = x86::ecx, edx = x86::edx;
      if ((insn.addr & 0xC0000000u) != 0x80000000u)
      {
         /* cpu_time_model.c, fetch_page_held */
         a.bind(cost_other_page);
         a.mov(eax, (int32_t)(insn.addr >> 12));
         a.cmp(cost32(offsetof(struct cpu_time_state, fetch_other)), eax);
         a.jne(cost_cold);
         a.mov(edx, state32(be.mapping_generation));
         a.cmp(cost32(offsetof(struct cpu_time_state, fetch_generation)), edx);
         a.jne(cost_cold);
         a.mov(edx, cost32(offsetof(struct cpu_time_state, fetch_vpn)));
         a.mov(cost32(offsetof(struct cpu_time_state, fetch_other)), edx);
         a.mov(cost32(offsetof(struct cpu_time_state, fetch_vpn)), eax);
         a.xor_(ecx, ecx);
         a.cmp(cost32(offsetof(struct cpu_time_state, itlb)), eax);
         a.sete(x86::cl);
         a.mov(cost32(offsetof(struct cpu_time_state, itlb_oldest)), ecx);
         a.jmp(cost_page);
      }

      /* A load into a general register and nothing else in the pipeline:
       * cpu_time_interlock with this instruction's rs and rt fields. */
      const Label stall = a.new_label(), clean = a.new_label();
      const int rs = insn.model.rs_field, rt = insn.model.rt_field;
      a.bind(cost_pipe);
      a.mov(eax, cost32(offsetof(struct cpu_time_state, pipe)));
      a.mov(ecx, eax);
      a.xor_(ecx, (int32_t)CPU_TIME_PIPE_CLEAN);
      a.cmp(ecx, 0xFF);
      a.ja(cost_cold);
      if (rs > 0)
      {
         a.cmp(x86::al, rs);
         a.je(stall);
      }
      if (rt > 0 && rt != rs)
      {
         a.cmp(x86::al, rt);
         a.je(stall);
      }
      a.bind(clean);
      a.mov(cost32(offsetof(struct cpu_time_state, pipe)), (int32_t)CPU_TIME_PIPE_CLEAN);
      a.jmp(cost_ready);
      a.bind(stall);
      if (rs > 0 || rt > 0)
      {
         a.add(cost64(offsetof(struct cpu_time_state, now)), (int32_t)insn.load_stall);
         a.jmp(clean);
      }

      a.bind(cost_cold);
      a.mov(kArgs[0], (uint64_t)(uintptr_t)&insn);
      call((const void *)be.env.cost_enter);
      a.test(x86::eax, x86::eax);
      a.jnz(cost_ready);
      a.jmp(x86::r14);
   }

   /* An instruction that starts an I-cache line. Between instructions, so
    * only the register cache is in use. */
   void cost_line(const bjit_insn &insn)
   {
      if (!costed || !(insn.cost_flags & BJIT_COST_LINE) || BJIT_IS_INTERP(insn.kind))
         return;
      CostCall cold = { &insn, a.new_label(), a.new_label(), false };
      a.cmp(itag(insn.addr), (int32_t)insn.itag);
      a.jne(cold.entry);
      a.bind(cold.resume);
      cost_calls.push_back(cold);
   }

   /* A load or store that will be done inline at eax, a kseg0 or kseg1
    * address. rcx and rdx go. */
   void cost_access(const bjit_insn &insn, bool store, const Label &resume)
   {
      const CostCall cold = { &insn, a.new_label(), resume, true };
      cost_lookup(store, x86::eax, cold.entry);
      if (store && (insn.cost_flags & BJIT_COST_MARK))
         cost_mark();
      cost_calls.push_back(cold);
   }

   /* The line of `vaddr`, whose physical address in kseg0 form is in eax, is in
    * the D-cache, or `miss`. The D-cache is tagged with kseg0 addresses
    * (CPU_TIME_DTAG), so a kseg1 address matches no tag. rcx and rdx go. */
   void cost_lookup(bool store, const x86::Gp &vaddr, const Label &miss)
   {
      a.mov(x86::ecx, vaddr);
      a.shr(x86::ecx, 4);
      a.mov(x86::edx, x86::eax);
      a.and_(x86::ecx, CPU_TIME_DCACHE_LINES - 1);
      a.and_(x86::edx, -4096);
      a.cmp(x86::dword_ptr(x86::rbx, x86::rcx, 2, cost_field(offsetof(struct cpu_time_state, dtag))), x86::edx);
      a.jne(miss);
      if (store)
         a.mov(x86::byte_ptr(x86::rbx, x86::rcx, 0, cost_field(offsetof(struct cpu_time_state, ddirty))), 1);
   }

   /* The mapped page of `vaddr` is one the model knows to be cached. */
   void cost_mapped_page(const x86::Gp &vaddr, const Label &miss)
   {
      a.mov(x86::ecx, vaddr);
      a.shr(x86::ecx, 12);
      a.movzx(x86::edx, x86::cl);
      static_assert(CPU_TIME_DATA_PAGES == 256, "the index is the page's low byte");
      a.cmp(x86::dword_ptr(x86::rbx, x86::rdx, 2, cost_field(offsetof(struct cpu_time_state, data_pages))), x86::ecx);
      a.jne(miss);
      a.mov(x86::edx, state32(be.mapping_generation));
      a.cmp(cost32(offsetof(struct cpu_time_state, data_generation)), x86::edx);
      a.jne(miss);
   }

   /* BJIT_COST_MARK: what this store leaves for the instruction after it. */
   void cost_mark()
   {
      a.mov(x86::byte_ptr(x86::rbx, cost_field(offsetof(struct cpu_time_state, pipe)
                  + offsetof(cpu_time_pipe, flags))), CPU_TIME_PIPE_CACHED_STORE);
   }

   void cost_call(const CostCall &cold)
   {
      a.bind(cold.entry);
      if (cold.data)
         a.mov(x86::edx, x86::eax);
      a.mov(x86::rcx, (uint64_t)(uintptr_t)cold.insn);
      a.mov(x86::rbp, (uint64_t)(uintptr_t)(cold.data ? be.cost_data_stub : be.cost_fetch_stub));
      a.call(x86::rbp);
      a.jmp(cold.resume);
   }

   void mapped_access(const MappedAccess &access)
   {
      a.bind(access.entry);
      a.mov(x86::rcx, (uint64_t)(uintptr_t)access.insn);
      a.mov(x86::rbp, (uint64_t)(uintptr_t)be.mapped_stubs[access.store][access.unaligned][access.size]);
      a.call(x86::rbp);
      a.jz(access.resume);
      a.jc(access.access);
      a.jmp(access.slow);
   }

   /* No block was made from the page the store at eax writes. */
   void code_page_test(const Label &otherwise)
   {
      a.mov(x86::ecx, x86::eax);
      a.and_(x86::ecx, 0x7FFFFF);
      a.shr(x86::ecx, 12);
      a.cmp(x86::byte_ptr(x86::rbx, x86::rcx, 0, be.code_page), 0);
      a.jne(otherwise);
   }

   /* The state the model has after `last`, the last instruction of the block
    * that ran, all but its time. What the block found clean or left so is
    * not written again; a store has left its own mark. */
   void cost_state_after(const bjit_insn &last)
   {
      const uint32_t word = CPU_TIME_PIPE_WORD(last.model.gpr_load, last.model.fpr_load, last.model.fpu_result,
            last.cost_flags & BJIT_COST_LIKELY ? CPU_TIME_PIPE_LIKELY : 0);
      if (!(last.cost_flags & BJIT_COST_MARK)
            && (word != CPU_TIME_PIPE_CLEAN || (last.cost_flags & BJIT_COST_FLAGS_DIRTY)))
         a.mov(cost32(offsetof(struct cpu_time_state, pipe)), (int32_t)word);
      a.mov(cost32(offsetof(struct cpu_time_state, pipe) + offsetof(cpu_time_pipe, pc)), (int32_t)last.addr);
      a.mov(cost32(offsetof(struct cpu_time_state, fetch) + offsetof(cpu_time_fetch, line)), (int32_t)(last.addr >> 5));
      a.mov(cost32(offsetof(struct cpu_time_state, fetch) + offsetof(cpu_time_fetch, valid)), 0x00010001);
      a.add(x86::qword_ptr(x86::rbx, be.cost_instructions), last.index + 1);
   }

   /* The same with its time: everything as the interpreter would have it. */
   void cost_leave(const bjit_insn &last)
   {
      cost_state_after(last);
      a.add(cost64(offsetof(struct cpu_time_state, now)), (int32_t)(last.cost_before + last.cost));
   }

   /* cost_state_after, the block's cycles, and cpu_time_fold(). Leaves Count
    * in eax. `folded` is even, so what is left of `now` is its low bit. */
   void cost_fold(const bjit_insn &last)
   {
      const x86::Gp rax = x86::rax, rdx = x86::rdx;
      cost_state_after(last);
      a.mov(rdx, cost64(offsetof(struct cpu_time_state, now)));
      a.add(rdx, (int32_t)(last.cost_before + last.cost));
      a.mov(cost64(offsetof(struct cpu_time_state, now)), rdx);
      a.mov(rax, rdx);
      a.and_(rdx, -2);
      a.sub(rax, cost64(offsetof(struct cpu_time_state, folded)));
      a.mov(cost64(offsetof(struct cpu_time_state, folded)), rdx);
      a.shr(rax, 1);
      a.add(x86::eax, state32(be.count));
      a.mov(state32(be.count), x86::eax);
   }

   /* The interpreter's instruction at insn.addr. eax: nonzero to leave. */
   void interpreter_call(const bjit_insn &insn)
   {
      if (costed)
      {
         a.mov(kArgs[0], (uint64_t)(uintptr_t)&insn);
         call((const void *)be.env.cost_step);
         pc_known = false;
         forget_cache();
         return;
      }
      set_pc(insn.addr);
      a.mov(kArg0, insn.addr + 4);
      call(insn.may_store ? (const void *)be.env.step_store : (const void *)be.env.step);
      pc_known = false;
      forget_cache();
   }

   /* An instruction that is neither a branch nor the interpreter's. In a
    * delay slot, one that gives up continues at `slot_join` once the
    * interpreter has run it. */
   void plain(const bjit_insn &insn, bool in_slot, const Label &slot_join)
   {
      if (BJIT_IS_FPU_MOVE(insn.kind))
         fpu_move(insn, in_slot, slot_join);
      else if (BJIT_IS_FPU_ARITH(insn.kind))
         fpu_arith(insn, in_slot, slot_join);
      else if (BJIT_IS_FPU_CALL(insn.kind))
         fpu_call(insn, in_slot, slot_join);
      else if (BJIT_IS_LOAD(insn.kind) || BJIT_IS_STORE(insn.kind))
         memory(insn, in_slot, slot_join);
      else if (BJIT_IS_TRAPPING(insn.kind))
         trapping(insn, in_slot, slot_join);
      else if (BJIT_IS_MULDIV(insn.kind))
         muldiv(insn, in_slot, slot_join);
      else if (BJIT_IS_TRAP(insn.kind))
         trap(insn, in_slot, slot_join);
      else if (BJIT_IS_COP0(insn.kind))
         cop0(insn, in_slot, slot_join);
      else
         alu(insn);
   }

   SlowPath begin_slow_path(const bjit_insn &insn, bool in_slot, const Label &slot_join)
   {
      SlowPath slow;
      slow.insn = &insn;
      slow.entry = a.new_label();
      slow.resume = in_slot ? slot_join : a.new_label();
      slow.in_slot = in_slot;
      slow.pc_is_current = pc_known && pc_value == insn.addr;
      return slow;
   }

   void end_slow_path(SlowPath slow)
   {
      if (!slow.in_slot)
      {
         a.bind(slow.resume);
         pc_known = false;   /* the two paths leave PC different */
      }
      slow.resume_map = cache;
      slow_paths.push_back(slow);
   }

   /* ADD, SUB, ADDI and their 64-bit forms: the host's overflow flag is the
    * interpreter's overflow test, and on overflow the interpreter's
    * instruction raises the exception. The trap does not depend on the
    * result register, so r0 as the result only drops the write. */
   void trapping(const bjit_insn &insn, bool in_slot, const Label &slot_join)
   {
      const uint32_t op = insn.op;
      const unsigned rs = rs_of(op), rt = rt_of(op);
      const bool wide = insn.kind == BJ_DADD || insn.kind == BJ_DSUB || insn.kind == BJ_DADDI;
      const bool immediate = insn.kind == BJ_ADDI || insn.kind == BJ_DADDI;
      const bool subtract = insn.kind == BJ_SUB || insn.kind == BJ_DSUB;
      const unsigned result = immediate ? rt : rd_of(op);
      const x86::Gp value = wide ? x86::rax : x86::eax;
      const SlowPath slow = begin_slow_path(insn, in_slot, slot_join);

      load(value, rs);
      if (immediate)
         a.add(value, simm_of(op));
      else if (!rt)
         a.add(value, 0);   /* cannot overflow; sets the flag the test reads */
      else if (subtract)
         a.sub(value, wide ? src(rt) : src32(rt));
      else
         a.add(value, wide ? src(rt) : src32(rt));
      a.jo(slow.entry);
      if (result)
      {
         if (!wide)
            a.movsxd(x86::rax, x86::eax);
         commit(result, x86::rax);
      }
      end_slow_path(slow);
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
               if (insn.kind == BJ_ADDU) a.add(eax, src32(rt));
               else                      a.sub(eax, src32(rt));
            }
            a.movsxd(rax, eax);
            commit(rd, rax);
            return;
         case BJ_AND: case BJ_OR: case BJ_XOR: case BJ_NOR:
            load(rax, rs);
            if (insn.kind == BJ_AND)
            {
               if (rt) a.and_(rax, src(rt));
               else    a.xor_(eax, eax);
            }
            else if (rt)
            {
               if (insn.kind == BJ_XOR) a.xor_(rax, src(rt));
               else                     a.or_(rax, src(rt));
            }
            if (insn.kind == BJ_NOR)
               a.not_(rax);
            commit(rd, rax);
            return;
         case BJ_SLT: case BJ_SLTU:
            load(rax, rs);
            if (rt) a.cmp(rax, src(rt));
            else    a.cmp(rax, 0);
            if (insn.kind == BJ_SLT) a.setl(x86::al);
            else                     a.setb(x86::al);
            a.movzx(eax, x86::al);
            commit(rd, rax);
            return;
         case BJ_DADDU: case BJ_DSUBU:
            load(rax, rs);
            if (rt)
            {
               if (insn.kind == BJ_DADDU) a.add(rax, src(rt));
               else                       a.sub(rax, src(rt));
            }
            commit(rd, rax);
            return;

         case BJ_ADDIU:
            load(eax, rs);
            if (simm_of(op))
               a.add(eax, simm_of(op));
            a.movsxd(rax, eax);
            commit(rt, rax);
            return;
         case BJ_SLTI: case BJ_SLTIU:
            /* SLTIU compares with the sign-extended immediate, unsigned. */
            load(rax, rs);
            a.cmp(rax, simm_of(op));
            if (insn.kind == BJ_SLTI) a.setl(x86::al);
            else                      a.setb(x86::al);
            a.movzx(eax, x86::al);
            commit(rt, rax);
            return;
         case BJ_ANDI:
            load(eax, rs);
            a.and_(eax, uimm_of(op));
            commit(rt, rax);
            return;
         case BJ_ORI: case BJ_XORI:
            load(rax, rs);
            if (uimm_of(op))
            {
               if (insn.kind == BJ_ORI) a.or_(rax, uimm_of(op));
               else                     a.xor_(rax, uimm_of(op));
            }
            commit(rt, rax);
            return;
         case BJ_LUI:
            commit(rt, (int32_t)(uimm_of(op) << 16));
            return;
         case BJ_DADDIU:
            load(rax, rs);
            if (simm_of(op))
               a.add(rax, simm_of(op));
            commit(rt, rax);
            return;

         case BJ_SLL: case BJ_SRL:
            load(eax, rt);
            if (sa)
            {
               if (insn.kind == BJ_SLL) a.shl(eax, sa);
               else                     a.shr(eax, sa);
            }
            a.movsxd(rax, eax);
            commit(rd, rax);
            return;
         case BJ_SRA:
            /* The VR4300 shifts all 64 bits and keeps the low word. */
            load(rax, rt);
            if (sa)
               a.sar(rax, sa);
            a.movsxd(rax, eax);
            commit(rd, rax);
            return;
         case BJ_SLLV: case BJ_SRLV:
            load(ecx, rs);
            load(eax, rt);
            if (insn.kind == BJ_SLLV) a.shl(eax, x86::cl);   /* a 32-bit shift uses cl & 31 */
            else                      a.shr(eax, x86::cl);
            a.movsxd(rax, eax);
            commit(rd, rax);
            return;
         case BJ_SRAV:
            load(ecx, rs);
            a.and_(ecx, 31);
            load(rax, rt);
            a.sar(rax, x86::cl);
            a.movsxd(rax, eax);
            commit(rd, rax);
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
            commit(rd, rax);
            return;
         }
         case BJ_DSLLV: case BJ_DSRLV: case BJ_DSRAV:
            load(ecx, rs);
            load(rax, rt);
            if (insn.kind == BJ_DSLLV)      a.shl(rax, x86::cl);   /* a 64-bit shift uses cl & 63 */
            else if (insn.kind == BJ_DSRLV) a.shr(rax, x86::cl);
            else                            a.sar(rax, x86::cl);
            commit(rd, rax);
            return;

         case BJ_MFHI: case BJ_MFLO:
            a.mov(rax, x86::qword_ptr(x86::rbx, insn.kind == BJ_MFHI ? be.hi : be.lo));
            commit(rd, rax);
            return;
         case BJ_MTHI: case BJ_MTLO:
            load(rax, rs);
            a.mov(x86::qword_ptr(x86::rbx, insn.kind == BJ_MTHI ? be.hi : be.lo), rax);
            return;
         default:
            return;
      }
   }

   /* Every COP1 instruction starts with check_cop1_unusable(): with
    * Status.CU1 clear it raises. The test has no side effect, so the slow
    * path is the whole instruction. */
   void cu1_guard(const SlowPath &slow)
   {
      a.test(x86::dword_ptr(x86::rbx, be.cp0_status), 0x20000000);   /* CP0_STATUS_CU1 */
      a.jz(slow.entry);
   }

   /* A latency that depends on the operands. The instruction's own call
    * follows, so the register cache is about to go anyway. */
   void cost_fpu(const bjit_insn &insn)
   {
      if (!costed || !(insn.cost_flags & BJIT_COST_FPU))
         return;
      a.mov(kArgs[0].r32(), insn.op);
      call((const void *)be.env.cost_fpu);
   }

   /* The pointer for FPU register `index` in one of the view tables. */
   void fpr_pointer(const x86::Gp &dst, int32_t table, unsigned index)
   {
      a.mov(dst, x86::qword_ptr(x86::rbx, table + (int32_t)index * 8));
   }

   /* MFC1, DMFC1, MTC1, DMTC1, MOV.S, MOV.D (mips_instructions.def). The
    * 32-bit transfers go through the 32-bit view and touch nothing else of
    * the register; MFC1 sign-extends; into r0 only the CU1 test remains.
    * MOV.S is MOV.D: all 64 bits of fs's 64-bit view to fd itself. */
   void fpu_move(const bjit_insn &insn, bool in_slot, const Label &slot_join)
   {
      const uint32_t op = insn.op;
      const unsigned rt = rt_of(op), fs = rd_of(op), fd = sa_of(op);
      const SlowPath slow = begin_slow_path(insn, in_slot, slot_join);
      cu1_guard(slow);
      switch (insn.kind)
      {
         case BJ_MFC1:
            if (rt)
            {
               fpr_pointer(x86::rax, be.fpr_simple, fs);
               a.movsxd(x86::rax, x86::dword_ptr(x86::rax));
               commit(rt, x86::rax);
            }
            break;
         case BJ_DMFC1:
            if (rt)
            {
               fpr_pointer(x86::rax, be.fpr_double, fs);
               a.mov(x86::rax, x86::qword_ptr(x86::rax));
               commit(rt, x86::rax);
            }
            break;
         case BJ_MTC1:
            load(x86::edx, rt);
            fpr_pointer(x86::rax, be.fpr_simple, fs);
            a.mov(x86::dword_ptr(x86::rax), x86::edx);
            break;
         case BJ_DMTC1:
            load(x86::rdx, rt);
            fpr_pointer(x86::rax, be.fpr_double, fs);
            a.mov(x86::qword_ptr(x86::rax), x86::rdx);
            break;
         default:   /* BJ_MOV_S, BJ_MOV_D */
            fpr_pointer(x86::rax, be.fpr_double, fs);
            a.mov(x86::rdx, x86::qword_ptr(x86::rax));
            fpr_pointer(x86::rax, be.fpr_full, fd);
            a.mov(x86::qword_ptr(x86::rax), x86::rdx);
            break;
      }
      end_slow_path(slow);
   }

   /* A COP1 operation that took its exception after the shared function
    * ran (and changed FCR31): out of line, set PC as the interpreter has it
    * and run COP1_EXCEPTION. Then the block leaves, or, in a delay slot,
    * the branch ends through the C tail, as for a slot that raised. */
   struct Cop1Failure
   {
      const bjit_insn *insn;
      Label entry, slot_join;
      bool in_slot;
   };
   std::vector<Cop1Failure> cop1_failures;

   /* A BC1 branch with Status.CU1 clear: the interpreter's instruction,
    * which takes the coprocessor-unusable exception, and then leave. */
   struct Cop1Branch
   {
      const bjit_insn *insn;
      Label entry;
   };
   std::vector<Cop1Branch> cop1_branches;

   void cop1_branch(const Cop1Branch &branch)
   {
      a.bind(branch.entry);
      if (costed)
      {
         a.mov(kArgs[0], (uint64_t)(uintptr_t)branch.insn);
         call((const void *)be.env.cost_step);
         a.jmp(leave);
         return;
      }
      a.mov(pc(), branch.insn->addr);
      a.mov(kArg0, 1);   /* no PC matches: the step always reports a leave */
      call((const void *)be.env.slow_step);
      a.jmp(leave);
   }

   /* The exception itself, with the model's state after the instruction. */
   void cop1_exception(const Cop1Failure &failure)
   {
      if (costed)
         a.mov(kArgs[0], (uint64_t)(uintptr_t)failure.insn);
      call(costed ? (const void *)be.env.cost_cop1_exception : (const void *)be.env.cop1_exception);
   }

   void cop1_failure(const Cop1Failure &failure)
   {
      a.bind(failure.entry);
      a.mov(pc(), failure.insn->addr);
      if (failure.in_slot)
      {
         a.mov(state32(be.delay_slot), 1);
         cop1_exception(failure);
         a.jmp(failure.slot_join);
      }
      else
      {
         cop1_exception(failure);
         a.jmp(leave);
      }
   }

   /* After a call that returned zero in eax for a floating-point
    * exception: go to the out-of-line failure path. */
   void cop1_failure_test(const bjit_insn &insn, bool in_slot, const Label &slot_join)
   {
      Cop1Failure failure;
      failure.insn = &insn;
      failure.entry = a.new_label();
      failure.slot_join = slot_join;
      failure.in_slot = in_slot;
      cop1_failures.push_back(failure);
      a.test(x86::eax, x86::eax);
      a.jz(failure.entry);
   }

   /* The conversions and compares: the CU1 test, then the instruction in
    * one C call (bjit_env.fpu_convert, fpu_compare), which reads its
    * operands and writes fd or FCR31 as the interpreter's does. */
   void fpu_call(const bjit_insn &insn, bool in_slot, const Label &slot_join)
   {
      const SlowPath slow = begin_slow_path(insn, in_slot, slot_join);
      cu1_guard(slow);
      cost_fpu(insn);
      a.mov(kArgs[0].r32(), insn.op);
      call(insn.kind == BJ_FCONVERT ? (const void *)be.env.fpu_convert : (const void *)be.env.fpu_compare);
      forget_cache();
      cop1_failure_test(insn, in_slot, slot_join);
      end_slow_path(slow);
   }

   /* ADD SUB MUL DIV SQRT ABS NEG in S or D (mips_instructions.def, ADD_S
    * and the like). Only the CU1 test, which comes first and changes
    * nothing, goes to the slow path. */
   void fpu_arith(const bjit_insn &insn, bool in_slot, const Label &slot_join)
   {
      const SlowPath slow = begin_slow_path(insn, in_slot, slot_join);
      cu1_guard(slow);
      if (insn.kind == BJ_FARITH_S && (insn.op & 0x3F) < 3)
         fpu_ordinary(insn, in_slot, slot_join);
      else
         fpu_arith_call(insn, in_slot, slot_join);
      end_slow_path(slow);
   }

   /* The operands through their views (fs: the fs view for S, the 64-bit
    * view for D; ft: the register itself, its low word for S; 0 for the
    * one-operand forms), a direct call to fpu_arith_s or fpu_arith_d, then
    * fd, only on success: 64 bits for D, and for S the low word with the
    * upper word cleared. The function decides every special case and updates
    * FCR31. */
   void fpu_arith_call(const bjit_insn &insn, bool in_slot, const Label &slot_join)
   {
      static_assert(sizeof(void *) == 8, "64-bit host");
      const uint32_t op = insn.op;
      const unsigned fs = rd_of(op), ft = rt_of(op), fd = sa_of(op), function = op & 0x3F;
      const bool single = insn.kind == BJ_FARITH_S;
      cost_fpu(insn);

      fpr_pointer(x86::rax, single ? be.fpr_fs_simple : be.fpr_double, fs);
      if (single) a.mov(kArgs[1].r32(), x86::dword_ptr(x86::rax));
      else        a.mov(kArgs[1], x86::qword_ptr(x86::rax));
      if (function < 4)
      {
         fpr_pointer(x86::rax, be.fpr_full, ft);
         if (single) a.mov(kArgs[2].r32(), x86::dword_ptr(x86::rax));   /* the low word: little-endian */
         else        a.mov(kArgs[2], x86::qword_ptr(x86::rax));
      }
      else
         a.xor_(kArgs[2].r32(), kArgs[2].r32());
      /* enum fpu_arith follows the function code, but NEG (7) is 6. */
      a.mov(kArgs[0].r32(), function == 7 ? 6u : function);
      a.lea(kArgs[3], x86::ptr(x86::rbx, be.fpu_result));
      call(single ? (const void *)be.env.fpu_arith_s : (const void *)be.env.fpu_arith_d);
      forget_cache();   /* the call clobbered the cache registers */
      cop1_failure_test(insn, in_slot, slot_join);
      if (single) a.mov(x86::eax, x86::dword_ptr(x86::rbx, be.fpu_result));   /* upper word 0 */
      else        a.mov(x86::rax, x86::qword_ptr(x86::rbx, be.fpu_result));
      fpr_pointer(x86::rcx, be.fpr_full, fd);
      a.mov(x86::qword_ptr(x86::rcx), x86::rax);
   }

   /* An ADD.S, SUB.S or MUL.S that fpu_ordinary leaves to the call. */
   struct FpuCall
   {
      const bjit_insn *insn;
      Label entry, resume, slot_join;
      bool in_slot;
      CacheMap resume_map;
   };
   std::vector<FpuCall> fpu_calls;

   void fpu_call_cold(const FpuCall &cold)
   {
      a.bind(cold.entry);
      fpu_arith_call(*cold.insn, cold.in_slot, cold.slot_join);
      reload(cold.resume_map);
      a.jmp(cold.resume);
   }

   /* ADD.S, SUB.S and MUL.S as ordinary_arith_s in fpu_ops.c does them, which
    * has the reasons: both operands normal numbers, a normal result above the
    * smallest exponent, rounding to nearest. Everything else is the call's,
    * and so is an enabled inexact exception. In a costed block the operands
    * must also be ordinary to the cost model (cpu_time_charge_fpu), which
    * reads them through the 32-bit view: with FR clear an odd register is
    * another word there. Nothing is written before the last test. */
   void fpu_ordinary(const bjit_insn &insn, bool in_slot, const Label &slot_join)
   {
      const uint32_t op = insn.op, function = op & 0x3F;
      const unsigned fs = rd_of(op), ft = rt_of(op), fd = sa_of(op);
      const bool product = function == 2, charged = costed && (insn.cost_flags & BJIT_COST_FPU);
      const x86::Gp eax = x86::eax, ecx = x86::ecx, edx = x86::edx;
      const x86::Vec x = x86::xmm0, y = x86::xmm1, wide = x86::xmm2, back = x86::xmm3, other = x86::xmm4;
      FpuCall cold;
      cold.insn = &insn;
      cold.entry = a.new_label();
      cold.resume = a.new_label();
      cold.slot_join = slot_join;
      cold.in_slot = in_slot;

      a.test(state32(be.fcr31), 0x83);   /* a rounding mode, or inexact enabled */
      a.jnz(cold.entry);
      a.stmxcsr(state32(be.fpu_result));
      a.test(x86::byte_ptr(x86::rbx, be.fpu_result + 1), 0x60);   /* the host's rounding mode */
      a.jnz(cold.entry);
      fpr_pointer(x86::rax, be.fpr_fs_simple, fs);
      if (charged && (fs & 1))
      {
         a.cmp(x86::rax, x86::qword_ptr(x86::rbx, be.fpr_simple + (int32_t)fs * 8));
         a.jne(cold.entry);
      }
      a.mov(ecx, x86::dword_ptr(x86::rax));
      fpr_pointer(x86::rax, be.fpr_full, ft);
      if (charged && (ft & 1))
      {
         a.cmp(x86::rax, x86::qword_ptr(x86::rbx, be.fpr_simple + (int32_t)ft * 8));
         a.jne(cold.entry);
      }
      a.mov(edx, x86::dword_ptr(x86::rax));
      for (const x86::Gp &bits : { x86::rcx, x86::rdx })
      {
         /* One more in the exponent leaves 0 or 1 of a zero, a subnormal, an
          * infinity or a NaN. */
         a.lea(eax, x86::ptr(bits, 0x00800000));
         a.test(eax, 0x7F000000);
         a.jz(cold.entry);
         if (charged && product)
         {
            a.test(bits.r32(), 0x007FFFFF);
            a.jz(cold.entry);
         }
      }

      a.movd(x, ecx);
      a.movd(y, edx);
      a.cvtss2sd(x, x);
      a.cvtss2sd(y, y);
      a.movapd(wide, x);
      if (product)            a.mulsd(wide, y);
      else if (function == 1) a.subsd(wide, y);
      else                    a.addsd(wide, y);
      a.movapd(back, wide);
      a.cvtsd2ss(back, back);
      a.movd(eax, back);
      a.mov(ecx, eax);
      a.shr(ecx, 23);
      a.movzx(ecx, x86::cl);
      a.sub(ecx, 2);
      a.cmp(ecx, 0xFE - 2);
      a.ja(cold.entry);

      /* All ones in `back` if the result is inexact. */
      a.cvtss2sd(back, back);
      if (product)
         a.cmpsd(back, wide, 4);
      else
      {
         if (function == 1)   /* r = x - y: x - r = y and r + y = x */
         {
            a.movapd(other, x);
            a.subsd(other, back);
            a.addsd(back, y);
         }
         else                 /* r = x + y: r - x = y and r - y = x */
         {
            a.movapd(other, back);
            a.subsd(other, x);
            a.subsd(back, y);
         }
         a.cmpsd(other, y, 4);
         a.cmpsd(back, x, 4);
         a.orpd(back, other);
      }
      a.movd(ecx, back);
      a.and_(ecx, 0x1004);   /* FCR31's inexact cause and flag */
      a.mov(edx, state32(be.fcr31));
      a.and_(edx, ~0x3F000);
      a.or_(edx, ecx);
      a.mov(state32(be.fcr31), edx);
      if (charged)
         a.add(cost64(offsetof(struct cpu_time_state, now)), (int32_t)insn.fpu_cost);
      fpr_pointer(x86::rcx, be.fpr_full, fd);
      a.mov(x86::qword_ptr(x86::rcx), x86::rax);   /* upper word 0 */
      a.bind(cold.resume);
      cold.resume_map = cache;
      fpu_calls.push_back(cold);
   }

   /* BJ_MFC0: kernel mode is told by Status.KSU alone; with EXL or ERL set
    * over another mode the interpreter's instruction finds it out. BJ_CACHE:
    * data_address_error() for a word. */
   void cop0(const bjit_insn &insn, bool in_slot, const Label &slot_join)
   {
      const uint32_t op = insn.op;
      const SlowPath slow = begin_slow_path(insn, in_slot, slot_join);

      if (insn.kind == BJ_MFC0)
      {
         a.test(state32(be.cp0_status), 0x18);   /* CP0_STATUS_MODE_MASK */
         a.jnz(slow.entry);
         if (rt_of(op))
         {
            a.movsxd(x86::rax, state32(be.cp0_regs + 4 * (int32_t)rd_of(op)));
            commit(rt_of(op), x86::rax);
         }
      }
      else
      {
         load(x86::rax, rs_of(op));
         a.add(x86::rax, simm_of(op));
         a.test(x86::eax, 3);
         a.jnz(slow.entry);
         a.movsxd(x86::rdx, x86::eax);
         a.cmp(x86::rdx, x86::rax);
         a.jne(slow.entry);
         if (CACHE_OP_DROPS_DATA(rt_of(op)))
            a.mov(state32(be.cached_load), 0);
      }
      end_slow_path(slow);
   }

   /* TGE ... TNEI (DECLARE_TRAP): a 64-bit compare of rs with rt or with
    * the sign-extended immediate, unsigned for the U forms. A taken trap is
    * raised by the interpreter's instruction; an untaken one does nothing. */
   void trap(const bjit_insn &insn, bool in_slot, const Label &slot_join)
   {
      static const x86::CondCode taken[6] = {
         x86::CondCode::kSignedGE, x86::CondCode::kUnsignedGE, x86::CondCode::kSignedLT,
         x86::CondCode::kUnsignedLT, x86::CondCode::kEqual, x86::CondCode::kNotEqual
      };
      const uint32_t op = insn.op;
      const bool immediate = insn.kind >= BJ_TGEI;
      const unsigned rt = rt_of(op);
      const SlowPath slow = begin_slow_path(insn, in_slot, slot_join);

      load(x86::rax, rs_of(op));
      if (immediate)  a.cmp(x86::rax, simm_of(op));
      else if (rt)    a.cmp(x86::rax, src(rt));
      else            a.cmp(x86::rax, 0);
      a.j(taken[insn.kind - (immediate ? BJ_TGEI : BJ_TGE)], slow.entry);
      end_slow_path(slow);
   }

   /* Multiply and divide, as mips_instructions.def computes them. None can
    * raise. The host division faults on a zero divisor and on the minimum
    * value divided by -1, so the divisor is tested first, in the
    * interpreter's order, and those cases never reach it.
    *   MULT   all 64 bits of rs times rt sign-extended from bit 34; HI and LO
    *          are the sign-extended words of the low 64 bits of the product
    *   MULTU  the low words, unsigned; both halves sign-extended
    *   DIV    a divisor that is no sign-extended word goes to the
    *          interpreter; otherwise the low words; -1: LO = -rs, HI = 0;
    *          0: LO = rs < 0 ? 1 : -1, HI = rs; otherwise the truncated quotient and remainder
    *   DIVU   the low words, unsigned; 0: LO = -1, HI = rs; the results are
    *          sign-extended
    *   DDIV, DDIVU  the same on 64 bits
    *   DMULT, DMULTU  the full 128-bit product, HI the upper half */
   void muldiv(const bjit_insn &insn, bool in_slot, const Label &slot_join)
   {
      const uint32_t op = insn.op;
      const unsigned rs = rs_of(op), rt = rt_of(op);
      const x86::Gp rax = x86::rax, eax = x86::eax, rcx = x86::rcx, ecx = x86::ecx,
                    rdx = x86::rdx, edx = x86::edx;
      const x86::Mem mhi = x86::qword_ptr(x86::rbx, be.hi), mlo = x86::qword_ptr(x86::rbx, be.lo);
      const Label done = a.new_label();
      const SlowPath slow = begin_slow_path(insn, in_slot, slot_join);

      switch (insn.kind)
      {
         case BJ_MULT: case BJ_MULTU:
            if (insn.kind == BJ_MULT)
            {
               load(rax, rt);
               a.shl(rax, 29);
               a.sar(rax, 29);
               load(rcx, rs);
            }
            else
            {
               load(eax, rt);   /* 32-bit loads zero-extend */
               load(ecx, rs);
            }
            a.imul(rax, rcx);   /* the low 64 bits */
            a.mov(rdx, rax);
            a.sar(rdx, 32);
            a.movsxd(rax, eax);
            break;
         case BJ_DMULT: case BJ_DMULTU:
            load(rax, rs);
            load(rcx, rt);
            if (insn.kind == BJ_DMULT) a.imul(rdx, rax, rcx);
            else                       a.mul(rdx, rax, rcx);
            break;
         case BJ_DIV: case BJ_DIVU:
         {
            const Label quotient = a.new_label();
            load(eax, rs);
            if (insn.kind == BJ_DIV)
            {
               load(rcx, rt);
               a.movsxd(rdx, ecx);
               a.cmp(rdx, rcx);
               a.jne(slow.entry);
            }
            else
               load(ecx, rt);
            if (insn.kind == BJ_DIV)
            {
               const Label not_minus_one = a.new_label();
               a.cmp(ecx, -1);
               a.jne(not_minus_one);
               a.neg(eax);
               a.movsxd(rax, eax);
               a.xor_(edx, edx);
               a.jmp(done);
               a.bind(not_minus_one);
            }
            a.test(ecx, ecx);
            a.jnz(quotient);
            a.movsxd(rdx, eax);
            if (insn.kind == BJ_DIV)
            {
               a.sar(eax, 31);   /* -1 if rs < 0, else 0 */
               a.not_(eax);
               a.or_(eax, 1);
               a.movsxd(rax, eax);
            }
            else
               a.mov(rax, -1);
            a.jmp(done);
            a.bind(quotient);
            if (insn.kind == BJ_DIV)
            {
               a.cdq(edx, eax);
               a.idiv(edx, eax, ecx);
            }
            else
            {
               a.xor_(edx, edx);
               a.div(edx, eax, ecx);
            }
            a.movsxd(rax, eax);
            a.movsxd(rdx, edx);
            break;
         }
         case BJ_DDIV: case BJ_DDIVU:
         {
            const Label quotient = a.new_label();
            load(rax, rs);
            load(rcx, rt);
            if (insn.kind == BJ_DDIV)
            {
               const Label not_minus_one = a.new_label();
               a.cmp(rcx, -1);
               a.jne(not_minus_one);
               a.neg(rax);
               a.xor_(edx, edx);
               a.jmp(done);
               a.bind(not_minus_one);
            }
            a.test(rcx, rcx);
            a.jnz(quotient);
            a.mov(rdx, rax);
            if (insn.kind == BJ_DDIV)
            {
               a.sar(rax, 63);
               a.not_(rax);
               a.or_(rax, 1);
            }
            else
               a.mov(rax, -1);
            a.jmp(done);
            a.bind(quotient);
            if (insn.kind == BJ_DDIV)
            {
               a.cqo(rdx, rax);
               a.idiv(rdx, rax, rcx);
            }
            else
            {
               a.xor_(edx, edx);
               a.div(rdx, rax, rcx);
            }
            break;
         }
         default:
            return;
      }
      a.bind(done);
      a.mov(mhi, rdx);
      a.mov(mlo, rax);
      if (insn.kind == BJ_DIV)
         end_slow_path(slow);
   }

   /* A load or store. The inline path is taken when the interpreter's
    * instruction would do exactly this: the address is a sign-extended
    * 32-bit value, aligned for the access, and the handler for its 64 KiB
    * region is the plain RDRAM one, or the RDRAM guard's wrapper of it for a
    * page that needs no check (guard_check). (The table is consulted, not assumed:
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
      SlowPath slow = begin_slow_path(insn, in_slot, slot_join);

      switch (insn.kind)
      {
         case BJ_LB: case BJ_LBU: case BJ_SB: size = 0; break;
         case BJ_LH: case BJ_LHU: case BJ_SH: size = 1; break;
         case BJ_LD: case BJ_SD: case BJ_LDC1: case BJ_SDC1:
         case BJ_LDL: case BJ_LDR: case BJ_SDL: case BJ_SDR: size = 3; break;
         default: size = 2; break;
      }
      /* The partial forms take any address (data_address_error with mask 0)
       * and access the aligned word or doubleword that holds it. */
      const bool unaligned = BJIT_IS_UNALIGNED(insn.kind);
      slow.memory = true;
      slow.store = store;
      slow.size = size;
      slow.guarded = a.new_label();
      slow.access = a.new_label();
      if (BJIT_IS_COP1(insn.kind))
         cu1_guard(slow);

      load(rax, rs);
      if (simm_of(op))
         a.add(rax, simm_of(op));
      a.movsxd(rcx, eax);
      a.cmp(rcx, rax);
      a.jne(slow.entry);
      if (size && !unaligned)
      {
         a.test(x86::al, (1 << size) - 1);
         a.jnz(slow.entry);
      }
      a.mov(ecx, eax);
      a.shr(ecx, 16);
      if (costed)
      {
         /* The checks first: from cost_access on the instruction is paid
          * for, and nothing after it may give up. */
         MappedAccess access = { &insn, Label(), a.new_label(), slow.entry, slow.access, store, unaligned, size };
         if (*be.env.inline_mapped)
         {
            access.entry = a.new_label();
            mapped_accesses.push_back(access);
            slow.has_guarded = false;
         }
         rdram_handlers(store, unaligned, size, *be.env.inline_mapped ? access.entry : slow.guarded);
         a.bind(slow.access);
         if (store)
            code_page_test(slow.entry);
         cost_access(insn, store, access.resume);
         a.bind(access.resume);
      }
      else if (!*be.env.inline_mapped)
         rdram_handlers(store, unaligned, size, slow.guarded);
      else
      {
         Label mapped = a.new_label(), join = a.new_label();
         rdram_handlers(store, unaligned, size, mapped);
         a.jmp(join);
         a.bind(mapped);
         translate(store, unaligned, size, slow.entry, slow.guarded, slow.guarded);
         a.bind(join);
      }
      if (!costed)
         a.bind(slow.access);
      a.and_(eax, 0x7FFFFF);

      if (store && !costed)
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
         case BJ_LWL: case BJ_LWR: case BJ_LDL: case BJ_LDR:
            if (rt)
               partial_load(insn.kind, rt);
            break;
         /* The FPU forms write through the register views: LWC1 32 bits
          * and nothing else, LDC1 64. */
         case BJ_LWC1:
            a.mov(eax, x86::dword_ptr(x86::r15, rax));
            fpr_pointer(rcx, be.fpr_simple, rt);
            a.mov(x86::dword_ptr(rcx), eax);
            break;
         case BJ_LDC1:
            a.mov(edx, x86::dword_ptr(x86::r15, rax, 0, 4));
            a.mov(eax, x86::dword_ptr(x86::r15, rax));
            a.shl(rax, 32);
            a.or_(rax, rdx);
            fpr_pointer(rcx, be.fpr_double, rt);
            a.mov(x86::qword_ptr(rcx), rax);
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
         case BJ_SWL: case BJ_SWR: case BJ_SDL: case BJ_SDR:
            partial_store(insn.kind, rt);
            break;
         case BJ_SWC1:
            fpr_pointer(rdx, be.fpr_simple, rt);
            a.mov(edx, x86::dword_ptr(rdx));
            a.mov(x86::dword_ptr(x86::r15, rax), edx);
            break;
         case BJ_SDC1: case BJ_SD:
            if (insn.kind == BJ_SDC1)
            {
               fpr_pointer(rdx, be.fpr_double, rt);
               a.mov(rdx, x86::qword_ptr(rdx));
            }
            else
               load(rdx, rt);
            a.mov(x86::dword_ptr(x86::r15, rax, 0, 4), edx);
            a.shr(rdx, 32);
            a.mov(x86::dword_ptr(x86::r15, rax), edx);
            break;
         default:
            break;
      }
      if (!store && rt && !BJIT_IS_COP1(insn.kind))
         commit(rt, rax);
      end_slow_path(slow);
   }

   /* With ecx the page index (address >> 16): go to `otherwise` unless the
    * handlers the interpreter would call for this access are plain RDRAM.
    * A partial store reads the word first, so it needs both. A store
    * compares with the run-time gate (bjit_env.rdram_store_handler), which
    * is NULL while MI repeat mode is set: no table entry matches it, so
    * every store then takes the interpreter's instruction, whose handler
    * repeats an uncached one. No block depends on the mode. */
   void rdram_handlers(bool store, bool unaligned, unsigned size, const Label &otherwise)
   {
      const x86::Gp rcx = x86::rcx, rdx = x86::rdx;
      if (store)
         a.mov(rdx, x86::qword_ptr(x86::rbx, be.rdram_store_handler + (int32_t)(size * sizeof(void *))));
      else
         a.mov(rdx, (uint64_t)(uintptr_t)be.env.read_rdram[size]);
      a.cmp(x86::qword_ptr(x86::rbx, rcx, 3, store ? be.writemem[size] : be.readmem[size]), rdx);
      a.jne(otherwise);
      if (store && unaligned)
      {
         a.mov(rdx, (uint64_t)(uintptr_t)be.env.read_rdram[size]);
         a.cmp(x86::qword_ptr(x86::rbx, rcx, 3, be.readmem[size]), rdx);
         a.jne(otherwise);
      }
   }

   /* An access the interpreter sends through read_nomem / write_nomem
    * (eax the virtual address, ecx its page index): virtual_to_physical_
    * address, done inline only where it cannot fail or take its GoldenEye
    * path. Outside kseg0/kseg1 and the range 0x7F000000-0x7FFFFFFF, a
    * present entry of tlb_LUT_r (loads) or tlb_LUT_w (stores, also the
    * read of a partial store) gives the physical page; the access then
    * continues as the kseg0 one at that address would, if that page is
    * plain RDRAM. Everything else goes to `slow` with nothing changed, or, with
    * ecx the page index of the address in eax, to `guarded` for a bank that
    * is not mapped and to `mapped_guarded` for the page a mapping gave.
    * Leaves the physical address, kseg0 form, in eax. */
   void translate(bool store, bool unaligned, unsigned size, const Label &slow, const Label &guarded,
         const Label &mapped_guarded)
   {
      const x86::Gp eax = x86::eax, rcx = x86::rcx, ecx = x86::ecx, rdx = x86::rdx, edx = x86::edx;
      a.mov(rdx, (uint64_t)(uintptr_t)(store ? be.env.write_nomem[size] : be.env.read_nomem[size]));
      a.cmp(x86::qword_ptr(x86::rbx, rcx, 3, store ? be.writemem[size] : be.readmem[size]), rdx);
      a.jne(guarded);
      a.lea(ecx, x86::ptr(x86::rax, -0x7F000000));
      a.cmp(ecx, 0x41000000);   /* 0x7F000000 up to 0xBFFFFFFF */
      a.jb(slow);
      a.mov(ecx, eax);
      a.shr(ecx, 12);
      a.mov(edx, x86::dword_ptr(x86::rbx, rcx, 2, store ? be.tlb_lut_w : be.tlb_lut_r));
      a.test(edx, edx);
      a.jz(slow);
      a.and_(edx, -4096);   /* 0xFFFFF000 */
      a.and_(eax, 0xFFF);
      a.or_(eax, edx);
      a.mov(ecx, eax);
      a.shr(ecx, 16);
      rdram_handlers(store, unaligned, size, mapped_guarded);
   }

   /* LWL LWR LDL LDR (mips_instructions.def), with rax the RDRAM offset of
    * the address and k its low bits: the aligned word or doubleword merges
    * with rt, and the result is left in rax for the commit. LWL keeps the
    * low k bytes of rt's low word, puts the word above them and
    * sign-extends; LWR keeps bits 63..32 and the high 3 - k bytes, except
    * that k = 3 is a whole sign-extended word; LDL and LDR are the same in
    * 64 bits, and LDR with k = 7 is the whole doubleword. */
   void partial_load(int kind, unsigned rt)
   {
      const x86::Gp rax = x86::rax, eax = x86::eax, ecx = x86::ecx, rdx = x86::rdx, edx = x86::edx;
      const x86::Gp old = src(rt);   /* before any branch: the cache must agree at the join */
      const bool doubleword = kind == BJ_LDL || kind == BJ_LDR;
      const bool left = kind == BJ_LWL || kind == BJ_LDL;
      Label full, done;

      a.mov(ecx, eax);
      a.and_(ecx, doubleword ? 7 : 3);
      a.and_(eax, doubleword ? -8 : -4);
      if (kind == BJ_LWR)
      {
         full = a.new_label();
         done = a.new_label();
         a.cmp(ecx, 3);
         a.je(full);
      }
      if (!left)
         a.xor_(ecx, doubleword ? 7 : 3);   /* LWR, LDR: the shift is 3 - k or 7 - k bytes */
      a.shl(ecx, 3);
      if (doubleword)
      {
         a.mov(edx, x86::dword_ptr(x86::r15, rax, 0, 4));
         a.mov(eax, x86::dword_ptr(x86::r15, rax));
         a.shl(rax, 32);
         a.or_(rdx, rax);
      }
      else
         a.mov(edx, x86::dword_ptr(x86::r15, rax));

      switch (kind)
      {
         case BJ_LWL:
            a.shl(edx, x86::cl);
            a.mov(eax, 1);
            a.shl(eax, x86::cl);
            a.dec(eax);                       /* the low k bytes of rt */
            a.and_(eax, old.r32());
            a.or_(eax, edx);
            a.movsxd(rax, eax);
            break;
         case BJ_LWR:
            a.shr(edx, x86::cl);
            a.mov(eax, 0xFFFFFFFFu);
            a.shr(eax, x86::cl);
            a.not_(rax);                      /* bits 63..32 and the high 3 - k bytes */
            a.and_(rax, old);
            a.or_(rax, rdx);
            a.jmp(done);
            a.bind(full);
            a.movsxd(rax, x86::dword_ptr(x86::r15, rax));
            a.bind(done);
            break;
         case BJ_LDL:
            a.shl(rdx, x86::cl);
            a.mov(eax, 1);
            a.shl(rax, x86::cl);
            a.dec(rax);                       /* the low k bytes of rt */
            a.and_(rax, old);
            a.or_(rax, rdx);
            break;
         default:   /* BJ_LDR */
            a.shr(rdx, x86::cl);
            a.mov(rax, -1);
            a.shr(rax, x86::cl);
            a.not_(rax);                      /* the high 7 - k bytes; none for k = 7 */
            a.and_(rax, old);
            a.or_(rax, rdx);
            break;
      }
   }

   /* SWL SWR SDL SDR (mips_instructions.def), with rax the RDRAM offset
    * of the address and k its low bits: the aligned word or doubleword
    * keeps some of its bytes and takes the rest from rt. SWL keeps the high
    * k bytes and stores rt's low word shifted right by k bytes; SWR keeps
    * the low 3 - k bytes and stores rt shifted left by 3 - k bytes; SDL
    * and SDR are the same in 64 bits. The merge is done in memory, the
    * kept bytes first: nothing else reads RDRAM in between. */
   void partial_store(int kind, unsigned rt)
   {
      const x86::Gp eax = x86::eax, ecx = x86::ecx, rdx = x86::rdx, edx = x86::edx;
      const x86::Mem high = x86::dword_ptr(x86::r15, x86::rax), low = x86::dword_ptr(x86::r15, x86::rax, 0, 4);
      const bool doubleword = kind == BJ_SDL || kind == BJ_SDR;
      const bool left = kind == BJ_SWL || kind == BJ_SDL;

      a.mov(ecx, eax);
      a.and_(ecx, doubleword ? 7 : 3);
      a.and_(eax, doubleword ? -8 : -4);
      if (!left)
         a.xor_(ecx, doubleword ? 7 : 3);
      a.shl(ecx, 3);

      /* The mask of the bytes memory keeps: SWL, SDL above (size - k)
       * bytes, that is, not the all-ones shifted right by k bytes; SWR, SDR
       * below the shift. */
      if (left)
      {
         if (doubleword) a.mov(rdx, -1);
         else            a.mov(edx, 0xFFFFFFFFu);
         a.shr(doubleword ? rdx : edx, x86::cl);
         a.not_(doubleword ? rdx : edx);
      }
      else
      {
         a.mov(edx, 1);
         a.shl(doubleword ? rdx : edx, x86::cl);
         a.dec(doubleword ? rdx : edx);
      }
      if (doubleword)
      {
         a.and_(low, edx);
         a.shr(rdx, 32);
         a.and_(high, edx);
         load(rdx, rt);
         if (left) a.shr(rdx, x86::cl);
         else      a.shl(rdx, x86::cl);
         a.or_(low, edx);
         a.shr(rdx, 32);
         a.or_(high, edx);
      }
      else
      {
         a.and_(high, edx);
         load(edx, rt);
         if (left) a.shr(edx, x86::cl);
         else      a.shl(edx, x86::cl);
         a.or_(high, edx);
      }
   }

   /* The bank's handler (eax the address in kseg0 or kseg1 form, ecx its page
    * index) is not the plain one. If it is the RDRAM guard's wrapper of the
    * plain one and the page needs no check, the access goes on at `clean`;
    * otherwise this goes to `otherwise` or falls through. A store in MI repeat
    * mode always does: its gate is NULL (rdram_handlers). */
   void guard_check(bool store, unsigned size, const Label &clean, const Label &otherwise)
   {
      const x86::Gp eax = x86::eax, rcx = x86::rcx, ecx = x86::ecx, rdx = x86::rdx;
      a.mov(rdx, (uint64_t)(uintptr_t)(store ? be.env.write_guarded[size] : be.env.read_guarded[size]));
      a.cmp(x86::qword_ptr(x86::rbx, rcx, 3, store ? be.writemem[size] : be.readmem[size]), rdx);
      a.jne(otherwise);
      if (store)
      {
         a.cmp(x86::qword_ptr(x86::rbx, be.rdram_store_handler + (int32_t)(size * sizeof(void *))), 0);
         a.je(otherwise);
      }
      a.and_(ecx, 0x7F);
      a.mov(rdx, (uint64_t)(uintptr_t)be.env.guard_over_plain);
      a.cmp(x86::byte_ptr(rdx, rcx), 0);
      a.je(otherwise);
      a.mov(ecx, eax);
      a.shr(ecx, 12);
      a.and_(ecx, 0x7FF);
      a.mov(rdx, (uint64_t)(uintptr_t)be.env.guard_page);
      a.test(x86::byte_ptr(rdx, rcx), store ? be.env.guard_store_flags : be.env.guard_load_flags);
      a.jz(clean);
   }

   void slow_path(const SlowPath &slow)
   {
      const bjit_insn &insn = *slow.insn;
      if (slow.memory)
      {
         a.bind(slow.guarded);
         if (slow.has_guarded)
         {
            a.mov(x86::rdx, (uint64_t)(uintptr_t)be.guard_stubs[slow.store][slow.size]);
            a.call(x86::rdx);
            a.jc(slow.access);
         }
      }
      a.bind(slow.entry);
      if (costed)
      {
         a.mov(kArgs[0], (uint64_t)(uintptr_t)&insn);
         call(slow.in_slot ? (const void *)be.env.cost_slot : (const void *)be.env.cost_step);
         if (!slow.in_slot)
         {
            a.test(x86::eax, x86::eax);
            a.jnz(leave);
            reload(slow.resume_map);
         }
         a.jmp(slow.resume);
         return;
      }
      if (!slow.pc_is_current)
         a.mov(pc(), insn.addr);
      if (slow.in_slot)
      {
         a.mov(x86::dword_ptr(x86::rbx, be.delay_slot), 1);
         call(insn.may_store ? (const void *)be.env.slow_slot_store : (const void *)be.env.slow_slot);
      }
      else
      {
         a.mov(kArg0, insn.addr + 4);
         call(insn.may_store ? (const void *)be.env.slow_step_store : (const void *)be.env.slow_step);
         a.test(x86::eax, x86::eax);
         a.jnz(leave);
         /* The interpreter ran the instruction and the block goes on. */
         reload(slow.resume_map);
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
      const uint32_t after = slot.addr + 4;
      const bool conditional = insn.kind != BJ_J && insn.kind != BJ_JR;
      /* A likely branch runs its slot only when taken. */
      const Taken slot_taken = conditional && !insn.likely ? Taken::kByFlag : Taken::kYes;
      const x86::Gp rax = x86::rax;
      x86::CondCode condition = x86::CondCode::kEqual;
      Label skipped;

      switch (insn.kind)
      {
         case BJ_BEQ: case BJ_BNE:
            load(rax, rs);
            if (rt) a.cmp(rax, src(rt));
            else    a.test(rax, rax);
            condition = insn.kind == BJ_BEQ ? x86::CondCode::kEqual : x86::CondCode::kNotEqual;
            break;
         case BJ_BLEZ: case BJ_BGTZ: case BJ_BLTZ: case BJ_BGEZ:
            load(rax, rs);
            a.cmp(rax, 0);
            condition = insn.kind == BJ_BLEZ ? x86::CondCode::kSignedLE
                      : insn.kind == BJ_BGTZ ? x86::CondCode::kSignedGT
                      : insn.kind == BJ_BLTZ ? x86::CondCode::kSignedLT
                      :                        x86::CondCode::kSignedGE;
            break;
         case BJ_JR:
            load(x86::r13d, rs);
            break;
         case BJ_BC1F: case BJ_BC1T:
         {
            /* With CU1 clear the interpreter's branch raises before
             * anything else: it runs alone, and the block leaves. */
            Label unusable = a.new_label();
            a.test(state32(be.cp0_status), 0x20000000);   /* CP0_STATUS_CU1 */
            a.jz(unusable);
            cop1_branches.push_back({ &insn, unusable });
            a.test(state32(be.fcr31), 0x800000);          /* FCR31_CMP_BIT */
            condition = insn.kind == BJ_BC1T ? x86::CondCode::kNotZero : x86::CondCode::kZero;
            break;
         }
         default:   /* BJ_J */
            break;
      }
      if (insn.link)
         commit(insn.link, (int32_t)(insn.addr + 8));   /* the flags stay */
      if (conditional && insn.likely)
      {
         skipped = a.new_label();
         a.j(x86::negate_cond(condition), skipped);
      }
      else if (conditional)
      {
         a.set(condition, x86::r12b);
         a.movzx(x86::r12d, x86::r12b);
      }

      /* The slot's report to the cost model: on the path where the slot
       * runs, once the condition is out of the flags, and after the link
       * register is written, as the slot finds it. */
      charge(slot);
      cost_line(slot);

      if (slot.kind == BJ_INTERP)
      {
         if (costed)
         {
            a.mov(kArgs[0], (uint64_t)(uintptr_t)&slot);
            call((const void *)be.env.cost_slot);
         }
         else
         {
            set_pc(slot.addr);
            a.mov(state32(be.delay_slot), 1);
            call(slot.may_store ? (const void *)be.env.slot_store : (const void *)be.env.slot);
         }
         c_tail_call(insn, slot_taken);
      }
      else
      {
         CTail tail;
         tail.insn = &insn;
         tail.slot = &slot;
         tail.set_pc = a.new_label();
         tail.entry = a.new_label();
         tail.after = after;
         tail.taken = slot_taken;
         plain(slot, true, tail.entry);
         if (be.env.inline_tail && !reports)
         {
            inline_tail(insn, slot, after, slot_taken, tail.set_pc);
            c_tails.push_back(tail);
         }
         else
            c_tail(tail);
      }

      if (insn.likely)
      {
         /* Not taken: the slot is skipped. */
         a.bind(skipped);
         if (be.env.inline_tail && !reports)
            inline_tail(insn, insn, after, Taken::kNo, Label());
         else
         {
            a.mov(pc(), after);
            c_tail_call(insn, Taken::kNo);
         }
      }
      pc_known = false;
   }

   void c_tail(const CTail &tail)
   {
      a.bind(tail.set_pc);
      if (costed)
         cost_leave(*tail.slot);
      a.mov(pc(), tail.after);
      a.bind(tail.entry);
      c_tail_call(*tail.insn, tail.taken);
   }

   void c_tail_call(const bjit_insn &insn, Taken taken)
   {
      if (taken == Taken::kByFlag) a.mov(kArg0, x86::r12d);
      else                         a.mov(kArg0, taken == Taken::kYes ? 1 : 0);
      if (insn.kind == BJ_JR) a.mov(kArg1, x86::r13d);
      else                    a.mov(kArg1, insn.target);
      call((const void *)be.env.branch_tail);
      a.jmp(x86::r14);
   }

   /* The end of a branch whose slot ran inline (or was skipped), without a
    * call: what bjit_branch_tail does, for the cases that need no exception.
    * Those go to `general`, before anything is changed: a branch that an
    * exception in an earlier delay slot still holds back (skip_jump), and a
    * register jump to an unaligned address.
    *
    * Count advances by the instructions since last_addr, or in a costed
    * block by what they cost, up to `last`, the last one that ran. PC and
    * last_addr become the next address, and a due event is taken through the
    * interpreter's function. Otherwise the next block is entered directly
    * if the chain table has it. Nothing can have dropped a block or asked
    * to stop since this block last checked: the only C code that runs
    * inline without that check is the COP1 arithmetic, conversions and
    * compares (bjit_env.fpu_*), which change FCR31 and fd and nothing
    * else. */
   void inline_tail(const bjit_insn &insn, const bjit_insn &last, uint32_t after, Taken taken, const Label &general)
   {
      const x86::Gp eax = x86::eax;

      if (taken != Taken::kNo)
      {
         a.cmp(state32(be.skip_jump), 0);
         a.jne(general);
         if (insn.kind == BJ_JR)
         {
            a.test(x86::r13d, 3);
            a.jnz(general);
         }
      }
      if (costed)
         cost_fold(last);
      else
      {
         a.mov(eax, after);
         a.sub(eax, state32(be.last_addr));
         a.shr(eax, 2);
         a.imul(eax, state32(be.count_per_op));
         if (be.env.count_shift)
         {
            a.add(eax, state32(be.count_rest));
            a.mov(x86::edx, eax);
            a.and_(x86::edx, (1u << be.env.count_shift) - 1);
            a.mov(state32(be.count_rest), x86::edx);
            a.shr(eax, be.env.count_shift);
         }
         a.add(eax, state32(be.count));
         a.mov(state32(be.count), eax);
      }

      if (taken == Taken::kByFlag)
      {
         const Label not_taken = a.new_label();
         a.test(x86::r12d, x86::r12d);
         a.jz(not_taken);
         go_to(insn.target);
         a.bind(not_taken);
         go_to(after);
      }
      else if (taken == Taken::kNo)
         go_to(after);
      else if (insn.kind == BJ_JR)
         go_to_register();
      else
         go_to(insn.target);
   }

   /* The last part of the inline tail, for a next address known now.
    * eax: Count. */
   void go_to(uint32_t next)
   {
      a.mov(pc(), next);
      a.mov(state32(be.last_addr), next);
      a.sub(x86::eax, state32(be.next_interrupt));
      a.jns(event);   /* (int)(Count - next_interrupt) >= 0 */
      event_used = true;
      if (be.env.chain)
      {
         const int32_t entry = be.chain
            + (int32_t)(((next >> 2) & ((1u << BJIT_CHAIN_BITS) - 1)) * sizeof(bjit_chain_entry));
         a.cmp(state32(entry + (int32_t)offsetof(bjit_chain_entry, vaddr)), (int32_t)next);
         a.jne(leave);
         a.jmp(x86::qword_ptr(x86::rbx, entry + (int32_t)offsetof(bjit_chain_entry, code)));
      }
      else
         a.jmp(x86::r14);
   }

   /* The same for the address in r13d. */
   void go_to_register()
   {
      a.mov(pc(), x86::r13d);
      a.mov(state32(be.last_addr), x86::r13d);
      a.sub(x86::eax, state32(be.next_interrupt));
      a.jns(event);
      event_used = true;
      if (be.env.chain)
      {
         /* ((pc >> 2) & mask) entries of 16 bytes: (pc & (mask << 2)) * 4. */
         static_assert(sizeof(bjit_chain_entry) == 16, "the chain lookup scales by 16");
         a.mov(x86::eax, x86::r13d);
         a.and_(x86::eax, ((1u << BJIT_CHAIN_BITS) - 1) << 2);
         a.cmp(x86::r13d, x86::dword_ptr(x86::rbx, x86::rax, 2,
                  be.chain + (int32_t)offsetof(bjit_chain_entry, vaddr)));
         a.jne(leave);
         a.jmp(x86::qword_ptr(x86::rbx, x86::rax, 2,
                  be.chain + (int32_t)offsetof(bjit_chain_entry, code)));
      }
      else
         a.jmp(x86::r14);
   }
};

/* Called with a bjit_insn in rcx and an address in edx, and the stack as a
 * block's (BlockEmitter::cost_call): passes both to `function` and keeps rax
 * and the register cache. */
bool build_cost_stub(Backend &b, void (*function)(const struct bjit_insn *, uint32_t), void **stub)
{
   CodeHolder code;
   FailureFlag failure;
   if (code.init(b.runtime.environment(), b.runtime.cpu_features()) != Error::kOk)
      return false;
   code.set_error_handler(&failure);
   x86::Assembler a(&code);
   static_assert(kCacheSize % 2 == 0, "the pushes align the stack after the call here");
   a.push(x86::rax);
   for (int i = 0; i < kCacheSize; ++i)
      a.push(kCache[i]);
#if defined(_WIN32)
   a.sub(x86::rsp, 32);   /* the arguments are where the caller wants them */
#else
   a.mov(x86::rdi, x86::rcx);
   a.mov(x86::esi, x86::edx);
#endif
   a.mov(x86::rax, (uint64_t)(uintptr_t)function);
   a.call(x86::rax);
#if defined(_WIN32)
   a.add(x86::rsp, 32);
#endif
   for (int i = kCacheSize - 1; i >= 0; --i)
      a.pop(kCache[i]);
   a.pop(x86::rax);
   a.ret();
   return !failure.failed && b.runtime.add(stub, &code) == Error::kOk && *stub;
}

/* The stubs that BlockEmitter writes itself: guard_stubs, mapped_stubs. */
bool build_access_stubs(Backend &b)
{
   for (int kind = 0; kind < 3; ++kind)   /* the guard's, mapped, mapped and unaligned */
      for (int store = 0; store < 2; ++store)
         for (unsigned size = 0; size < 4; ++size)
         {
            void **const stub = kind ? &b.mapped_stubs[store][kind - 1][size] : &b.guard_stubs[store][size];
            CodeHolder code;
            FailureFlag failure;
            if (code.init(b.runtime.environment(), b.runtime.cpu_features()) != Error::kOk)
               return false;
            code.set_error_handler(&failure);
            x86::Assembler a(&code);
            BlockEmitter emitter(a, b, BJIT_CODE_COSTED);
            if (kind)
               emitter.mapped_stub(store != 0, kind == 2, size);
            else
               emitter.guard_stub(store != 0, size);
            if (failure.failed || b.runtime.add(stub, &code) != Error::kOk || !*stub)
               return false;
         }
   return true;
}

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
   a.mov(x86::rbx, (uint64_t)(uintptr_t)(b.env.reg + kBaseReg));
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
   ok = displacement(env->reg + kBaseReg, env->hi, &b->hi)
     && displacement(env->reg + kBaseReg, env->lo, &b->lo)
     && displacement(env->reg + kBaseReg, env->pc, &b->pc)
     && displacement(env->reg + kBaseReg, env->delay_slot, &b->delay_slot)
     && displacement(env->reg + kBaseReg, env->cached_load, &b->cached_load)
     && displacement(env->reg + kBaseReg, env->code_page, &b->code_page)
     && displacement(env->reg + kBaseReg, env->count, &b->count)
     && displacement(env->reg + kBaseReg, env->last_addr, &b->last_addr)
     && displacement(env->reg + kBaseReg, env->next_interrupt, &b->next_interrupt)
     && displacement(env->reg + kBaseReg, env->skip_jump, &b->skip_jump)
     && displacement(env->reg + kBaseReg, env->count_per_op, &b->count_per_op)
     && displacement(env->reg + kBaseReg, env->count_rest, &b->count_rest)
     && displacement(env->reg + kBaseReg, env->cp0_status, &b->cp0_status)
     && displacement(env->reg + kBaseReg, env->fpr_simple, &b->fpr_simple)
     && displacement(env->reg + kBaseReg, env->fpr_double, &b->fpr_double)
     && displacement(env->reg + kBaseReg, env->fpr_full, &b->fpr_full)
     && displacement(env->reg + kBaseReg, env->fpr_fs_simple, &b->fpr_fs_simple)
     && displacement(env->reg + kBaseReg, env->fpu_result, &b->fpu_result)
     && displacement(env->reg + kBaseReg, env->fcr31, &b->fcr31)
     && displacement(env->reg + kBaseReg, env->tlb_lut_r, &b->tlb_lut_r)
     && displacement(env->reg + kBaseReg, env->tlb_lut_w, &b->tlb_lut_w)
     && displacement(env->reg + kBaseReg, env->rdram_store_handler, &b->rdram_store_handler)
     && displacement(env->reg + kBaseReg, env->source_changed, &b->source_changed);
   if (ok)
   {
      /* The mapped-entry guard folds the page index into its displacement
       * (BlockEmitter::emit), so every entry of tlb_lut_r (1 << 20) has to
       * be in reach, not only the first: a wrapped displacement would
       * compare some other word. The store gate folds the access size in
       * the same way, so its four entries have to be in reach too. */
      int32_t last_page, last_gate, last_cop0;
      ok = displacement(env->reg + kBaseReg, env->tlb_lut_r + ((1u << 20) - 1), &last_page)
        && displacement(env->reg + kBaseReg, env->rdram_store_handler + 3, &last_gate)
        && displacement(env->reg + kBaseReg, env->cp0_regs, &b->cp0_regs)
        && displacement(env->reg + kBaseReg, env->cp0_regs + 31, &last_cop0);
   }
   ok = ok && displacement(env->reg + kBaseReg, env->cost_state, &b->cost_state)
     && displacement(env->reg + kBaseReg, env->cost_state + 1, &b->mapping_generation)
     && displacement(env->reg + kBaseReg, env->cost_instructions, &b->cost_instructions)
     && displacement(env->reg + kBaseReg, env->mapping_generation, &b->mapping_generation);
   b->chain = 0;
   if (ok && env->chain)
   {
      /* The whole table has to be in reach. */
      int32_t last;
      ok = displacement(env->reg + kBaseReg, env->chain, &b->chain)
        && displacement(env->reg + kBaseReg, env->chain + (1u << BJIT_CHAIN_BITS), &last);
   }
   for (int i = 0; i < 4 && ok; ++i)
      ok = displacement(env->reg + kBaseReg, env->readmem[i], &b->readmem[i])
        && displacement(env->reg + kBaseReg, env->writemem[i], &b->writemem[i]);
   if (!ok || !build_trampoline(*b) || !build_cost_stub(*b, env->cost_fetch, &b->cost_fetch_stub)
         || !build_cost_stub(*b, env->cost_data, &b->cost_data_stub) || !build_access_stubs(*b))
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

extern "C" void *bjit_backend_compile(const struct bjit_insn *insns, unsigned count,
      const uint32_t *words, uint32_t mapping, unsigned flags)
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
   BlockEmitter(a, *backend, flags).emit(insns, count, words, mapping);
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

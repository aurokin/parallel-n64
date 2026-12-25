/* Block JIT: AArch64 backend, on asmjit's raw assembler. It lowers the same
 * plan as the x86-64 backend (bjit_x64.cpp), with the same semantics; the
 * comments there explain each instruction class, and this file follows its
 * structure function for function.
 *
 * Register convention inside a block:
 *   x19   &reg[0] (bjit_env.reg): every guest register is a scaled 12-bit
 *         offset away
 *   x20   RDRAM
 *   x21   where a block jumps to leave
 *   x24   the cost model's state (bjit_env.cost_state), for costed blocks
 *   w25   in a costed block, the virtual address of a mapped access
 *   w22   a branch's condition, w23 a register jump's target: both must
 *         survive the delay slot, which may call the interpreter
 *   x0-x5 scratch (and the arguments and result of calls)
 *   x6-x14 the register cache
 *   x15   immediates that no instruction encodes
 *   x16   the address of a called function
 *   x17   the address of machine state not in reach of x19, and of tables
 * x19-x25 are callee-saved, so calls into C keep them.
 * Guest registers: as in the x86-64 backend, memory (reg[]) is always
 * current: every result is stored when it is produced (write-through).
 * Within a block, copies of guest registers are kept in x6-x14: a copy is
 * made when a register is first read or written, the least recently used
 * copy is replaced, and every copy is dropped at a call, which may change
 * any guest register and clobbers x6-x14. A slow path that resumes inline
 * code reloads every copy the inline code expects there. r0 is never
 * copied.
 *
 * A block is entered by `br` from the trampoline, with sp 16-byte aligned,
 * so it needs no frame. Its calls overwrite x30, which it does not need: it
 * leaves by `br x21`. With bjit_env.check_source, every block first
 * compares its source words with memory, however it was entered. */
#include <asmjit/core.h>
#include <asmjit/a64.h>

#include <cstddef>
#include <cstdint>
#include <new>
#include <vector>

#include "bjit_emit.h"
#include "r4300/cpu_time_private.h"

using namespace asmjit;

namespace {

using a64::Gp;
using a64::Mem;
using arm::CondCode;

const Gp kReg = a64::x19, kRam = a64::x20, kLeave = a64::x21;
const Gp kCond = a64::w22, kTarget = a64::w23;
const Gp kCost = a64::x24, kVaddr = a64::w25;
const Gp kImm = a64::x15, kCall = a64::x16, kAddr = a64::x17;

/* Host registers that hold copies of guest registers: caller-saved, so
 * nothing relies on them across a call. */
const Gp kCache[] = { a64::x6, a64::x7, a64::x8, a64::x9, a64::x10, a64::x11, a64::x12, a64::x13, a64::x14 };
constexpr int kCacheSize = (int)(sizeof(kCache) / sizeof(kCache[0]));

/* The guest register each cache register holds; 0 for none. */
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
   /* cost_fetch and cost_data behind a stub that keeps every register the
    * block may have in use (build_cost_stub). */
   void *cost_fetch_stub = nullptr, *cost_data_stub = nullptr;
};

Backend *backend;

inline unsigned rs_of(uint32_t op) { return (op >> 21) & 31; }
inline unsigned rt_of(uint32_t op) { return (op >> 16) & 31; }
inline unsigned rd_of(uint32_t op) { return (op >> 11) & 31; }
inline unsigned sa_of(uint32_t op) { return (op >> 6) & 31; }
inline int32_t simm_of(uint32_t op) { return (int16_t)op; }
inline uint32_t uimm_of(uint32_t op) { return (uint16_t)op; }

class BlockEmitter
{
public:
   BlockEmitter(a64::Assembler &assembler, const Backend &b, unsigned flags) : a(assembler), be(b),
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
         table(be.env.tlb_lut_r + (pc_value >> 12));
         a.ldr(a64::w0, a64::ptr(kAddr));
         a.mov(kImm.r32(), mapping);
         a.cmp(a64::w0, kImm.r32());
         a.b_ne(leave);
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
               a.cbz(a64::x0, leave);
               a.br(a64::x0);
            }
            falls_through = false;
         }
         else if (insn.kind == BJ_INTERP)
         {
            interpreter_call(insn);
            a.cbnz(a64::w0, leave);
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
      a.br(kLeave);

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
         call((const void *)be.env.event);
         const Label out = a.new_label();
         a.cbz(a64::x0, out);
         a.br(a64::x0);
         a.bind(out);
         a.br(kLeave);
      }
      if (be.env.check_source)
      {
         a.bind(source_changed);
         a.mov(a64::w0, 1);
         a.str(a64::w0, state32(be.env.source_changed));
         a.br(kLeave);
      }
   }

private:
   /* bjit_env.check_source: the words the block was made from against
    * memory, two at a time (x17 = their host address). Nothing has run yet,
    * so a difference leaves with PC at the block. */
   void check_source(const bjit_insn *insns, unsigned count, const uint32_t *words, const Label &changed)
   {
      unsigned i = 0;
      table(words);
      for (; i + 1 < count; i += 2)
      {
         a.ldr(a64::x0, a64::ptr(kAddr, (int32_t)(4 * i)));
         a.mov(kImm, (uint64_t)insns[i].op | (uint64_t)insns[i + 1].op << 32);
         a.cmp(a64::x0, kImm);
         a.b_ne(changed);
      }
      if (i < count)
      {
         a.ldr(a64::w0, a64::ptr(kAddr, (int32_t)(4 * i)));
         a.mov(kImm.r32(), insns[i].op);
         a.cmp(a64::w0, kImm.r32());
         a.b_ne(changed);
      }
   }

   struct SlowPath
   {
      const bjit_insn *insn;
      Label entry, resume;
      bool in_slot;
      bool pc_is_current;
      CacheMap resume_map;  /* the copies the inline code holds at `resume` */
      bool memory = false, store = false;   /* as in bjit_x64.cpp */
      unsigned size = 0;
      Label guarded, access;
   };

   enum class Taken { kNo, kYes, kByFlag /* w22 */ };

   struct CTail
   {
      const bjit_insn *insn, *slot;
      Label set_pc, entry;
      uint32_t after;
      Taken taken;
   };

   /* A costed block's call to cost_fetch or cost_data, out of line. `vaddr`
    * is the register with the address, for cost_data. */
   struct CostCall
   {
      const bjit_insn *insn;
      Label entry, resume;
      Gp vaddr;
      bool data;
   };

   /* A costed block's load or store through the TLB, out of line. */
   struct MappedAccess
   {
      const bjit_insn *insn;
      Label entry, resume, slow, guarded;
      bool store, unaligned;
      unsigned size;
   };

   struct Cop1Failure
   {
      const bjit_insn *insn;
      Label entry, slot_join;
      bool in_slot;
   };

   struct Cop1Branch
   {
      const bjit_insn *insn;
      Label entry;
   };

   a64::Assembler &a;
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
   std::vector<Cop1Failure> cop1_failures;
   std::vector<Cop1Branch> cop1_branches;
   bool pc_known = false;
   uint32_t pc_value = 0;

   /* The register cache at this point of the block, and when each entry
    * was last used (the least recent is replaced first). */
   CacheMap cache;
   uint32_t last_use[kCacheSize] = {};
   uint32_t use_clock = 0;

   Mem gpr(unsigned r) const { return a64::ptr(kReg, (int32_t)(r * 8)); }

   /* An operand for the machine state at `p`, `size` bytes wide: from x19
    * when a load or store can reach it, else through x17. */
   Mem state(const void *p, unsigned size)
   {
      const intptr_t d = (intptr_t)p - (intptr_t)be.env.reg;
      if ((d >= 0 && d % size == 0 && d / size < 4096) || (d >= -256 && d < 256))
         return a64::ptr(kReg, (int32_t)d);
      a.mov(kAddr, (uint64_t)(uintptr_t)p);
      return a64::ptr(kAddr);
   }
   Mem state32(const void *p) { return state(p, 4); }
   Mem state64(const void *p) { return state(p, 8); }

   /* x17 = the address of a table, for an indexed access. */
   void table(const void *p) { a.mov(kAddr, (uint64_t)(uintptr_t)p); }

   /* dst = src + value, at dst's width. */
   void add_imm(const Gp &dst, const Gp &src, int64_t value)
   {
      if (value > 0 && value < 4096)
         a.add(dst, src, value);
      else if (value < 0 && value > -4096)
         a.sub(dst, src, -value);
      else if (value)
      {
         const Gp imm = dst.is_gp64() ? kImm : kImm.r32();
         a.mov(imm, (uint64_t)value);
         a.add(dst, src, imm);
      }
      else if (dst.id() != src.id())
         a.mov(dst, src);
   }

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

   /* Guest r (not r0) in a host register: the cache's copy. Read it, never
    * write it. */
   Gp src(unsigned r)
   {
      const bool hit = cached(r) >= 0;
      const int slot = claim(r);
      if (!hit)
         a.ldr(kCache[slot], gpr(r));
      return kCache[slot];
   }

   /* Guest r as an operand at the width of `zero`: the cache's copy, or for
    * r0 `zero` set to 0. */
   Gp in(unsigned r, const Gp &zero)
   {
      if (r == 0)
      {
         a.mov(zero, 0);
         return zero;
      }
      const Gp copy = src(r);
      return zero.is_gp64() ? copy : copy.r32();
   }

   /* Copies guest r into dst at dst's width; a 32-bit copy clears the upper
    * half. */
   void load(const Gp &dst, unsigned r)
   {
      if (r == 0)
         a.mov(dst, 0);
      else
         a.mov(dst, dst.is_gp64() ? src(r) : src(r).r32());
   }

   /* An instruction's result for guest r: stored to memory and kept as r's
    * copy. Nothing for r0. Neither instruction changes the flags. */
   void commit(unsigned r, const Gp &value)
   {
      if (!r)
         return;
      a.str(value.r64(), gpr(r));
      a.mov(kCache[claim(r)], value.r64());
   }

   void commit(unsigned r, int32_t value)
   {
      if (!r)
         return;
      a.mov(kImm, (uint64_t)(int64_t)value);
      commit(r, kImm);
   }

   /* After a call, which may have changed any guest register and clobbers
    * the cache registers. */
   void forget_cache()
   {
      cache = CacheMap();
   }

   /* Makes the cache registers hold what `map` says, from memory. */
   void reload(const CacheMap &map)
   {
      for (int i = 0; i < kCacheSize; ++i)
         if (map.guest[i])
            a.ldr(kCache[i], gpr(map.guest[i]));
   }

   void store_imm32(const void *p, uint32_t value)
   {
      a.mov(kImm.r32(), value);
      a.str(kImm.r32(), state32(p));
   }

   void set_pc(uint32_t value)
   {
      if (!pc_known || pc_value != value)
         store_imm32(be.env.pc, value);
      pc_known = true;
      pc_value = value;
   }

   void call(const void *function)
   {
      a.mov(kCall, (uint64_t)(uintptr_t)function);
      a.blr(kCall);
   }

   /* Reports to the cost model what bjit_insn.charge says, before the
    * instruction. */
   void charge(const bjit_insn &insn)
   {
      if (!insn.charge)
         return;
      a.mov(a64::x0, (uint64_t)(uintptr_t)&insn);
      a.mov(a64::w1, (uint32_t)insn.charge);
      call((const void *)be.env.charge);
      forget_cache();
   }

   /* ---- costed blocks (bjit_insn.cost_flags, bjit_env.cost_*); the
    * comments in bjit_x64.cpp say what each part assumes ---- */

#define COST_FIELD(field) ((int32_t)offsetof(struct cpu_time_state, field))
   /* A field of the model's state; the assembler refuses one out of reach. */
   Mem cost(int32_t offset) const { return a64::ptr(kCost, offset); }

   static int32_t itag_offset(uint32_t addr)
   {
      return COST_FIELD(itag) + 4 * (int32_t)((addr >> 5) & (CPU_TIME_ICACHE_LINES - 1));
   }

   /* Go to `otherwise` unless the word at `offset` is `value`. w0 goes. */
   void cost_is(int32_t offset, uint32_t value, const Label &otherwise)
   {
      a.ldr(a64::w0, cost(offset));
      a.mov(kImm.r32(), value);
      a.cmp(a64::w0, kImm.r32());
      a.b_ne(otherwise);
   }

   /* The same against tlb_mapping_generation, in `scratch` and w3. */
   void cost_is_generation(int32_t offset, const Gp &scratch, const Label &otherwise)
   {
      a.ldr(a64::w3, cost(offset));
      a.ldr(scratch, state32(be.env.mapping_generation));
      a.cmp(a64::w3, scratch);
      a.b_ne(otherwise);
   }

   void cost_store32(int32_t offset, uint32_t value)
   {
      a.mov(kImm.r32(), value);
      a.str(kImm.r32(), cost(offset));
   }

   void cost_entry(const bjit_insn &insn)
   {
      cost_entry_used = true;
      cost_cold = a.new_label();
      cost_ready = a.new_label();
      cost_pipe = a.new_label();
      cost_is(itag_offset(insn.addr), insn.itag, cost_cold);
      if ((insn.addr & 0xC0000000u) != 0x80000000u)
      {
         cost_other_page = a.new_label();
         cost_page = a.new_label();
         cost_is(COST_FIELD(fetch_vpn), insn.addr >> 12, cost_other_page);
         a.bind(cost_page);
         cost_is_generation(COST_FIELD(fetch_generation), a64::w0, cost_cold);
      }
      cost_is(COST_FIELD(pipe), CPU_TIME_PIPE_CLEAN, cost_pipe);
      a.bind(cost_ready);
   }

   void cost_entry_cold(const bjit_insn &insn)
   {
      const Gp w0 = a64::w0, w1 = a64::w1, w2 = a64::w2;
      if ((insn.addr & 0xC0000000u) != 0x80000000u)
      {
         a.bind(cost_other_page);
         cost_is(COST_FIELD(fetch_other), insn.addr >> 12, cost_cold);
         cost_is_generation(COST_FIELD(fetch_generation), w0, cost_cold);
         a.mov(w0, insn.addr >> 12);
         a.ldr(w1, cost(COST_FIELD(fetch_vpn)));
         a.str(w1, cost(COST_FIELD(fetch_other)));
         a.str(w0, cost(COST_FIELD(fetch_vpn)));
         a.ldr(w1, cost(COST_FIELD(itlb)));
         a.cmp(w1, w0);
         a.cset(w1, CondCode::kEQ);
         a.str(w1, cost(COST_FIELD(itlb_oldest)));
         a.b(cost_page);
      }

      const Label stall = a.new_label(), clean = a.new_label();
      const int rs = insn.model.rs_field, rt = insn.model.rt_field;
      a.bind(cost_pipe);
      a.ldr(w0, cost(COST_FIELD(pipe)));
      a.mov(w1, CPU_TIME_PIPE_CLEAN);
      a.eor(w2, w0, w1);
      a.cmp(w2, 0xFF);
      a.b_hi(cost_cold);
      if (rs > 0)
      {
         a.cmp(w2, rs);
         a.b_eq(stall);
      }
      if (rt > 0 && rt != rs)
      {
         a.cmp(w2, rt);
         a.b_eq(stall);
      }
      a.bind(clean);
      a.str(w1, cost(COST_FIELD(pipe)));
      a.b(cost_ready);
      a.bind(stall);
      if (rs > 0 || rt > 0)
      {
         cost_add(a64::x2, insn.load_stall);
         a.b(clean);
      }

      a.bind(cost_cold);
      a.mov(a64::x0, (uint64_t)(uintptr_t)&insn);
      call((const void *)be.env.cost_enter);
      a.cbnz(a64::w0, cost_ready);
      a.br(kLeave);
   }

   void cost_line(const bjit_insn &insn)
   {
      if (!costed || !(insn.cost_flags & BJIT_COST_LINE) || BJIT_IS_INTERP(insn.kind))
         return;
      CostCall cold = { &insn, a.new_label(), a.new_label(), a64::w0, false };
      cost_is(itag_offset(insn.addr), insn.itag, cold.entry);
      a.bind(cold.resume);
      cost_calls.push_back(cold);
   }

   /* A load or store that will be done inline, at `vaddr`, with its
    * physical address in kseg0 form in w0, or, for kseg0 and kseg1, still
    * that address. w1, w2 and w3 go. */
   void cost_access(const bjit_insn &insn, bool store, const Gp &vaddr, const Label &resume)
   {
      const Gp x1 = a64::x1, w1 = a64::w1, x2 = a64::x2, w2 = a64::w2, w3 = a64::w3;
      CostCall cold = { &insn, a.new_label(), resume, vaddr, true };
      if (vaddr.id() != a64::w0.id())
      {
         /* Mapped: a page the model knows to be cached. */
         a.lsr(w1, vaddr, 12);
         a.and_(w2, w1, CPU_TIME_DATA_PAGES - 1);
         add_imm(kAddr, kCost, COST_FIELD(data_pages));
         a.ldr(w3, a64::ptr(kAddr, x2, a64::lsl(2)));
         a.cmp(w3, w1);
         a.b_ne(cold.entry);
         cost_is_generation(COST_FIELD(data_generation), w2, cold.entry);
      }
      a.lsr(w1, vaddr, 4);
      a.and_(w1, w1, CPU_TIME_DCACHE_LINES - 1);
      a.and_(w2, a64::w0, 0xFFFFF000u);
      add_imm(kAddr, kCost, COST_FIELD(dtag));
      a.ldr(w3, a64::ptr(kAddr, x1, a64::lsl(2)));
      a.cmp(w3, w2);
      a.b_ne(cold.entry);
      if (store)
      {
         add_imm(kAddr, kCost, COST_FIELD(ddirty));
         a.mov(w2, 1);
         a.strb(w2, a64::ptr(kAddr, x1));
         if (insn.cost_flags & BJIT_COST_MARK)
         {
            a.mov(w2, CPU_TIME_PIPE_CACHED_STORE);
            a.strb(w2, cost(COST_FIELD(pipe) + (int32_t)offsetof(cpu_time_pipe, flags)));
         }
      }
      cost_calls.push_back(cold);
   }

   void cost_call(const CostCall &cold)
   {
      a.bind(cold.entry);
      if (cold.data)
         a.mov(a64::w1, cold.vaddr);
      a.mov(a64::x2, (uint64_t)(uintptr_t)cold.insn);
      call(cold.data ? be.cost_data_stub : be.cost_fetch_stub);
      a.b(cold.resume);
   }

   /* translate() and the cost of the access, which the model looks up by
    * the virtual address. */
   void mapped_access(const MappedAccess &access)
   {
      a.bind(access.entry);
      a.mov(kVaddr, a64::w0);
      /* A mapped page beside a guard's mark has its own check: past
       * slow.access the cost is that of the address in w0. */
      const Label marked = a.new_label(), plain = a.new_label();
      translate(access.store, access.unaligned, access.size, access.slow, access.guarded, marked);
      a.bind(plain);
      if (access.store)
         code_page_test(access.slow);
      cost_access(*access.insn, access.store, kVaddr, access.resume);
      a.b(access.resume);
      a.bind(marked);
      guard_check(access.store, access.size, plain, access.slow);
      a.b(access.slow);
   }

   /* No block was made from the page the store at w0 writes. w1 and w2 go. */
   void code_page_test(const Label &otherwise)
   {
      a.ubfx(a64::w1, a64::w0, 12, 11);
      table(be.env.code_page);
      a.ldrb(a64::w2, a64::ptr(kAddr, a64::x1));
      a.cbnz(a64::w2, otherwise);
   }

   /* The state the model has after `last`, all but its time. */
   void cost_state_after(const bjit_insn &last)
   {
      const uint32_t word = CPU_TIME_PIPE_WORD(last.model.gpr_load, last.model.fpr_load, last.model.fpu_result,
            last.cost_flags & BJIT_COST_LIKELY ? CPU_TIME_PIPE_LIKELY : 0);
      if (!(last.cost_flags & BJIT_COST_MARK)
            && (word != CPU_TIME_PIPE_CLEAN || (last.cost_flags & BJIT_COST_FLAGS_DIRTY)))
         cost_store32(COST_FIELD(pipe), word);
      cost_store32(COST_FIELD(pipe) + (int32_t)offsetof(cpu_time_pipe, pc), last.addr);
      cost_store32(COST_FIELD(fetch) + (int32_t)offsetof(cpu_time_fetch, line), last.addr >> 5);
      cost_store32(COST_FIELD(fetch) + (int32_t)offsetof(cpu_time_fetch, valid), 0x00010001);
      const Mem executed = state64(be.env.cost_instructions);
      a.ldr(a64::x0, executed);
      a.add(a64::x0, a64::x0, last.index + 1);
      a.str(a64::x0, executed);
   }

   void cost_leave(const bjit_insn &last)
   {
      cost_state_after(last);
      a.ldr(a64::x1, cost(COST_FIELD(now)));
      add_imm(a64::x1, a64::x1, (int64_t)last.cost_before + last.cost);
      a.str(a64::x1, cost(COST_FIELD(now)));
   }

   /* cost_leave and cpu_time_fold(). Leaves Count in w0. */
   void cost_fold(const bjit_insn &last)
   {
      const Gp x0 = a64::x0, w0 = a64::w0, x1 = a64::x1, w1 = a64::w1;
      cost_leave(last);   /* x1 = now */
      a.ldr(x0, cost(COST_FIELD(folded)));
      a.sub(x0, x1, x0);
      a.and_(x1, x1, ~UINT64_C(1));
      a.str(x1, cost(COST_FIELD(folded)));
      a.lsr(x0, x0, 1);
      a.ldr(w1, state32(be.env.count));
      a.add(w0, w0, w1);
      a.str(w0, state32(be.env.count));
   }

   void cost_fpu(const bjit_insn &insn)
   {
      if (!costed || !(insn.cost_flags & BJIT_COST_FPU))
         return;
      a.mov(a64::w0, insn.op);
      call((const void *)be.env.cost_fpu);
   }

   /* The same for a latency the code has settled itself. */
   void cost_add(const Gp &scratch, uint32_t cycles)
   {
      a.ldr(scratch, cost(COST_FIELD(now)));
      add_imm(scratch, scratch, cycles);
      a.str(scratch, cost(COST_FIELD(now)));
   }
#undef COST_FIELD

   void interpreter_call(const bjit_insn &insn)
   {
      if (costed)
      {
         a.mov(a64::x0, (uint64_t)(uintptr_t)&insn);
         call((const void *)be.env.cost_step);
         pc_known = false;
         forget_cache();
         return;
      }
      set_pc(insn.addr);
      a.mov(a64::w0, insn.addr + 4);
      call(insn.may_store ? (const void *)be.env.step_store : (const void *)be.env.step);
      pc_known = false;
      forget_cache();
   }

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

   /* ADD SUB DADD DSUB ADDI DADDI: ADDS and SUBS set V exactly when the
    * interpreter's overflow test fails. */
   void trapping(const bjit_insn &insn, bool in_slot, const Label &slot_join)
   {
      const uint32_t op = insn.op;
      const unsigned rs = rs_of(op), rt = rt_of(op);
      const bool wide = insn.kind == BJ_DADD || insn.kind == BJ_DSUB || insn.kind == BJ_DADDI;
      const bool immediate = insn.kind == BJ_ADDI || insn.kind == BJ_DADDI;
      const bool subtract = insn.kind == BJ_SUB || insn.kind == BJ_DSUB;
      const unsigned result = immediate ? rt : rd_of(op);
      const Gp v0 = wide ? a64::x0 : a64::w0, v1 = wide ? a64::x1 : a64::w1;
      const SlowPath slow = begin_slow_path(insn, in_slot, slot_join);

      load(v0, rs);
      if (immediate)
         a.mov(v1, (uint64_t)(int64_t)simm_of(op));
      else
         load(v1, rt);
      if (subtract) a.subs(v0, v0, v1);
      else          a.adds(v0, v0, v1);
      a.b_vs(slow.entry);
      if (result)
      {
         if (!wide)
            a.sxtw(a64::x0, a64::w0);
         commit(result, a64::x0);
      }
      end_slow_path(slow);
   }

   void alu(const bjit_insn &insn)
   {
      const uint32_t op = insn.op;
      const unsigned rs = rs_of(op), rt = rt_of(op), rd = rd_of(op), sa = sa_of(op);
      const Gp x0 = a64::x0, w0 = a64::w0, x1 = a64::x1, w1 = a64::w1;

      switch (insn.kind)
      {
         case BJ_NOP:
            return;

         case BJ_ADDU: case BJ_SUBU:
         {
            const Gp s = in(rs, w0), t = in(rt, w1);
            if (insn.kind == BJ_ADDU) a.add(w0, s, t);
            else                      a.sub(w0, s, t);
            a.sxtw(x0, w0);
            commit(rd, x0);
            return;
         }
         case BJ_AND: case BJ_OR: case BJ_XOR: case BJ_NOR:
         {
            const Gp s = in(rs, x0), t = in(rt, x1);
            if (insn.kind == BJ_AND)      a.and_(x0, s, t);
            else if (insn.kind == BJ_XOR) a.eor(x0, s, t);
            else                          a.orr(x0, s, t);
            if (insn.kind == BJ_NOR)
               a.mvn(x0, x0);
            commit(rd, x0);
            return;
         }
         case BJ_SLT: case BJ_SLTU:
         {
            const Gp s = in(rs, x0), t = in(rt, x1);
            a.cmp(s, t);
            a.cset(w0, insn.kind == BJ_SLT ? CondCode::kLT : CondCode::kLO);
            commit(rd, x0);
            return;
         }
         case BJ_DADDU: case BJ_DSUBU:
         {
            const Gp s = in(rs, x0), t = in(rt, x1);
            if (insn.kind == BJ_DADDU) a.add(x0, s, t);
            else                       a.sub(x0, s, t);
            commit(rd, x0);
            return;
         }

         case BJ_ADDIU:
            add_imm(w0, in(rs, w0), simm_of(op));
            a.sxtw(x0, w0);
            commit(rt, x0);
            return;
         case BJ_SLTI: case BJ_SLTIU:
         {
            /* SLTIU compares with the sign-extended immediate, unsigned. */
            const Gp s = in(rs, x0);
            a.mov(x1, (uint64_t)(int64_t)simm_of(op));
            a.cmp(s, x1);
            a.cset(w0, insn.kind == BJ_SLTI ? CondCode::kLT : CondCode::kLO);
            commit(rt, x0);
            return;
         }
         case BJ_ANDI: case BJ_ORI: case BJ_XORI:
         {
            const Gp s = in(rs, x0);
            a.mov(x1, uimm_of(op));
            if (insn.kind == BJ_ANDI)     a.and_(x0, s, x1);
            else if (insn.kind == BJ_ORI) a.orr(x0, s, x1);
            else                          a.eor(x0, s, x1);
            commit(rt, x0);
            return;
         }
         case BJ_LUI:
            commit(rt, (int32_t)(uimm_of(op) << 16));
            return;
         case BJ_DADDIU:
            add_imm(x0, in(rs, x0), simm_of(op));
            commit(rt, x0);
            return;

         case BJ_SLL: case BJ_SRL:
         {
            const Gp t = in(rt, w0);
            if (insn.kind == BJ_SLL) a.lsl(w0, t, sa);
            else                     a.lsr(w0, t, sa);
            a.sxtw(x0, w0);
            commit(rd, x0);
            return;
         }
         case BJ_SRA:
         {
            /* The VR4300 shifts all 64 bits and keeps the low word. */
            const Gp t = in(rt, x0);
            a.asr(x0, t, sa);
            a.sxtw(x0, w0);
            commit(rd, x0);
            return;
         }
         case BJ_SLLV: case BJ_SRLV:
            load(w1, rs);
            load(w0, rt);
            if (insn.kind == BJ_SLLV) a.lsl(w0, w0, w1);   /* a 32-bit shift uses w1 & 31 */
            else                      a.lsr(w0, w0, w1);
            a.sxtw(x0, w0);
            commit(rd, x0);
            return;
         case BJ_SRAV:
            load(w1, rs);
            a.and_(w1, w1, 31);
            load(x0, rt);
            a.asr(x0, x0, x1);
            a.sxtw(x0, w0);
            commit(rd, x0);
            return;
         case BJ_DSLL: case BJ_DSRL: case BJ_DSRA:
         case BJ_DSLL32: case BJ_DSRL32: case BJ_DSRA32:
         {
            const unsigned amount = sa + (insn.kind >= BJ_DSLL32 ? 32 : 0);
            const Gp t = in(rt, x0);
            if (insn.kind == BJ_DSLL || insn.kind == BJ_DSLL32)      a.lsl(x0, t, amount);
            else if (insn.kind == BJ_DSRL || insn.kind == BJ_DSRL32) a.lsr(x0, t, amount);
            else                                                     a.asr(x0, t, amount);
            commit(rd, x0);
            return;
         }
         case BJ_DSLLV: case BJ_DSRLV: case BJ_DSRAV:
            load(x1, rs);
            load(x0, rt);
            if (insn.kind == BJ_DSLLV)      a.lsl(x0, x0, x1);   /* a 64-bit shift uses x1 & 63 */
            else if (insn.kind == BJ_DSRLV) a.lsr(x0, x0, x1);
            else                            a.asr(x0, x0, x1);
            commit(rd, x0);
            return;

         case BJ_MFHI: case BJ_MFLO:
            a.ldr(x0, state64(insn.kind == BJ_MFHI ? be.env.hi : be.env.lo));
            commit(rd, x0);
            return;
         case BJ_MTHI: case BJ_MTLO:
            load(x0, rs);
            a.str(x0, state64(insn.kind == BJ_MTHI ? be.env.hi : be.env.lo));
            return;
         default:
            return;
      }
   }

   /* Status.CU1 (0x20000000) clear: the interpreter's instruction raises. */
   void cu1_guard(const SlowPath &slow)
   {
      a.ldr(kImm.r32(), state32(be.env.cp0_status));
      a.tst(kImm.r32(), 0x20000000);
      a.b_eq(slow.entry);
   }

   /* The pointer for FPU register `index` in one of the view tables. */
   void fpr_pointer(const Gp &dst, void *const *table, unsigned index)
   {
      a.ldr(dst, state64(table + index));
   }

   void fpu_move(const bjit_insn &insn, bool in_slot, const Label &slot_join)
   {
      const uint32_t op = insn.op;
      const unsigned rt = rt_of(op), fs = rd_of(op), fd = sa_of(op);
      const Gp x0 = a64::x0, x1 = a64::x1, x2 = a64::x2;
      const SlowPath slow = begin_slow_path(insn, in_slot, slot_join);
      cu1_guard(slow);
      switch (insn.kind)
      {
         case BJ_MFC1:
            if (rt)
            {
               fpr_pointer(x1, be.env.fpr_simple, fs);
               a.ldrsw(x0, a64::ptr(x1));
               commit(rt, x0);
            }
            break;
         case BJ_DMFC1:
            if (rt)
            {
               fpr_pointer(x1, be.env.fpr_double, fs);
               a.ldr(x0, a64::ptr(x1));
               commit(rt, x0);
            }
            break;
         case BJ_MTC1:
            load(a64::w2, rt);
            fpr_pointer(x1, be.env.fpr_simple, fs);
            a.str(a64::w2, a64::ptr(x1));
            break;
         case BJ_DMTC1:
            load(x2, rt);
            fpr_pointer(x1, be.env.fpr_double, fs);
            a.str(x2, a64::ptr(x1));
            break;
         default:   /* BJ_MOV_S, BJ_MOV_D */
            fpr_pointer(x1, be.env.fpr_double, fs);
            a.ldr(x2, a64::ptr(x1));
            fpr_pointer(x1, be.env.fpr_full, fd);
            a.str(x2, a64::ptr(x1));
            break;
      }
      end_slow_path(slow);
   }

   void cop1_branch(const Cop1Branch &branch)
   {
      a.bind(branch.entry);
      if (costed)
      {
         a.mov(a64::x0, (uint64_t)(uintptr_t)branch.insn);
         call((const void *)be.env.cost_step);
         a.b(leave);
         return;
      }
      store_imm32(be.env.pc, branch.insn->addr);
      a.mov(a64::w0, 1);   /* no PC matches: the step always reports a leave */
      call((const void *)be.env.slow_step);
      a.b(leave);
   }

   /* The exception itself, with the model's state after the instruction. */
   void cop1_exception(const Cop1Failure &failure)
   {
      if (costed)
         a.mov(a64::x0, (uint64_t)(uintptr_t)failure.insn);
      call(costed ? (const void *)be.env.cost_cop1_exception : (const void *)be.env.cop1_exception);
   }

   void cop1_failure(const Cop1Failure &failure)
   {
      a.bind(failure.entry);
      store_imm32(be.env.pc, failure.insn->addr);
      if (failure.in_slot)
      {
         store_imm32(be.env.delay_slot, 1);
         cop1_exception(failure);
         a.b(failure.slot_join);
      }
      else
      {
         cop1_exception(failure);
         a.b(leave);
      }
   }

   /* After a call that returned zero in w0 for a floating-point exception. */
   void cop1_failure_test(const bjit_insn &insn, bool in_slot, const Label &slot_join)
   {
      Cop1Failure failure;
      failure.insn = &insn;
      failure.entry = a.new_label();
      failure.slot_join = slot_join;
      failure.in_slot = in_slot;
      cop1_failures.push_back(failure);
      a.cbz(a64::w0, failure.entry);
   }

   void fpu_call(const bjit_insn &insn, bool in_slot, const Label &slot_join)
   {
      const SlowPath slow = begin_slow_path(insn, in_slot, slot_join);
      cu1_guard(slow);
      cost_fpu(insn);
      a.mov(a64::w0, insn.op);
      call(insn.kind == BJ_FCONVERT ? (const void *)be.env.fpu_convert : (const void *)be.env.fpu_compare);
      forget_cache();
      cop1_failure_test(insn, in_slot, slot_join);
      end_slow_path(slow);
   }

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

   void fpu_arith_call(const bjit_insn &insn, bool in_slot, const Label &slot_join)
   {
      const uint32_t op = insn.op;
      const unsigned fs = rd_of(op), ft = rt_of(op), fd = sa_of(op), function = op & 0x3F;
      const bool single = insn.kind == BJ_FARITH_S;
      const Gp x0 = a64::x0, x1 = a64::x1, x4 = a64::x4;
      cost_fpu(insn);

      fpr_pointer(x4, single ? be.env.fpr_fs_simple : be.env.fpr_double, fs);
      a.ldr(single ? a64::w1 : x1, a64::ptr(x4));
      if (function < 4)
      {
         fpr_pointer(x4, be.env.fpr_full, ft);
         a.ldr(single ? a64::w2 : a64::x2, a64::ptr(x4));   /* the low word: little-endian */
      }
      else
         a.mov(a64::x2, 0);
      /* enum fpu_arith follows the function code, but NEG (7) is 6. */
      a.mov(a64::w0, function == 7 ? 6u : function);
      a.mov(a64::x3, (uint64_t)(uintptr_t)be.env.fpu_result);
      call(single ? (const void *)be.env.fpu_arith_s : (const void *)be.env.fpu_arith_d);
      forget_cache();   /* the call clobbered the cache registers */
      cop1_failure_test(insn, in_slot, slot_join);
      if (single) a.ldr(a64::w0, state32(be.env.fpu_result));   /* upper word 0 */
      else        a.ldr(x0, state64(be.env.fpu_result));
      fpr_pointer(x1, be.env.fpr_full, fd);
      a.str(x0, a64::ptr(x1));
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
      a.b(cold.resume);
   }

   /* As bjit_x64.cpp's fpu_ordinary. */
   void fpu_ordinary(const bjit_insn &insn, bool in_slot, const Label &slot_join)
   {
      const uint32_t op = insn.op, function = op & 0x3F;
      const unsigned fs = rd_of(op), ft = rt_of(op), fd = sa_of(op);
      const bool product = function == 2, charged = costed && (insn.cost_flags & BJIT_COST_FPU);
      const Gp w0 = a64::w0, w3 = a64::w3, w4 = a64::w4, w5 = a64::w5, x3 = a64::x3, x5 = a64::x5;
      const a64::Vec x = a64::d0, y = a64::d1, wide = a64::d2, back = a64::d3, other = a64::d4;
      const Gp pointers[2] = { a64::x1, a64::x2 };
      FpuCall cold;
      cold.insn = &insn;
      cold.entry = a.new_label();
      cold.resume = a.new_label();
      cold.slot_join = slot_join;
      cold.in_slot = in_slot;

      a.ldr(w4, state32(be.env.fcr31));
      a.mov(w5, 0x83);   /* a rounding mode, or inexact enabled */
      a.tst(w4, w5);
      a.b_ne(cold.entry);
      a.mrs(x5, a64::Predicate::SysReg::kFPCR);
      a.tst(x5, 0xC00000);   /* the host's rounding mode */
      a.b_ne(cold.entry);
      for (int i = 0; i < 2; ++i)
      {
         const Gp bits = pointers[i].w();
         const unsigned index = i ? ft : fs;
         fpr_pointer(pointers[i], i ? be.env.fpr_full : be.env.fpr_fs_simple, index);
         if (charged && (index & 1))
         {
            fpr_pointer(x3, be.env.fpr_simple, index);
            a.cmp(pointers[i], x3);
            a.b_ne(cold.entry);
         }
         a.ldr(bits, a64::ptr(pointers[i]));
         a.add(w5, bits, 0x00800000);
         a.tst(w5, 0x7F000000);
         a.b_eq(cold.entry);
         if (charged && product)
         {
            a.tst(bits, 0x007FFFFF);
            a.b_eq(cold.entry);
         }
      }

      a.fmov(a64::s0, a64::w1);
      a.fmov(a64::s1, a64::w2);
      a.fcvt(x, a64::s0);
      a.fcvt(y, a64::s1);
      if (product)            a.fmul(wide, x, y);
      else if (function == 1) a.fsub(wide, x, y);
      else                    a.fadd(wide, x, y);
      a.fcvt(a64::s3, wide);
      a.fmov(w0, a64::s3);
      a.ubfx(w5, w0, 23, 8);
      a.sub(w5, w5, 2);
      a.cmp(w5, 0xFE - 2);
      a.b_hi(cold.entry);

      /* w5: whether the result is inexact. */
      a.fcvt(back, a64::s3);
      if (product)
      {
         a.fcmp(back, wide);
         a.cset(w5, CondCode::kNE);
      }
      else
      {
         if (function == 1)
         {
            a.fsub(other, x, back);
            a.fadd(back, back, y);
         }
         else
         {
            a.fsub(other, back, x);
            a.fsub(back, back, y);
         }
         a.fcmp(other, y);
         a.cset(w5, CondCode::kNE);
         a.fcmp(back, x);
         a.csinc(w5, w5, a64::wzr, CondCode::kEQ);
      }
      a.mov(w3, 0x1004);   /* FCR31's inexact cause and flag */
      a.mul(w5, w5, w3);
      a.and_(w4, w4, 0xFFFC0FFFu);
      a.orr(w4, w4, w5);
      a.str(w4, state32(be.env.fcr31));
      if (charged)
         cost_add(x5, insn.fpu_cost);
      fpr_pointer(a64::x1, be.env.fpr_full, fd);
      a.str(a64::x0, a64::ptr(a64::x1));   /* upper word 0 */
      a.bind(cold.resume);
      cold.resume_map = cache;
      fpu_calls.push_back(cold);
   }

   /* As bjit_x64.cpp's cop0. */
   void cop0(const bjit_insn &insn, bool in_slot, const Label &slot_join)
   {
      const uint32_t op = insn.op;
      const SlowPath slow = begin_slow_path(insn, in_slot, slot_join);

      if (insn.kind == BJ_MFC0)
      {
         a.ldr(kImm.r32(), state32(be.env.cp0_status));
         a.tst(kImm.r32(), 0x18);   /* CP0_STATUS_MODE_MASK */
         a.b_ne(slow.entry);
         if (rt_of(op))
         {
            a.ldr(a64::w0, state32(be.env.cp0_regs + rd_of(op)));
            a.sxtw(a64::x0, a64::w0);
            commit(rt_of(op), a64::x0);
         }
      }
      else
      {
         load(a64::x0, rs_of(op));
         a.mov(a64::x1, (uint64_t)(int64_t)simm_of(op));
         a.add(a64::x0, a64::x0, a64::x1);
         a.tst(a64::w0, 3);
         a.b_ne(slow.entry);
         a.sxtw(a64::x1, a64::w0);
         a.cmp(a64::x1, a64::x0);
         a.b_ne(slow.entry);
         if (CACHE_OP_DROPS_DATA(rt_of(op)))
            store_imm32(be.env.cached_load, 0);
      }
      end_slow_path(slow);
   }

   void trap(const bjit_insn &insn, bool in_slot, const Label &slot_join)
   {
      static const CondCode taken[6] = {
         CondCode::kGE, CondCode::kHS, CondCode::kLT, CondCode::kLO, CondCode::kEQ, CondCode::kNE
      };
      const uint32_t op = insn.op;
      const bool immediate = insn.kind >= BJ_TGEI;
      const SlowPath slow = begin_slow_path(insn, in_slot, slot_join);

      load(a64::x0, rs_of(op));
      if (immediate) a.mov(a64::x1, (uint64_t)(int64_t)simm_of(op));
      else           load(a64::x1, rt_of(op));
      a.cmp(a64::x0, a64::x1);
      a.b(taken[insn.kind - (immediate ? BJ_TGEI : BJ_TGE)], slow.entry);
      end_slow_path(slow);
   }

   /* As bjit_x64.cpp's muldiv. SDIV and UDIV do not fault, but the divisor
    * is still tested first: the interpreter defines a zero divisor and -1
    * its own way. LO ends in x0, HI in x2. */
   void muldiv(const bjit_insn &insn, bool in_slot, const Label &slot_join)
   {
      const uint32_t op = insn.op;
      const unsigned rs = rs_of(op), rt = rt_of(op);
      const Gp x0 = a64::x0, w0 = a64::w0, x1 = a64::x1, w1 = a64::w1,
               x2 = a64::x2, w2 = a64::w2, x3 = a64::x3, w3 = a64::w3;
      const Label done = a.new_label();
      const SlowPath slow = begin_slow_path(insn, in_slot, slot_join);

      switch (insn.kind)
      {
         case BJ_MULT: case BJ_MULTU:
            if (insn.kind == BJ_MULT)
            {
               load(x1, rt);
               a.sbfx(x1, x1, 0, 35);   /* rt sign-extended from bit 34 */
               load(x0, rs);
            }
            else
            {
               load(w1, rt);   /* 32-bit loads zero-extend */
               load(w0, rs);
            }
            a.mul(x0, x0, x1);   /* the low 64 bits */
            a.asr(x2, x0, 32);
            a.sxtw(x0, w0);
            break;
         case BJ_DMULT: case BJ_DMULTU:
            load(x0, rs);
            load(x1, rt);
            if (insn.kind == BJ_DMULT) a.smulh(x2, x0, x1);
            else                       a.umulh(x2, x0, x1);
            a.mul(x0, x0, x1);
            break;
         case BJ_DIV: case BJ_DIVU:
         {
            const Label quotient = a.new_label();
            load(w0, rs);
            if (insn.kind == BJ_DIV)
            {
               load(x1, rt);
               a.sxtw(x2, w1);
               a.cmp(x2, x1);
               a.b_ne(slow.entry);
            }
            else
               load(w1, rt);
            if (insn.kind == BJ_DIV)
            {
               const Label not_minus_one = a.new_label();
               a.cmn(w1, 1);
               a.b_ne(not_minus_one);
               a.neg(w0, w0);
               a.sxtw(x0, w0);
               a.mov(x2, 0);
               a.b(done);
               a.bind(not_minus_one);
            }
            a.cbnz(w1, quotient);
            a.sxtw(x2, w0);
            if (insn.kind == BJ_DIV)
            {
               a.asr(w3, w0, 31);   /* -1 if rs < 0, else 0 */
               a.mvn(w3, w3);
               a.orr(w3, w3, 1);
               a.sxtw(x0, w3);
            }
            else
               a.mov(x0, (uint64_t)-1);
            a.b(done);
            a.bind(quotient);
            if (insn.kind == BJ_DIV) a.sdiv(w3, w0, w1);
            else                     a.udiv(w3, w0, w1);
            a.msub(w2, w3, w1, w0);   /* the remainder: rs - quotient * rt */
            a.sxtw(x0, w3);
            a.sxtw(x2, w2);
            break;
         }
         case BJ_DDIV: case BJ_DDIVU:
         {
            const Label quotient = a.new_label();
            load(x0, rs);
            load(x1, rt);
            if (insn.kind == BJ_DDIV)
            {
               const Label not_minus_one = a.new_label();
               a.cmn(x1, 1);
               a.b_ne(not_minus_one);
               a.neg(x0, x0);
               a.mov(x2, 0);
               a.b(done);
               a.bind(not_minus_one);
            }
            a.cbnz(x1, quotient);
            a.mov(x2, x0);
            if (insn.kind == BJ_DDIV)
            {
               a.asr(x0, x0, 63);
               a.mvn(x0, x0);
               a.orr(x0, x0, 1);
            }
            else
               a.mov(x0, (uint64_t)-1);
            a.b(done);
            a.bind(quotient);
            if (insn.kind == BJ_DDIV) a.sdiv(x3, x0, x1);
            else                      a.udiv(x3, x0, x1);
            a.msub(x2, x3, x1, x0);
            a.mov(x0, x3);
            break;
         }
         default:
            return;
      }
      a.bind(done);
      a.str(x2, state64(be.env.hi));
      a.str(x0, state64(be.env.lo));
      if (insn.kind == BJ_DIV)
         end_slow_path(slow);
   }

   /* A load or store: the checks of bjit_x64.cpp's memory(), in the same
    * order. x0 is the address, then its RDRAM offset; x1 the page index. */
   void memory(const bjit_insn &insn, bool in_slot, const Label &slot_join)
   {
      const uint32_t op = insn.op;
      const unsigned rs = rs_of(op), rt = rt_of(op);
      const bool store = BJIT_IS_STORE(insn.kind);
      const Gp x0 = a64::x0, w0 = a64::w0, x1 = a64::x1, w1 = a64::w1,
               x2 = a64::x2, w2 = a64::w2, x3 = a64::x3, w3 = a64::w3;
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
      const bool unaligned = BJIT_IS_UNALIGNED(insn.kind);
      slow.memory = true;
      slow.store = store;
      slow.size = size;
      slow.guarded = a.new_label();
      slow.access = a.new_label();
      if (BJIT_IS_COP1(insn.kind))
         cu1_guard(slow);

      add_imm(x0, in(rs, x0), simm_of(op));
      a.sxtw(x1, w0);
      a.cmp(x1, x0);
      a.b_ne(slow.entry);
      if (size && !unaligned)
      {
         a.tst(w0, (1u << size) - 1);
         a.b_ne(slow.entry);
      }
      a.lsr(w1, w0, 16);
      if (costed)
      {
         /* The checks first: from cost_access on the instruction is paid
          * for, and nothing after it may give up. */
         MappedAccess access = { &insn, Label(), a.new_label(), slow.entry, slow.guarded, store, unaligned, size };
         if (*be.env.inline_mapped)
         {
            access.entry = a.new_label();
            mapped_accesses.push_back(access);
         }
         rdram_handlers(store, unaligned, size, *be.env.inline_mapped ? access.entry : slow.guarded);
         a.bind(slow.access);
         if (store)
            code_page_test(slow.entry);
         cost_access(insn, store, w0, access.resume);
         a.bind(access.resume);
      }
      else if (!*be.env.inline_mapped)
         rdram_handlers(store, unaligned, size, slow.guarded);
      else
      {
         Label mapped = a.new_label(), join = a.new_label();
         rdram_handlers(store, unaligned, size, mapped);
         a.b(join);
         a.bind(mapped);
         translate(store, unaligned, size, slow.entry, slow.guarded, slow.guarded);
         a.bind(join);
      }
      if (!costed)
         a.bind(slow.access);
      if (store && !costed)
         code_page_test(slow.entry);
      a.and_(w0, w0, 0x7FFFFF);

      /* RDRAM is host-endian 32-bit words: a byte is at its address ^ 3, a
       * halfword at ^ 2, and a doubleword is two words, high first. */
      switch (insn.kind)
      {
         case BJ_LB: case BJ_LBU:
            if (rt)
            {
               a.eor(w3, w0, 3);
               if (insn.kind == BJ_LB) a.ldrsb(x0, a64::ptr(kRam, x3));
               else                    a.ldrb(w0, a64::ptr(kRam, x3));
            }
            break;
         case BJ_LH: case BJ_LHU:
            if (rt)
            {
               a.eor(w3, w0, 2);
               if (insn.kind == BJ_LH) a.ldrsh(x0, a64::ptr(kRam, x3));
               else                    a.ldrh(w0, a64::ptr(kRam, x3));
            }
            break;
         case BJ_LW:
            if (rt) a.ldrsw(x0, a64::ptr(kRam, x0));
            break;
         case BJ_LWU:
            if (rt) a.ldr(w0, a64::ptr(kRam, x0));
            break;
         case BJ_LD:
            if (rt)
               load_doubleword(x0);
            break;
         case BJ_LWL: case BJ_LWR: case BJ_LDL: case BJ_LDR:
            if (rt)
               partial_load(insn.kind, rt);
            break;
         case BJ_LWC1:
            a.ldr(w2, a64::ptr(kRam, x0));
            fpr_pointer(x3, be.env.fpr_simple, rt);
            a.str(w2, a64::ptr(x3));
            break;
         case BJ_LDC1:
            load_doubleword(x0);
            fpr_pointer(x3, be.env.fpr_double, rt);
            a.str(x0, a64::ptr(x3));
            break;
         case BJ_SB:
            a.eor(w3, w0, 3);
            load(w2, rt);
            a.strb(w2, a64::ptr(kRam, x3));
            break;
         case BJ_SH:
            a.eor(w3, w0, 2);
            load(w2, rt);
            a.strh(w2, a64::ptr(kRam, x3));
            break;
         case BJ_SW:
            load(w2, rt);
            a.str(w2, a64::ptr(kRam, x0));
            break;
         case BJ_SWL: case BJ_SWR: case BJ_SDL: case BJ_SDR:
            partial_store(insn.kind, rt);
            break;
         case BJ_SWC1:
            fpr_pointer(x2, be.env.fpr_simple, rt);
            a.ldr(w2, a64::ptr(x2));
            a.str(w2, a64::ptr(kRam, x0));
            break;
         case BJ_SDC1: case BJ_SD:
            if (insn.kind == BJ_SDC1)
            {
               fpr_pointer(x2, be.env.fpr_double, rt);
               a.ldr(x2, a64::ptr(x2));
            }
            else
               load(x2, rt);
            a.add(x3, kRam, x0);
            a.str(w2, a64::ptr(x3, 4));
            a.lsr(x2, x2, 32);
            a.str(w2, a64::ptr(x3));
            break;
         default:
            break;
      }
      if (!store && rt && !BJIT_IS_COP1(insn.kind))
         commit(rt, x0);
      end_slow_path(slow);
   }

   /* x0 = the doubleword at RDRAM offset x0 (high word first). Uses x3. */
   void load_doubleword(const Gp &dst)
   {
      a.add(a64::x3, kRam, a64::x0);
      a.ldr(a64::w0, a64::ptr(a64::x3));
      a.ldr(a64::w3, a64::ptr(a64::x3, 4));
      a.lsl(a64::x0, a64::x0, 32);
      a.orr(dst, a64::x0, a64::x3);
   }

   /* With x1 the page index: go to `otherwise` unless the handlers the
    * interpreter would call for this access are plain RDRAM. A partial
    * store reads the word first, so it needs both. A store compares with
    * the run-time gate (bjit_env.rdram_store_handler), which is NULL while
    * MI repeat mode is set: no table entry matches it, so every store then
    * takes the interpreter's instruction, whose handler repeats an
    * uncached one. No block depends on the mode. */
   void rdram_handlers(bool store, bool unaligned, unsigned size, const Label &otherwise)
   {
      if (store)
      {
         a.ldr(a64::x3, state64(be.env.rdram_store_handler + size));
         handler_in(be.env.writemem[size], otherwise);
      }
      else
         handler_is(be.env.readmem[size], (const void *)be.env.read_rdram[size], otherwise);
      if (store && unaligned)
         handler_is(be.env.readmem[size], (const void *)be.env.read_rdram[size], otherwise);
   }

   void handler_is(const void *handlers, const void *handler, const Label &otherwise)
   {
      a.mov(a64::x3, (uint64_t)(uintptr_t)handler);
      handler_in(handlers, otherwise);
   }

   /* Go to `otherwise` unless entry x1 of `handlers` is x3. */
   void handler_in(const void *handlers, const Label &otherwise)
   {
      table(handlers);
      a.ldr(a64::x2, a64::ptr(kAddr, a64::x1, a64::lsl(3)));
      a.cmp(a64::x2, a64::x3);
      a.b_ne(otherwise);
   }

   /* As bjit_x64.cpp's translate: w0 the virtual address, x1 its page
    * index; leaves the physical address, kseg0 form, in w0. */
   void translate(bool store, bool unaligned, unsigned size, const Label &slow, const Label &guarded,
         const Label &mapped_guarded)
   {
      const Gp w0 = a64::w0, x1 = a64::x1, w1 = a64::w1, w2 = a64::w2;
      handler_is(store ? (const void *)be.env.writemem[size] : (const void *)be.env.readmem[size],
                 store ? (const void *)be.env.write_nomem[size] : (const void *)be.env.read_nomem[size],
                 guarded);
      a.mov(kImm.r32(), 0x7F000000u);
      a.sub(w1, w0, kImm.r32());
      a.mov(kImm.r32(), 0x41000000u);
      a.cmp(w1, kImm.r32());   /* 0x7F000000 up to 0xBFFFFFFF */
      a.b_lo(slow);
      a.lsr(w1, w0, 12);
      table(store ? be.env.tlb_lut_w : be.env.tlb_lut_r);
      a.ldr(w2, a64::ptr(kAddr, x1, a64::lsl(2)));
      a.cbz(w2, slow);
      a.and_(w2, w2, 0xFFFFF000u);
      a.and_(w0, w0, 0xFFF);
      a.orr(w0, w0, w2);
      a.lsr(w1, w0, 16);
      rdram_handlers(store, unaligned, size, mapped_guarded);
   }

   /* LWL LWR LDL LDR, as bjit_x64.cpp's partial_load: x0 the RDRAM offset;
    * the result is left in x0. x4 is rt before the load. */
   void partial_load(int kind, unsigned rt)
   {
      const Gp x0 = a64::x0, w0 = a64::w0, x1 = a64::x1, w1 = a64::w1,
               x2 = a64::x2, w2 = a64::w2, x4 = a64::x4, w4 = a64::w4;
      const bool doubleword = kind == BJ_LDL || kind == BJ_LDR;
      const bool left = kind == BJ_LWL || kind == BJ_LDL;
      Label full, done;

      load(x4, rt);
      a.and_(w1, w0, doubleword ? 7 : 3);
      a.and_(w0, w0, doubleword ? 0xFFFFFFF8u : 0xFFFFFFFCu);
      if (kind == BJ_LWR)
      {
         full = a.new_label();
         done = a.new_label();
         a.cmp(w1, 3);
         a.b_eq(full);
      }
      if (!left)
         a.eor(w1, w1, doubleword ? 7 : 3);   /* LWR, LDR: the shift is 3 - k or 7 - k bytes */
      a.lsl(w1, w1, 3);
      if (doubleword)
         load_doubleword(x2);
      else
         a.ldr(w2, a64::ptr(kRam, x0));

      switch (kind)
      {
         case BJ_LWL:
            a.lsl(w2, w2, w1);
            a.mov(w0, 1);
            a.lsl(w0, w0, w1);
            a.sub(w0, w0, 1);                 /* the low k bytes of rt */
            a.and_(w0, w0, w4);
            a.orr(w0, w0, w2);
            a.sxtw(x0, w0);
            break;
         case BJ_LWR:
            a.lsr(w2, w2, w1);
            a.mov(w0, 0xFFFFFFFFu);
            a.lsr(w0, w0, w1);
            a.mvn(x0, x0);                    /* bits 63..32 and the high 3 - k bytes */
            a.and_(x0, x0, x4);
            a.orr(x0, x0, x2);
            a.b(done);
            a.bind(full);
            a.ldrsw(x0, a64::ptr(kRam, x0));
            a.bind(done);
            break;
         case BJ_LDL:
            a.lsl(x2, x2, x1);
            a.mov(x0, 1);
            a.lsl(x0, x0, x1);
            a.sub(x0, x0, 1);                 /* the low k bytes of rt */
            a.and_(x0, x0, x4);
            a.orr(x0, x0, x2);
            break;
         default:   /* BJ_LDR */
            a.lsr(x2, x2, x1);
            a.mov(x0, (uint64_t)-1);
            a.lsr(x0, x0, x1);
            a.mvn(x0, x0);                    /* the high 7 - k bytes; none for k = 7 */
            a.and_(x0, x0, x4);
            a.orr(x0, x0, x2);
            break;
      }
   }

   /* SWL SWR SDL SDR, as bjit_x64.cpp's partial_store: x0 the RDRAM
    * offset. Memory keeps the bytes of the mask in x2 and takes the rest
    * from rt shifted by w1 bits. */
   void partial_store(int kind, unsigned rt)
   {
      const Gp w0 = a64::w0, x1 = a64::x1, w1 = a64::w1, x2 = a64::x2, w2 = a64::w2,
               x3 = a64::x3, x4 = a64::x4, w4 = a64::w4, w5 = a64::w5;
      const bool doubleword = kind == BJ_SDL || kind == BJ_SDR;
      const bool left = kind == BJ_SWL || kind == BJ_SDL;
      const Gp mask = doubleword ? x2 : w2, value = doubleword ? x4 : w4,
               shift = doubleword ? x1 : w1;

      a.and_(w1, w0, doubleword ? 7 : 3);
      a.and_(w0, w0, doubleword ? 0xFFFFFFF8u : 0xFFFFFFFCu);
      if (!left)
         a.eor(w1, w1, doubleword ? 7 : 3);
      a.lsl(w1, w1, 3);
      a.add(x3, kRam, a64::x0);

      if (left)
      {
         a.mov(mask, doubleword ? ~UINT64_C(0) : UINT64_C(0xFFFFFFFF));
         a.lsr(mask, mask, shift);
         a.mvn(mask, mask);
      }
      else
      {
         a.mov(mask, 1);
         a.lsl(mask, mask, shift);
         a.sub(mask, mask, 1);
      }
      load(value, rt);
      if (left) a.lsr(value, value, shift);
      else      a.lsl(value, value, shift);

      if (doubleword)
      {
         a.ldr(w5, a64::ptr(x3, 4));
         a.and_(w5, w5, w2);
         a.orr(w5, w5, w4);
         a.str(w5, a64::ptr(x3, 4));
         a.lsr(x2, x2, 32);
         a.lsr(x4, x4, 32);
      }
      a.ldr(w5, a64::ptr(x3));
      a.and_(w5, w5, w2);
      a.orr(w5, w5, w4);
      a.str(w5, a64::ptr(x3));
   }

   /* As bjit_x64.cpp's guard_check: w0 the address, x1 its page index. */
   void guard_check(bool store, unsigned size, const Label &clean, const Label &otherwise)
   {
      const Gp x1 = a64::x1, w0 = a64::w0, w1 = a64::w1, w2 = a64::w2, x2 = a64::x2;
      handler_is(store ? (const void *)be.env.writemem[size] : (const void *)be.env.readmem[size],
                 store ? (const void *)be.env.write_guarded[size] : (const void *)be.env.read_guarded[size],
                 otherwise);
      if (store)
      {
         a.ldr(x2, state64(be.env.rdram_store_handler + size));
         a.cbz(x2, otherwise);
      }
      a.and_(w1, w1, 0x7F);
      table(be.env.guard_over_plain);
      a.ldrb(w2, a64::ptr(kAddr, x1));
      a.cbz(w2, otherwise);
      a.ubfx(w1, w0, 12, 11);
      table(be.env.guard_page);
      a.ldrb(w2, a64::ptr(kAddr, x1));
      a.tst(w2, store ? be.env.guard_store_flags : be.env.guard_load_flags);
      a.b_eq(clean);
   }

   void slow_path(const SlowPath &slow)
   {
      const bjit_insn &insn = *slow.insn;
      if (slow.memory)
      {
         a.bind(slow.guarded);
         guard_check(slow.store, slow.size, slow.access, slow.entry);
      }
      a.bind(slow.entry);
      if (costed)
      {
         a.mov(a64::x0, (uint64_t)(uintptr_t)&insn);
         call(slow.in_slot ? (const void *)be.env.cost_slot : (const void *)be.env.cost_step);
         if (!slow.in_slot)
         {
            a.cbnz(a64::w0, leave);
            reload(slow.resume_map);
         }
         a.b(slow.resume);
         return;
      }
      if (!slow.pc_is_current)
         store_imm32(be.env.pc, insn.addr);
      if (slow.in_slot)
      {
         store_imm32(be.env.delay_slot, 1);
         call(insn.may_store ? (const void *)be.env.slow_slot_store : (const void *)be.env.slow_slot);
      }
      else
      {
         a.mov(a64::w0, insn.addr + 4);
         call(insn.may_store ? (const void *)be.env.slow_step_store : (const void *)be.env.slow_step);
         a.cbnz(a64::w0, leave);
         /* The interpreter ran the instruction and the block goes on. */
         reload(slow.resume_map);
      }
      a.b(slow.resume);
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
      const Taken slot_taken = conditional && !insn.likely ? Taken::kByFlag : Taken::kYes;
      CondCode condition = CondCode::kEQ;
      Label skipped;

      switch (insn.kind)
      {
         case BJ_BEQ: case BJ_BNE:
         {
            const Gp s = in(rs, a64::x0), t = in(rt, a64::x1);
            a.cmp(s, t);
            condition = insn.kind == BJ_BEQ ? CondCode::kEQ : CondCode::kNE;
            break;
         }
         case BJ_BLEZ: case BJ_BGTZ: case BJ_BLTZ: case BJ_BGEZ:
            a.cmp(in(rs, a64::x0), 0);
            condition = insn.kind == BJ_BLEZ ? CondCode::kLE
                      : insn.kind == BJ_BGTZ ? CondCode::kGT
                      : insn.kind == BJ_BLTZ ? CondCode::kLT
                      :                        CondCode::kGE;
            break;
         case BJ_JR:
            load(kTarget, rs);
            break;
         case BJ_BC1F: case BJ_BC1T:
         {
            Label unusable = a.new_label();
            a.ldr(kImm.r32(), state32(be.env.cp0_status));
            a.tst(kImm.r32(), 0x20000000);   /* CP0_STATUS_CU1 */
            a.b_eq(unusable);
            cop1_branches.push_back({ &insn, unusable });
            a.ldr(kImm.r32(), state32(be.env.fcr31));
            a.tst(kImm.r32(), 0x800000);     /* FCR31_CMP_BIT */
            condition = insn.kind == BJ_BC1T ? CondCode::kNE : CondCode::kEQ;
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
         a.b(arm::negate_cond(condition), skipped);
      }
      else if (conditional)
         a.cset(kCond, condition);
      /* The slot pays here: once the condition is out of the flags, and
       * after the link register is written, as the slot finds it. */
      charge(slot);
      cost_line(slot);

      if (slot.kind == BJ_INTERP)
      {
         if (costed)
         {
            a.mov(a64::x0, (uint64_t)(uintptr_t)&slot);
            call((const void *)be.env.cost_slot);
         }
         else
         {
            set_pc(slot.addr);
            store_imm32(be.env.delay_slot, 1);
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
         a.bind(skipped);
         if (be.env.inline_tail && !reports)
            inline_tail(insn, insn, after, Taken::kNo, Label());
         else
         {
            store_imm32(be.env.pc, after);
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
      store_imm32(be.env.pc, tail.after);
      a.bind(tail.entry);
      c_tail_call(*tail.insn, tail.taken);
   }

   void c_tail_call(const bjit_insn &insn, Taken taken)
   {
      if (taken == Taken::kByFlag) a.mov(a64::w0, kCond);
      else                         a.mov(a64::w0, taken == Taken::kYes ? 1 : 0);
      if (insn.kind == BJ_JR) a.mov(a64::w1, kTarget);
      else                    a.mov(a64::w1, insn.target);
      call((const void *)be.env.branch_tail);
      a.br(kLeave);
   }

   /* As bjit_x64.cpp's inline_tail. w0: Count, once computed. */
   void inline_tail(const bjit_insn &insn, const bjit_insn &last, uint32_t after, Taken taken, const Label &general)
   {
      const Gp w0 = a64::w0, w1 = a64::w1;

      if (taken != Taken::kNo)
      {
         a.ldr(w1, state32(be.env.skip_jump));
         a.cbnz(w1, general);
         if (insn.kind == BJ_JR)
         {
            a.tst(kTarget, 3);
            a.b_ne(general);
         }
      }
      if (costed)
         cost_fold(last);
      else
      {
         a.mov(w0, after);
         a.ldr(w1, state32(be.env.last_addr));
         a.sub(w0, w0, w1);
         a.lsr(w0, w0, 2);
         a.ldr(w1, state32(be.env.count_per_op));
         a.mul(w0, w0, w1);
         if (be.env.count_shift)
         {
            a.ldr(w1, state32(be.env.count_rest));
            a.add(w0, w0, w1);
            a.and_(w1, w0, (1u << be.env.count_shift) - 1);
            a.str(w1, state32(be.env.count_rest));
            a.lsr(w0, w0, be.env.count_shift);
         }
         a.ldr(w1, state32(be.env.count));
         a.add(w0, w0, w1);
         a.str(w0, state32(be.env.count));
      }

      if (taken == Taken::kByFlag)
      {
         const Label not_taken = a.new_label();
         a.cbz(kCond, not_taken);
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

   /* PC and last_addr = next (in `next_reg`); an event that is due (Count
    * in w0 not before next_interrupt) is taken. */
   void advance(const Gp &next_reg)
   {
      a.str(next_reg, state32(be.env.pc));
      a.str(next_reg, state32(be.env.last_addr));
      a.ldr(a64::w1, state32(be.env.next_interrupt));
      a.cmp(a64::w0, a64::w1);
      a.b_pl(event);   /* (int)(Count - next_interrupt) >= 0 */
      event_used = true;
   }

   void go_to(uint32_t next)
   {
      a.mov(kImm.r32(), next);
      advance(kImm.r32());
      if (be.env.chain)
      {
         const bjit_chain_entry *entry = be.env.chain + ((next >> 2) & ((1u << BJIT_CHAIN_BITS) - 1));
         table(entry);
         a.ldr(a64::w1, a64::ptr(kAddr, (int32_t)offsetof(bjit_chain_entry, vaddr)));
         a.cmp(a64::w1, kImm.r32());
         a.b_ne(leave);
         a.ldr(kCall, a64::ptr(kAddr, (int32_t)offsetof(bjit_chain_entry, code)));
         a.br(kCall);
      }
      else
         a.br(kLeave);
   }

   void go_to_register()
   {
      advance(kTarget);
      if (be.env.chain)
      {
         static_assert(sizeof(bjit_chain_entry) == 16, "the chain lookup scales by 16");
         a.and_(a64::w1, kTarget, ((1u << BJIT_CHAIN_BITS) - 1) << 2);
         table(be.env.chain);
         a.add(kAddr, kAddr, a64::x1, a64::lsl(2));
         a.ldr(a64::w1, a64::ptr(kAddr, (int32_t)offsetof(bjit_chain_entry, vaddr)));
         a.cmp(a64::w1, kTarget);
         a.b_ne(leave);
         a.ldr(kCall, a64::ptr(kAddr, (int32_t)offsetof(bjit_chain_entry, code)));
         a.br(kCall);
      }
      else
         a.br(kLeave);
   }
};

/* Called with a bjit_insn in x2 and an address in w1: passes both to
 * `function` and keeps x0 and the register cache. */
bool build_cost_stub(Backend &b, void (*function)(const struct bjit_insn *, uint32_t), void **stub)
{
   CodeHolder code;
   FailureFlag failure;
   if (code.init(b.runtime.environment(), b.runtime.cpu_features()) != Error::kOk)
      return false;
   code.set_error_handler(&failure);
   a64::Assembler a(&code);
   static_assert(kCacheSize == 9, "x0, the cache registers and x30 leave one slot of the frame free");
   a.stp(a64::x0, a64::x30, a64::ptr_pre(a64::sp, -96));
   for (int i = 0; i < kCacheSize; ++i)
      a.str(kCache[i], a64::ptr(a64::sp, 16 + 8 * i));
   a.mov(a64::x0, a64::x2);
   a.mov(kCall, (uint64_t)(uintptr_t)function);
   a.blr(kCall);
   for (int i = 0; i < kCacheSize; ++i)
      a.ldr(kCache[i], a64::ptr(a64::sp, 16 + 8 * i));
   a.ldp(a64::x0, a64::x30, a64::ptr_post(a64::sp, 96));
   a.ret(a64::x30);
   return !failure.failed && b.runtime.add(stub, &code) == Error::kOk && *stub;
}

/* void enter(void *code): saves x19-x25 with the frame record, sets x19,
 * x20, x21 and x24, and branches to the block with sp 16-byte aligned. */
bool build_trampoline(Backend &b)
{
   CodeHolder code;
   FailureFlag failure;
   if (code.init(b.runtime.environment(), b.runtime.cpu_features()) != Error::kOk)
      return false;
   code.set_error_handler(&failure);
   a64::Assembler a(&code);
   const Label leave = a.new_label();
   a.stp(a64::x29, a64::x30, a64::ptr_pre(a64::sp, -80));
   a.mov(a64::x29, a64::sp);
   a.stp(a64::x19, a64::x20, a64::ptr(a64::sp, 16));
   a.stp(a64::x21, a64::x22, a64::ptr(a64::sp, 32));
   a.stp(a64::x23, a64::x24, a64::ptr(a64::sp, 48));
   a.str(a64::x25, a64::ptr(a64::sp, 64));
   a.mov(kReg, (uint64_t)(uintptr_t)b.env.reg);
   a.mov(kRam, (uint64_t)(uintptr_t)b.env.rdram);
   a.mov(kCost, (uint64_t)(uintptr_t)b.env.cost_state);
   a.adr(kLeave, leave);
   a.br(a64::x0);
   a.bind(leave);
   a.ldr(a64::x25, a64::ptr(a64::sp, 64));
   a.ldp(a64::x23, a64::x24, a64::ptr(a64::sp, 48));
   a.ldp(a64::x21, a64::x22, a64::ptr(a64::sp, 32));
   a.ldp(a64::x19, a64::x20, a64::ptr(a64::sp, 16));
   a.ldp(a64::x29, a64::x30, a64::ptr_post(a64::sp, 80));
   a.ret(a64::x30);
   return !failure.failed && b.runtime.add(&b.enter, &code) == Error::kOk && b.enter;
}

} // namespace

extern "C" int bjit_backend_init(const struct bjit_env *env)
{
   Backend *b = new (std::nothrow) Backend;
   if (!b)
      return 0;
   b->env = *env;
   if (!build_trampoline(*b) || !build_cost_stub(*b, env->cost_fetch, &b->cost_fetch_stub)
         || !build_cost_stub(*b, env->cost_data, &b->cost_data_stub))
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
   a64::Assembler a(&code);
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

/* Idle skip for loops that wait: the yield loop of an idle thread, and loops
 * that only read until an interrupt changes what they read.
 *
 * A libultra idle thread written as `for (;;) osYieldThread();` spins in
 *
 *     H:      JAL  f        (osYieldThread)
 *     H + 4:  NOP
 *     H + 8:  J    H
 *     H + 12: NOP
 *
 * Each call goes through the thread switch and comes back to the same thread,
 * a few hundred instructions that load and store memory, so the branch-to-
 * itself skip (the engines' _IDLE forms) never applies to it.
 *
 * Games also wait for the next frame in loops like
 *
 *     H:      LUI  v0, ...
 *     H + 4:  LW   v0, ...(v0)      (sometimes in a function called here)
 *     H + 8:  BEQ  v0, v1, H
 *     H + 12: NOP
 *
 * idle_wait_head() finds the branches that may close one.
 *
 * This skip is exact. With an engine at H, the next turn of the loop runs
 * through the interpreter with its memory accesses traced. It is the turn the
 * engine would run anyway, so nothing is undone when it does not qualify. It
 * qualifies when
 *   - it came back to H within IDLE_YIELD_MAX_STEPS instructions with no
 *     event, exception or interrupt taken and no event queued;
 *   - it read nothing that depends on the time (no MFC0 of Count or Random)
 *     and wrote no timer, TLB or Wired state (see probe_allows);
 *   - its loads and stores reached only RDRAM (through the plain RDRAM
 *     handlers) and the MI registers;
 *   - afterwards every GPR, HI, LO, LLbit, COP0 register but Count, COP1
 *     register, MI register and RDRAM word it stored is as it was before;
 *   - under the cost model (cpu_time_model.h), the model's caches, pipeline
 *     and write buffer are too, and the turn did not use the RDRAM bus: the
 *     first turn after an interrupt, which fills lines, does not qualify.
 * Such a turn depends on that state alone, which it leaves as it found it,
 * so each later turn repeats it exactly and lasts the same time T. T need
 * not be whole Count ticks, so it is kept in half ticks where a charge can
 * leave one over. Count, what is left over of a tick, and the model's time
 * and instructions (from which Random is read) then move on by the whole
 * turns that end before next_interrupt; the turn in which the event falls
 * runs on the engine, as it would have without the skip. Interrupt checks
 * inside a skipped turn would all have seen Count below next_interrupt, so
 * none is missed. As it is exact, it makes no difference which turns are
 * traced and which skipped: what the probe remembers of a loop is not in the
 * savestate, and need not be.
 *
 * Engines: the interpreters give the J of a yield loop its own instruction
 * (J_YIELD) and trace with their instructions; they run the loops that wait in
 * full. The block JIT sends the block at the head of either kind through its
 * dispatcher, which traces with the pure interpreter's step. It lets blocks
 * jump straight to it again while there is nothing to gain: until the next
 * event after a -1, and through all wakes of a time-sliced RSP task.
 * new_dynarec does not take the skip (nor count the loop's passes). */
#ifndef M64P_R4300_IDLE_YIELD_H
#define M64P_R4300_IDLE_YIELD_H

#include <stdint.h>

/* Instructions a traced turn may take (a branch and its slot are one). */
#define IDLE_YIELD_MAX_STEPS 1024
/* Distinct RDRAM words a traced turn may store to. */
#define IDLE_YIELD_MAX_STORES 256

/* Whether the J `jump` at `addr`, with `slot` in its delay slot, closes the
 * loop above when `head` and `head_slot` are the two words at addr - 8. The
 * four words must share one 4 KiB page. Inline so a decoder's analysis
 * needs no other part of the skip. */
static inline int idle_yield_form(uint32_t addr, uint32_t jump, uint32_t slot,
      uint32_t head, uint32_t head_slot)
{
   const uint32_t head_addr = addr - 8;
   const uint32_t jump_target = ((jump & UINT32_C(0x3FFFFFF)) << 2) | ((addr + 4) & UINT32_C(0xF0000000));
   const uint32_t call_target = ((head & UINT32_C(0x3FFFFFF)) << 2) | ((head_addr + 4) & UINT32_C(0xF0000000));

   if ((jump >> 26) != 2 || (head >> 26) != 3 || slot != 0 || head_slot != 0)
      return 0;
   if (jump_target != head_addr)
      return 0;
   /* One page: the J stays inside its block. */
   if ((addr & 0xFFF) < 8 || (addr & 0xFFF) == 0xFFC)
      return 0;
   /* A call into the loop itself is not the idle form. */
   if (call_target - head_addr < 16)
      return 0;
   return 1;
}

/* idle_yield_form with the words read from memory at addr - 8 ... addr + 4;
 * `addr` must be the address of the J being executed (so its page
 * translates). */
int idle_yield_jump_at(uint32_t addr, uint32_t jump);

/* Where the branch or J `op` at `addr` goes back to, if it may close a loop
 * that waits, else 0: from the head to the branch, through the functions it
 * calls, the loop stores nothing but registers on the stack, has no loop
 * inside, and makes no register from its own value of the turn before, so that
 * after a few turns each one repeats the last.
 *
 * It is a hint. It reads the code in a straight line, past forward branches,
 * when the block JIT compiles the branch, so it can be wrong both ways. The
 * trace decides: a wrong yes costs a traced turn now and then, a wrong no
 * leaves the loop running. */
uint32_t idle_wait_head(uint32_t addr, uint32_t op);

/* Called by an engine when it is at the head of such a loop: the interpreters
 * right after the J of a yield loop (with its delay slot and interrupt check),
 * the block JIT between two blocks. If PC is at `head`, runs one traced turn
 * with `step` and, when the turn qualifies, moves Count on by whole turns.
 * `step` executes the instruction at PC (a branch with its delay slot) and
 * returns 1, or executes nothing and returns 0 to end the trace. Returns with
 * PC wherever execution has got to: 1 when it ran anything, 0 when the engine
 * is to run the loop and ask again at its next turn, -1 when there is no use
 * in asking before the next event. */
int idle_yield_after_jump(uint32_t head, int (*step)(void));

/* 0 turns the skip off (PARALLEL_N64_IDLE_YIELD=0 at r4300_init). */
extern int idle_yield_enabled;

/* Nonzero while a turn is traced: memory/memory.h then reports every access. */
extern int idle_yield_tracing;
void idle_yield_trace_access(void (*handler)(void), unsigned size, int store);

/* Set by gen_interrupt and the exception paths (defined in interrupt.c); a
 * traced turn that sees it does not qualify. */
extern int idle_yield_disturbed;

/* Per session (cleared by idle_yield_init), never saved, and read by nothing
 * that emulates: the core logs them at unload. `entries` counts the passes
 * by the head of such a loop that follow an event, an exception or another
 * loop, i.e. the times execution settled into an idle loop. It is counted
 * with the skip off too. */
struct idle_yield_stats
{
   uint64_t entries;       /* times such a loop was entered */
   uint64_t probes;        /* turns traced */
   uint64_t qualified;     /* of those, turns that qualified */
   uint64_t skips;         /* times Count moved on */
   uint64_t turns;         /* turns skipped */
   uint64_t count;         /* Count skipped */
};
extern struct idle_yield_stats idle_yield_stats;

/* Reads PARALLEL_N64_IDLE_YIELD and clears the probe's memory of earlier
 * runs (r4300_init). */
void idle_yield_init(void);

#endif /* M64P_R4300_IDLE_YIELD_H */

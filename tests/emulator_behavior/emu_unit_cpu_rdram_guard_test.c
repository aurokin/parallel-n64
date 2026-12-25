/* Every RDRAM writer the CPU can drive is ordered against marked RDP input
 * (ri/rdram_guard.h) on every engine: the pure and cached interpreters and
 * the block JIT, whose inline accesses test the bank's handler and then the
 * page's flags. A store to CPU_HARNESS_HOOK marks a span, as the
 * renderer does when it accepts a command. The drain callback records the
 * watched word, which must still hold its old value: the write waits for the
 * drain. Stores that do not change marked bytes, and stores with nothing
 * marked, must not drain. CPU-started SP DMA, SI DMA and PI DMA are checked
 * the same way. */
#include <stdio.h>
#include <stdlib.h>

#include "support/cpu_harness.h"
#include "ri/rdram_guard.h"

#define CODE 0x00001000u
#define DATA 0x00110000u

/* Loads: an output mark stands for RDP work that will write the doubleword.
 * The scripted drain plays the GPU finishing it by writing `gpu_value`; a load
 * that waits sees that value, one that does not still sees zero. */
static uint32_t gpu_address, gpu_value;
static uint32_t gpu_address2, gpu_value2; /* a second word, for doubleword output */
static int mark_as_output;


static int failures;
static unsigned drains;
static uint32_t watch, seen;
static uint32_t mark_address, mark_length;

static void drain(void)
{
   ++drains;
   seen = cpu_harness_read_word(watch);
   if (gpu_address)
      cpu_harness_write_word(gpu_address, gpu_value);
   if (gpu_address2)
      cpu_harness_write_word(gpu_address2, gpu_value2);
}

static int reached(uint64_t timeline) { (void)timeline; return 0; }
static void wait_for(uint64_t timeline) { (void)timeline; drain(); }
static const struct rdram_guard_renderer renderer = { drain, reached, wait_for };

static void mark(void)
{
   if (mark_as_output)
      rdram_guard_mark_output(mark_address, mark_length);
   else
      rdram_guard_mark(mark_address, mark_length);
}

static uint32_t mips_load(unsigned op, unsigned rt, int16_t off, unsigned base)
{
   return mips_i(op, base, rt, (uint16_t)off);
}

/* Marks DATA..DATA+8 as RDP output (or input), loads with `op` into t4 and
 * stores t4 to DATA + 0x40, whose final value tells what the load saw. */
static void check_load(enum cpu_engine e, const char *name, unsigned op, int16_t offset,
      int output, unsigned want_drains, uint32_t want)
{
   struct mips_program p;
   int ran, ok;
   p.count = 0;
   emit(&p, mips_nop());
   emit_li(&p, S1, 0x80000000u | DATA);
   emit(&p, mips_lui(K1, CPU_HARNESS_HOOK >> 16));
   emit(&p, mips_sw(R0, 0, K1));
   emit(&p, mips_load(op, T4, offset, S1));
   emit(&p, mips_sw(T4, 0x40, S1));
   emit_stop(&p);
   drains = 0;
   watch = DATA;
   mark_address = DATA;
   mark_length = 8;
   mark_as_output = output;
   /* SW keeps the low word of a doubleword load: let the RDP write that one. */
   gpu_address = op == 0x37 ? DATA + 4 : DATA;
   gpu_value = 0x8badf00du;
   ran = cpu_harness_run(e, p.words, p.count, CODE);
   ok = ran && drains == want_drains && cpu_harness_read_word(DATA + 0x40) == want;
   printf("%s %-18s %s: drains=%u loaded=0x%08x\n", ok ? "ok  " : "FAIL",
         cpu_engine_names[e], name, drains, cpu_harness_read_word(DATA + 0x40));
   failures += !ok;
   rdram_guard_retire();
   mark_as_output = 0;
   gpu_address = 0;
}

/* After a store case: the drain ran before the store, so it saw the old
 * (zero) word. */
#define CHECK_SEEN(e, what) do { if (seen != 0) { printf("FAIL %-18s %s: drain saw %08x\n", cpu_engine_names[e], what, seen); ++failures; } } while (0)

static uint32_t mips_lwc1(unsigned ft, int16_t off, unsigned base) { return mips_i(0x31, base, ft, (uint16_t)off); }
static uint32_t mips_mtc1(unsigned rt, unsigned fs) { return (0x11u << 26) | (4u << 21) | (rt << 16) | (fs << 11); }
static uint32_t mips_mfc1(unsigned rt, unsigned fs) { return (0x11u << 26) | (rt << 16) | (fs << 11); }

/* LWC1 of pending RDP output waits like LW and writes only its register. In
 * FR=0 mode f0 and f1 are the two halves of one 64-bit register; the load
 * into f0 must leave f1 as it was. Stores f0 to DATA + 0x40, f1 to + 0x44. */
static void check_lwc1(enum cpu_engine e)
{
   struct mips_program p;
   int ran, ok;
   p.count = 0;
   emit(&p, mips_nop());
   emit(&p, mips_mfc0(T0, 12));               /* Status: CU1 on, FR off */
   emit_li(&p, T1, ~0x04000000u);
   emit(&p, mips_r(T0, T1, T0, 0, 0x24));     /* AND */
   emit(&p, mips_lui(T1, 0x2000));
   emit(&p, mips_or(T0, T0, T1));
   emit(&p, mips_mtc0(T0, 12));
   emit(&p, mips_nop());
   emit_li(&p, T2, 0x3fe6db6du);
   emit(&p, mips_mtc1(T2, 1));
   emit_li(&p, S1, 0x80000000u | DATA);
   emit(&p, mips_lui(K1, CPU_HARNESS_HOOK >> 16));
   emit(&p, mips_sw(R0, 0, K1));
   emit(&p, mips_lwc1(0, 0, S1));
   emit(&p, mips_mfc1(T4, 0));
   emit(&p, mips_sw(T4, 0x40, S1));
   emit(&p, mips_mfc1(T5, 1));
   emit(&p, mips_sw(T5, 0x44, S1));
   emit_stop(&p);
   drains = 0;
   watch = DATA;
   mark_address = DATA;
   mark_length = 8;
   mark_as_output = 1;
   gpu_address = DATA;
   gpu_value = 0x8badf00du;
   ran = cpu_harness_run(e, p.words, p.count, CODE);
   ok = ran && drains == 1 && cpu_harness_read_word(DATA + 0x40) == 0x8badf00du
      && cpu_harness_read_word(DATA + 0x44) == 0x3fe6db6du;
   printf("%s %-18s LWC1 of RDP output: drains=%u f0=0x%08x f1=0x%08x\n", ok ? "ok  " : "FAIL",
         cpu_engine_names[e], drains, cpu_harness_read_word(DATA + 0x40), cpu_harness_read_word(DATA + 0x44));
   failures += !ok;
   rdram_guard_retire();
   mark_as_output = 0;
   gpu_address = 0;
}

/* ---- FPU loads and stores ----
 * An inline LWC1, LDC1, SWC1 or SDC1 leaves its inline path for a marked
 * bank. Each case runs in FR=0 (singles pair up as halves
 * of a 64-bit register) and, where the instruction differs, FR=1. */
static uint32_t mips_ldc1(unsigned ft, int16_t off, unsigned base) { return mips_i(0x35, base, ft, (uint16_t)off); }
static uint32_t mips_swc1(unsigned ft, int16_t off, unsigned base) { return mips_i(0x39, base, ft, (uint16_t)off); }
static uint32_t mips_sdc1(unsigned ft, int16_t off, unsigned base) { return mips_i(0x3D, base, ft, (uint16_t)off); }
static uint32_t mips_dmtc1(unsigned rt, unsigned fs) { return (0x11u << 26) | (5u << 21) | (rt << 16) | (fs << 11); }
static uint32_t mips_dmfc1(unsigned rt, unsigned fs) { return (0x11u << 26) | (1u << 21) | (rt << 16) | (fs << 11); }
static uint32_t mips_dsll32(unsigned rd, unsigned rt, unsigned sa) { return mips_r(0, rt, rd, sa, 0x3C); }

#define STATUS_CU1 0x20000000u
#define STATUS_FR  0x04000000u
#define HI 0x8badf00du
#define LO 0x12345678u
#define SENTINEL 0x3fe6db6du

/* Kernel mode, interrupts off, CU1 on, FR as given. */
static void emit_fpu_mode(struct mips_program *p, int fr)
{
   emit_li(p, T0, 0x10000000u | STATUS_CU1 | (fr ? STATUS_FR : 0));
   emit(p, mips_mtc0(T0, 12));
   emit(p, mips_nop());
   emit(p, mips_nop());
}

/* Puts HI:LO in GPR `rd` as a 64-bit value (clobbers T3). */
static void emit_li64(struct mips_program *p, unsigned rd)
{
   emit_li(p, rd, HI);
   emit(p, mips_dsll32(rd, rd, 0));
   emit_li(p, T3, LO);
   emit(p, mips_dsll32(T3, T3, 0));
   emit(p, mips_r(0, T3, T3, 0, 0x3E)); /* DSRL32: zero-extend LO */
   emit(p, mips_or(rd, rd, T3));
}

static int run_fpu(enum cpu_engine e, const char *name, struct mips_program *p, int output,
      unsigned want_drains, const uint32_t *want, unsigned nwant)
{
   int ran, ok;
   unsigned i;
   drains = 0;
   watch = DATA;
   mark_address = DATA;
   mark_length = 8;
   mark_as_output = output;
   ran = cpu_harness_run(e, p->words, p->count, CODE);
   ok = ran && drains == want_drains;
   for (i = 0; i < nwant; ++i)
      ok = ok && cpu_harness_read_word(DATA + 0x40 + 4 * i) == want[i];
   printf("%s %-18s %s: drains=%u", ok ? "ok  " : "FAIL", cpu_engine_names[e], name, drains);
   for (i = 0; i < nwant; ++i)
      printf(" %08x", cpu_harness_read_word(DATA + 0x40 + 4 * i));
   printf("\n");
   failures += !ok;
   rdram_guard_retire();
   mark_as_output = 0;
   gpu_address = gpu_address2 = 0;
   return ok;
}

static void check_fpu(enum cpu_engine e)
{
   struct mips_program p;
   int fr;

   /* LDC1 of pending output waits and loads the RDP's doubleword; the next
    * register (the next pair in FR=0) keeps its value. Results: f2's high and
    * low words, then the neighbour's low word. */
   for (fr = 0; fr < 2; ++fr)
   {
      const uint32_t want[3] = { HI, LO, SENTINEL };
      p.count = 0;
      emit(&p, mips_nop());
      emit_fpu_mode(&p, fr);
      emit_li(&p, T2, SENTINEL);
      emit(&p, mips_mtc1(T2, fr ? 3 : 4));
      emit_li(&p, S1, 0x80000000u | DATA);
      emit(&p, mips_lui(K1, CPU_HARNESS_HOOK >> 16));
      emit(&p, mips_sw(R0, 0, K1));
      emit(&p, mips_ldc1(2, 0, S1));
      emit(&p, mips_dmfc1(T4, 2));
      emit(&p, mips_sd(T4, 0x40, S1));
      emit(&p, mips_mfc1(T5, fr ? 3 : 4));
      emit(&p, mips_sw(T5, 0x48, S1));
      emit_stop(&p);
      gpu_address = DATA; gpu_value = HI;
      gpu_address2 = DATA + 4; gpu_value2 = LO;
      if (fr)
         run_fpu(e, "LDC1 of RDP output, FR=1", &p, 1, 1, want, 3);
      else
      {
         /* In FR=0, DMFC1 of an even register reads the pair. */
         run_fpu(e, "LDC1 of RDP output, FR=0", &p, 1, 1, want, 3);
      }
   }

   /* SWC1 into a mark waits first; in FR=0 the odd register is the upper
    * half of the even one's 64 bits. Results: the stored word. */
   for (fr = 0; fr < 2; ++fr)
   {
      const uint32_t want[1] = { SENTINEL };
      p.count = 0;
      emit(&p, mips_nop());
      emit_fpu_mode(&p, fr);
      emit_li(&p, T2, SENTINEL);
      emit(&p, mips_mtc1(T2, 1));
      emit_li(&p, S1, 0x80000000u | DATA);
      emit(&p, mips_lui(K1, CPU_HARNESS_HOOK >> 16));
      emit(&p, mips_sw(R0, 0, K1));
      emit(&p, mips_swc1(1, 0, S1));
      emit(&p, mips_lw(T4, 0, S1));
      emit(&p, mips_sw(T4, 0x40, S1));
      emit_stop(&p);
      run_fpu(e, fr ? "SWC1 into a mark, FR=1" : "SWC1 of an odd register into a mark, FR=0",
            &p, 0, 1, want, 1);
      CHECK_SEEN(e, "SWC1 waited before writing");
   }

   /* SDC1 into a mark waits first and stores the register's 64 bits, high
    * word first. In FR=0 the pair is set with two MTC1s. */
   for (fr = 0; fr < 2; ++fr)
   {
      const uint32_t want[2] = { HI, LO };
      p.count = 0;
      emit(&p, mips_nop());
      emit_fpu_mode(&p, fr);
      if (fr)
      {
         emit_li64(&p, T2);
         emit(&p, mips_dmtc1(T2, 2));
      }
      else
      {
         emit_li(&p, T2, LO);
         emit(&p, mips_mtc1(T2, 2));
         emit_li(&p, T2, HI);
         emit(&p, mips_mtc1(T2, 3));
      }
      emit_li(&p, S1, 0x80000000u | DATA);
      emit(&p, mips_lui(K1, CPU_HARNESS_HOOK >> 16));
      emit(&p, mips_sw(R0, 0, K1));
      emit(&p, mips_sdc1(2, 0, S1));
      emit(&p, mips_ld(T4, 0, S1));
      emit(&p, mips_sd(T4, 0x40, S1));
      emit_stop(&p);
      run_fpu(e, fr ? "SDC1 into a mark, FR=1" : "SDC1 into a mark, FR=0", &p, 0, 1, want, 2);
      CHECK_SEEN(e, "SDC1 waited before writing");
   }
}

/* An FPU load or store that raises a TLB refill exception changes neither its
 * register (nor, in FR=0, the other half) nor memory. A handler at the refill
 * vector counts the exception in T9 and returns past the instruction.
 * Results: f0, f1, f2, f3 and the exception count. */
static void check_fpu_exceptions(enum cpu_engine e)
{
   static const uint32_t handler[] = {
      0x401a7000u, /* mfc0 k0, EPC */
      0x275a0004u, /* addiu k0, k0, 4 */
      0x409a7000u, /* mtc0 k0, EPC */
      0x27390001u, /* addiu t9, t9, 1 */
      0x00000000u,
      0x42000018u, /* eret */
   };
   const uint32_t want[5] = { SENTINEL, SENTINEL + 1, SENTINEL + 2, SENTINEL + 3, 4 };
   struct mips_program p;
   unsigned f;
   p.count = 0;
   emit(&p, mips_nop());
   emit_fpu_mode(&p, 0);
   for (f = 0; f < 4; ++f)
   {
      emit_li(&p, T2, SENTINEL + f);
      emit(&p, mips_mtc1(T2, f));
   }
   emit(&p, mips_or(T9, R0, R0));
   emit_li(&p, S3, 0x00400000u); /* kuseg, no TLB entry */
   emit(&p, mips_lwc1(0, 0, S3));
   emit(&p, mips_ldc1(2, 0, S3));
   emit(&p, mips_swc1(0, 0, S3));
   emit(&p, mips_sdc1(2, 0, S3));
   emit_li(&p, S1, 0x80000000u | DATA);
   for (f = 0; f < 4; ++f)
   {
      emit(&p, mips_mfc1(T4, f));
      emit(&p, mips_sw(T4, (int16_t)(0x40 + 4 * f), S1));
   }
   emit(&p, mips_sw(T9, 0x50, S1));
   emit_stop(&p);
   cpu_harness_load(0, handler, sizeof(handler) / sizeof(handler[0]));
   cpu_harness_load(0x180, handler, sizeof(handler) / sizeof(handler[0]));
   run_fpu(e, "FPU loads and stores that raise TLB refill", &p, 0, 0, want, 5);
}

/* A DMA reading RDRAM: SP (RDRAM to DMEM, then loaded back), SI (RDRAM to
 * PIF RAM) and PI (RDRAM to the cartridge side) wait for output in their source span. */
static void check_dma_read(enum cpu_engine e, const char *name, int kind, uint32_t source, unsigned want_drains)
{
   struct mips_program p;
   int ran, ok;
   p.count = 0;
   emit(&p, mips_nop());
   emit(&p, mips_lui(K1, CPU_HARNESS_HOOK >> 16));
   emit(&p, mips_sw(R0, 0, K1));
   if (kind == 0)
   {
      emit_li(&p, T0, 0xA4040000u);
      emit(&p, mips_sw(R0, 0, T0));          /* SP_MEM_ADDR = DMEM 0 */
      emit_li(&p, T4, source);
      emit(&p, mips_sw(T4, 4, T0));          /* SP_DRAM_ADDR */
      emit_li(&p, T4, 7);
      emit(&p, mips_sw(T4, 8, T0));          /* SP_RD_LEN: 8 bytes RDRAM -> DMEM */
      emit_li(&p, T0, 0xA4000000u);
      emit(&p, mips_lw(T4, 0, T0));
      emit_li(&p, S1, 0x80000000u | DATA);
      emit(&p, mips_sw(T4, 0x40, S1));
   }
   else if (kind == 1)
   {
      emit_li(&p, T0, 0xA4800000u);
      emit_li(&p, T4, source);
      emit(&p, mips_sw(T4, 0, T0));          /* SI_DRAM_ADDR */
      emit_li(&p, T4, 0x1FC007C0u);
      emit(&p, mips_sw(T4, 0x10, T0));       /* SI_PIF_ADDR_WR64B: RDRAM -> PIF */
   }
   else
   {
      emit_li(&p, T0, 0xA4600000u);
      emit_li(&p, T4, source);
      emit(&p, mips_sw(T4, 0, T0));          /* PI_DRAM_ADDR */
      emit_li(&p, T4, 0x05000400u);
      emit(&p, mips_sw(T4, 4, T0));          /* PI_CART_ADDR: 64DD sector buffer */
      emit_li(&p, T4, 7);
      emit(&p, mips_sw(T4, 8, T0));          /* PI_RD_LEN: RDRAM -> cartridge */
   }
   emit_stop(&p);
   drains = 0;
   watch = DATA;
   mark_address = DATA;
   mark_length = 8;
   mark_as_output = 1;
   gpu_address = DATA;
   gpu_value = 0x8badf00du;
   ran = cpu_harness_run(e, p.words, p.count, CODE);
   ok = ran && drains == want_drains
      && (kind != 0 || cpu_harness_read_word(DATA + 0x40) == (want_drains ? gpu_value : 0));
   printf("%s %-18s %s: drains=%u\n", ok ? "ok  " : "FAIL", cpu_engine_names[e], name, drains);
   failures += !ok;
   rdram_guard_retire();
   mark_as_output = 0;
   gpu_address = 0;
}

struct expect
{
   unsigned drains;
   uint32_t seen;   /* watched word at the drain */
   uint32_t final;  /* watched word afterwards; ANY_NONZERO where only a change matters */
};

#define ANY_NONZERO 0xffffffffu
/* The harness ROM's first word as a cartridge DMA delivers it to RDRAM. */
#define ROM_WORD0 0x40123780u

static void check(enum cpu_engine e, const char *name, const struct mips_program *p,
      uint32_t span_address, uint32_t span_length, uint32_t watched, struct expect want)
{
   int ran, ok;
   drains = 0;
   seen = 0x5a5a5a5au;
   watch = watched;
   mark_address = span_address;
   mark_length = span_length;
   ran = cpu_harness_run(e, p->words, p->count, CODE);
   ok = ran && drains == want.drains && (!want.drains || seen == want.seen)
      && (want.final == ANY_NONZERO ? cpu_harness_read_word(watched) != 0
                                    : cpu_harness_read_word(watched) == want.final);
   printf("%s %-18s %s: drains=%u seen=0x%08x final=0x%08x\n", ok ? "ok  " : "FAIL",
         cpu_engine_names[e], name, drains, seen, cpu_harness_read_word(watched));
   failures += !ok;
   /* A mark no write needed stays outstanding; the renderer would retire it. */
   rdram_guard_retire();
}

/* Program prologue: s1 = kseg0 DATA, s2 = kseg1 DATA, t2 and t3 = values to
 * store, then (when `marked`) the hook store that marks the span. */
static void begin(struct mips_program *p, int marked)
{
   p->count = 0;
   emit(p, mips_nop());
   emit_li(p, S1, 0x80000000u | DATA);
   emit_li(p, S2, 0xA0000000u | DATA);
   emit_li(p, T2, 0xcafef00du);
   emit_li(p, T3, 0x00000000u);
   if (marked)
   {
      emit(p, mips_lui(K1, CPU_HARNESS_HOOK >> 16));
      emit(p, mips_sw(R0, 0, K1));
   }
}

static void renderer_read(const char *name, int output, int closed, uint32_t address, unsigned want)
{
   int ok;
   drains = 0;
   if (output)
      rdram_guard_mark_output(DATA, 8);
   else
      rdram_guard_mark(DATA, 8);
   if (closed)
      rdram_guard_close_epoch(1);
   rdram_guard_before_renderer_read(address, 8);
   ok = drains == want && rdram_guard_overlaps(DATA, 8) == !want;
   printf("%s renderer read of %s: waits=%u\n", ok ? "ok  " : "FAIL", name, drains);
   failures += !ok;
   rdram_guard_retire();
}

/* The renderer reads RDRAM in the middle of a command: it waits for output of
 * the closed list, and must not wait for the list it is working on. */
static void check_renderer_read(void)
{
   renderer_read("the closed list's output", 1, 1, DATA, 1);
   renderer_read("memory beside it", 1, 1, DATA + 8, 0);
   renderer_read("the closed list's input", 0, 1, DATA, 0);
   renderer_read("the open list's output", 1, 0, DATA, 0);
}

/* TLB entry 1 maps the 4 KiB page at `va` (an even page) to `pa`. Uses T0. */
static void emit_map_page(struct mips_program *p, uint32_t va, uint32_t pa)
{
   emit(p, mips_mtc0(R0, 5));                 /* PageMask */
   emit_li(p, T0, ((pa >> 12) << 6) | 7);     /* D, V, G */
   emit(p, mips_mtc0(T0, 2));                 /* EntryLo0 */
   emit_li(p, T0, 1);                         /* G only */
   emit(p, mips_mtc0(T0, 3));                 /* EntryLo1 */
   emit_li(p, T0, 1);
   emit(p, mips_mtc0(T0, 0));                 /* Index */
   emit_li(p, T0, va);
   emit(p, mips_mtc0(T0, 10));                /* EntryHi */
   emit(p, mips_tlbwi());
}

/* A kuseg address whose low 23 bits name marked RDRAM still goes through the
 * TLB while the guard is busy and MI repeat mode is set. Here kuseg 0x20110000 maps to physical 0x120000, and each
 * store, made with the guard busy and repeat mode set, must write only there
 * (a TLB-mapped store does not repeat) and leave physical 0x110000 alone. */
#define KUSEG_VA     0x20110000u
#define KUSEG_TARGET 0x00120000u
#define KUSEG_ALIAS  0x00110000u

static void check_kuseg_store_while_busy(enum cpu_engine e, const char *name, unsigned op,
      uint32_t want_word, uint32_t want_word2)
{
   struct mips_program p;
   int ran, ok;
   uint32_t at_target, at_target2, at_alias, at_alias2;

   p.count = 0;
   emit(&p, mips_nop());
   emit_map_page(&p, KUSEG_VA, KUSEG_TARGET);
   /* Mark 8 bytes elsewhere: the guard is busy, the store is not into it. */
   emit(&p, mips_lui(K1, CPU_HARNESS_HOOK >> 16));
   emit(&p, mips_sw(R0, 0, K1));
   /* MI_MODE: set repeat mode, count 8. */
   emit_li(&p, T0, 0xA4300000u);
   emit(&p, mips_ori(T1, R0, 0x100 | 7));
   emit(&p, mips_sw(T1, 0, T0));
   emit_li(&p, T2, 0xcafef00du);
   emit(&p, mips_dsll32(T2, T2, 0));
   emit_li(&p, T3, 0x12345678u);
   emit(&p, mips_or(T2, T2, T3));                       /* t2 = 0xcafef00d12345678 */
   emit_li(&p, S1, KUSEG_VA);
   emit(&p, mips_i(op, S1, T2, 0));
   emit_stop(&p);

   drains = 0;
   watch = DATA + 0x30000;
   mark_address = DATA + 0x30000;
   mark_length = 8;
   ran = cpu_harness_run(e, p.words, p.count, CODE);
   at_target = cpu_harness_read_word(KUSEG_TARGET);
   at_target2 = cpu_harness_read_word(KUSEG_TARGET + 4);
   at_alias = cpu_harness_read_word(KUSEG_ALIAS);
   at_alias2 = cpu_harness_read_word(KUSEG_ALIAS + 4);
   ok = ran && drains == 0 && at_target == want_word && at_target2 == want_word2
      && at_alias == 0 && at_alias2 == 0;
   printf("%s %-18s %s to kuseg, repeat set, guard busy: mapped=%08x %08x alias=%08x %08x\n",
         ok ? "ok  " : "FAIL", cpu_engine_names[e], name, at_target, at_target2, at_alias, at_alias2);
   failures += !ok;
   rdram_guard_retire();
}

/* The other half of the same gate: with the guard busy and repeat mode set, a
 * kseg1 SD to an unmarked page masks to 0xA0000000, matching neither the tag
 * nor 0x80000000, so it reaches the handler and repeats to 16 bytes. Taking
 * the page check instead would store inline and write only 8. */
static void check_kseg1_repeat_while_busy(enum cpu_engine e)
{
   struct mips_program p;
   int ran, ok;
   uint32_t words[5];
   unsigned i;

   begin(&p, 1);
   emit_li(&p, T0, 0xA4300000u);
   emit(&p, mips_ori(T1, R0, 0x100 | 15));
   emit(&p, mips_sw(T1, 0, T0));
   emit_li(&p, S3, 0xA0000000u | (DATA + 0x20000));
   emit(&p, mips_sd(T2, 0, S3));                       /* 0xffffffff_cafef00d */
   emit_stop(&p);

   drains = 0;
   watch = DATA;
   mark_address = DATA;
   mark_length = 8;
   ran = cpu_harness_run(e, p.words, p.count, CODE);
   for (i = 0; i < 5; ++i)
      words[i] = cpu_harness_read_word(DATA + 0x20000 + 4 * i);
   ok = ran && drains == 0;
   for (i = 0; i < 4; ++i)
      ok = ok && words[i] == ((i & 1) ? 0xcafef00du : 0xffffffffu);
   ok = ok && words[4] == 0;
   printf("%s %-18s kseg1 SD, repeat set, guard busy: %08x %08x %08x %08x %08x\n",
         ok ? "ok  " : "FAIL", cpu_engine_names[e], words[0], words[1], words[2], words[3], words[4]);
   failures += !ok;
   rdram_guard_retire();
}

/* Instruction fetch reads RDRAM too. A routine lies in pending RDP output;
 * calling it must wait and run what the RDP leaves there. With `warm` the CPU
 * has already run it, so decoded or compiled code of the old bytes exists.
 * `beside` marks the next page instead: no wait, the old code. `lead` NOPs
 * come before the pending words: an engine that decodes ahead must order all
 * it decodes, not only the words at the entry. */
static void check_fetch(enum cpu_engine e, const char *name, int warm, int beside, unsigned lead)
{
   const uint32_t start = 0x00120000u, entry = 0x80000000u | start, routine = start + 4 * lead;
   const uint32_t want = beside ? 1 : 2;
   struct mips_program p;
   int ran, ok;
   p.count = 0;
   emit(&p, mips_nop());
   emit_li(&p, S1, 0x80000000u | DATA);
   emit_li(&p, T0, entry);
   if (lead)
      emit(&p, mips_addiu(T0, T0, (int16_t)(4 * lead)));
   emit_li(&p, T1, mips_addiu(T4, R0, 1));
   emit(&p, mips_sw(T1, 0, T0));
   emit_li(&p, T1, mips_jr(RA));
   emit(&p, mips_sw(T1, 4, T0));
   emit(&p, mips_sw(R0, 8, T0));
   emit(&p, mips_sw(R0, 12, T0));
   if (warm)
   {
      emit(&p, mips_jal(entry));
      emit(&p, mips_nop());
   }
   emit(&p, mips_lui(K1, CPU_HARNESS_HOOK >> 16));
   emit(&p, mips_sw(R0, 0, K1));
   emit(&p, mips_jal(entry));
   emit(&p, mips_nop());
   emit(&p, mips_sw(T4, 0x40, S1));
   emit_stop(&p);
   drains = 0;
   watch = routine;
   mark_address = beside ? routine + 0x1000 : routine;
   mark_length = 8;
   mark_as_output = 1;
   gpu_address = routine;
   gpu_value = mips_addiu(T4, R0, 2);
   ran = cpu_harness_run(e, p.words, p.count, CODE);
   ok = ran && drains == (beside ? 0 : 1) && cpu_harness_read_word(DATA + 0x40) == want;
   printf("%s %-18s %s: drains=%u ran version %u\n", ok ? "ok  " : "FAIL",
         cpu_engine_names[e], name, drains, cpu_harness_read_word(DATA + 0x40));
   failures += !ok;
   rdram_guard_retire();
   mark_as_output = 0;
   gpu_address = 0;
}

/* Games keep their data beside their pictures, so banks with a mark see
 * thousands of accesses a frame to other pages. The block JIT must make those
 * inline: none may reach the guard's handlers. The interpreters always do. */
static void check_page_beside_mark(enum cpu_engine e, const char *name, uint32_t segment)
{
   const int inline_engine = e == ENGINE_PURE && getenv("CPU_HARNESS_PURE_AS_BLOCK_JIT") != NULL;
   enum { ROUNDS = 32, PAGE = 0x2000 };
   struct rdram_guard_stats before, after;
   struct mips_program p;
   uint64_t checks;
   int ran, ok;
   unsigned loop;

   begin(&p, 1);
   if (segment < 0x80000000u)
      emit_map_page(&p, segment | (DATA + PAGE), DATA + PAGE);
   emit_li(&p, S3, segment | (DATA + PAGE));
   emit(&p, mips_ori(T5, R0, ROUNDS));
   loop = p.count;
   emit(&p, mips_sw(T2, 0, S3));
   emit(&p, mips_lw(T4, 0, S3));
   emit(&p, mips_sd(T4, 8, S3));
   emit(&p, mips_ld(T4, 8, S3));
   emit(&p, mips_sh(T4, 0x10, S3));
   emit(&p, mips_load(0x25, T4, 0x10, S3));           /* LHU */
   emit(&p, mips_sb(T4, 0x14, S3));
   emit(&p, mips_load(0x24, T4, 0x14, S3));           /* LBU */
   emit(&p, mips_swl(T4, 0x18, S3));
   emit(&p, mips_lwr(T4, 0x1b, S3));
   emit(&p, mips_addiu(T5, T5, -1));
   emit(&p, mips_bne(T5, R0, (int16_t)(loop - p.count - 1)));
   emit(&p, mips_sw(T4, 0x1c, S3));
   emit(&p, mips_lw(T4, 0x1c, S3));
   emit(&p, mips_sw(T4, 0x20, S3));
   emit_stop(&p);

   drains = 0;
   watch = DATA;
   mark_address = DATA;
   mark_length = 8;
   mark_as_output = 1;
   rdram_guard_get_stats(&before);
   ran = cpu_harness_run(e, p.words, p.count, CODE);
   rdram_guard_get_stats(&after);
   checks = after.cpu_checks - before.cpu_checks;
   ok = ran && drains == 0 && cpu_harness_read_word(DATA + PAGE) == 0xcafef00du
      && cpu_harness_read_word(DATA + PAGE + 0x0c) == 0xcafef00du
      && cpu_harness_read_word(DATA + PAGE + 0x10) == 0xf00d0000u
      && cpu_harness_read_word(DATA + PAGE + 0x20) == 0x0000000du
      && (inline_engine ? checks == 0 : checks >= ROUNDS);
   printf("%s %-18s %s page beside a mark: drains=%u checks=%u\n", ok ? "ok  " : "FAIL",
         cpu_engine_names[e], name, drains, (unsigned)checks);
   failures += !ok;
   rdram_guard_retire();
   mark_as_output = 0;
}

int main(void)
{
   struct mips_program p;
   enum cpu_engine e;
   const struct expect waits = { 1, 0, 0xcafef00du };
   const struct expect waits_byte = { 1, 0, 0x0d000000u };
   const struct expect waits_half = { 1, 0, 0x0000f00du };
   const struct expect none_zero = { 0, 0, 0 };
   const struct expect none_store = { 0, 0, 0xcafef00du };

   setvbuf(stdout, NULL, _IONBF, 0);
   rdram_guard_set_enabled(1);
   rdram_guard_set_renderer(&renderer);
   cpu_harness_set_hook(mark);

   check_renderer_read();

   for (e = ENGINE_PURE; e <= ENGINE_CACHED; ++e)
   {
      /* Loads of pending RDP output wait and see the RDP's result; loads of
       * RDP input, or beside the output, do not wait. */
      check_load(e, "LW of RDP output", 0x23, 0, 1, 1, 0x8badf00du);
      check_load(e, "LWU of RDP output", 0x27, 0, 1, 1, 0x8badf00du);
      check_load(e, "LB of RDP output", 0x20, 0, 1, 1, 0xffffff8bu);
      check_load(e, "LBU of RDP output", 0x24, 3, 1, 1, 0x0du);
      check_load(e, "LH of RDP output", 0x21, 0, 1, 1, 0xffff8badu);
      check_load(e, "LHU of RDP output", 0x25, 2, 1, 1, 0xf00du);
      check_load(e, "LD of RDP output", 0x37, 0, 1, 1, 0x8badf00du);
      check_load(e, "LWL of RDP output", 0x22, 0, 1, 1, 0x8badf00du);
      check_lwc1(e);
      check_fpu(e);
      check_fpu_exceptions(e);
      check_load(e, "LW of RDP input", 0x23, 0, 0, 0, 0);
      check_load(e, "LW beside RDP output", 0x23, 8, 1, 0, 0);
      check_fetch(e, "fetch of RDP output", 0, 0, 0);
      check_fetch(e, "fetch of a routine whose end is RDP output", 0, 0, 8);
      check_fetch(e, "fetch of RDP output already decoded", 1, 0, 0);
      check_fetch(e, "fetch a page beside RDP output", 1, 1, 0);
      check_dma_read(e, "SP DMA from RDP output", 0, DATA, 1);
      check_dma_read(e, "SP DMA beside RDP output", 0, DATA + 8, 0);
      check_dma_read(e, "SI DMA from RDP output", 1, DATA, 1);
      check_dma_read(e, "PI DMA from RDP output", 2, DATA, 1);

      check_kuseg_store_while_busy(e, "SB", 0x28, 0x78000000u, 0);
      check_kuseg_store_while_busy(e, "SH", 0x29, 0x56780000u, 0);
      check_kuseg_store_while_busy(e, "SW", 0x2B, 0x12345678u, 0);
      check_kuseg_store_while_busy(e, "SD", 0x3F, 0xcafef00du, 0x12345678u);
      check_kseg1_repeat_while_busy(e);
      check_page_beside_mark(e, "kseg0", 0x80000000u);
      check_page_beside_mark(e, "kseg1", 0xA0000000u);
      check_page_beside_mark(e, "mapped", 0x20000000u);

      begin(&p, 1);
      emit_map_page(&p, KUSEG_VA, DATA);
      emit_li(&p, S3, KUSEG_VA);
      emit(&p, mips_sw(T2, 0, S3));
      emit_stop(&p);
      check(e, "SW through the TLB", &p, DATA, 8, DATA, waits);

      begin(&p, 1);
      emit(&p, mips_sw(T2, 0, S1));
      emit_stop(&p);
      check(e, "SW into a marked doubleword", &p, DATA, 8, DATA, waits);

      begin(&p, 1);
      emit(&p, mips_sw(T2, 0, S2));
      emit_stop(&p);
      check(e, "SW through kseg1", &p, DATA, 8, DATA, waits);

      /* MI repeat mode: a kseg1 SW fills count + 1 bytes from its doubleword,
       * wrapping within the 2 KiB row. Marked bytes outside the store's own
       * four must wait too, in the row's first part and after the wrap. */
      begin(&p, 1);
      emit_li(&p, T0, 0xA4300000u);
      emit(&p, mips_ori(T1, R0, 0x100 | 15));          /* repeat, 16 bytes */
      emit(&p, mips_sw(T1, 0, T0));
      emit(&p, mips_sw(T2, 0, S2));
      emit_stop(&p);
      check(e, "repeated SW over a mark beyond its bytes", &p, DATA + 8, 8, DATA + 8, waits);

      begin(&p, 1);
      emit_li(&p, T0, 0xA4300000u);
      emit(&p, mips_ori(T1, R0, 0x100 | 15));
      emit(&p, mips_sw(T1, 0, T0));
      emit(&p, mips_sw(T2, 0x7F8, S2));                /* fills 0x7F8-0x7FF, then 0x000-0x007 */
      emit_stop(&p);
      check(e, "repeated SW wrapping onto a mark", &p, DATA, 8, DATA, waits);

      begin(&p, 1);
      emit(&p, mips_sb(T2, 0, S1));
      emit_stop(&p);
      check(e, "SB into a mark", &p, DATA, 8, DATA, waits_byte);

      begin(&p, 1);
      emit(&p, mips_sh(T2, 2, S1));
      emit_stop(&p);
      check(e, "SH into a mark", &p, DATA, 8, DATA, waits_half);

      begin(&p, 1);
      emit(&p, mips_dadd(T4, T2, R0));
      emit(&p, mips_sd(T4, 0, S1));
      emit_stop(&p);
      check(e, "SD into a mark", &p, DATA + 4, 4, DATA + 4, waits);

      begin(&p, 1);
      emit(&p, mips_swl(T2, 0, S1));
      emit_stop(&p);
      check(e, "SWL into a mark", &p, DATA, 8, DATA, waits);

      begin(&p, 1);
      emit(&p, mips_sw(T3, 0, S1));
      emit_stop(&p);
      check(e, "SW of the same bytes", &p, DATA, 8, DATA, none_zero);

      begin(&p, 1);
      emit(&p, mips_sw(T2, 8, S1));
      emit_stop(&p);
      check(e, "SW beside the mark", &p, DATA, 8, DATA + 8, none_store);

      begin(&p, 1);
      emit(&p, mips_sw(T2, 0x1000, S1));
      emit_stop(&p);
      check(e, "SW to another page", &p, DATA, 8, DATA + 0x1000, none_store);

      begin(&p, 0);
      emit(&p, mips_sw(T2, 0, S1));
      emit_stop(&p);
      check(e, "SW with nothing marked", &p, DATA, 8, DATA, none_store);

      /* The first store drains and retires; the second runs unguarded. */
      begin(&p, 1);
      emit(&p, mips_sw(T2, 0, S1));
      emit(&p, mips_sw(T3, 0, S1));
      emit(&p, mips_sw(T2, 0, S1));
      emit_stop(&p);
      check(e, "SW again after the drain", &p, DATA, 8, DATA, waits);

      /* CPU-started SP DMA, 8 bytes of DMEM to RDRAM. */
      begin(&p, 1);
      emit_li(&p, T0, 0xA4000000u);
      emit(&p, mips_sw(T2, 0, T0));
      emit_li(&p, T0, 0xA4040000u);
      emit(&p, mips_sw(R0, 0, T0));
      emit_li(&p, T4, DATA);
      emit(&p, mips_sw(T4, 4, T0));
      emit_li(&p, T4, 7);
      emit(&p, mips_sw(T4, 0xC, T0));
      emit_stop(&p);
      check(e, "SP DMA into a mark", &p, DATA, 8, DATA, waits);

      /* SI DMA, 64 bytes of PIF RAM (all zero) to RDRAM over a written word. */
      begin(&p, 0);
      emit(&p, mips_sw(T2, 0x20, S1));
      emit(&p, mips_lui(K1, CPU_HARNESS_HOOK >> 16));
      emit(&p, mips_sw(R0, 0, K1));
      emit_li(&p, T0, 0xA4800000u);
      emit_li(&p, T4, DATA);
      emit(&p, mips_sw(T4, 0, T0));
      emit_li(&p, T4, 0x1FC007C0u);
      emit(&p, mips_sw(T4, 4, T0));
      emit_stop(&p);
      {
         const struct expect si = { 1, 0xcafef00du, 0 };
         check(e, "SI DMA into a mark", &p, DATA + 0x20, 8, DATA + 0x20, si);
      }

      /* PI DMA of the harness ROM's first eight bytes over a written word
       * inside the mark, and over one beside it. */
      begin(&p, 0);
      emit(&p, mips_sw(T2, 0, S1));
      emit(&p, mips_lui(K1, CPU_HARNESS_HOOK >> 16));
      emit(&p, mips_sw(R0, 0, K1));
      emit_li(&p, T0, 0xA4600000u);
      emit_li(&p, T4, DATA);
      emit(&p, mips_sw(T4, 0, T0));
      emit_li(&p, T4, 0x10000000u);
      emit(&p, mips_sw(T4, 4, T0));
      emit_li(&p, T4, 7);
      emit(&p, mips_sw(T4, 0xC, T0));
      emit_stop(&p);
      {
         const struct expect pi = { 1, 0xcafef00du, ROM_WORD0 };
         check(e, "PI DMA into a mark", &p, DATA, 8, DATA, pi);
      }
      {
         struct mips_program q;
         begin(&q, 0);
         emit(&q, mips_sw(T2, 0x100, S1));
         emit(&q, mips_lui(K1, CPU_HARNESS_HOOK >> 16));
         emit(&q, mips_sw(R0, 0, K1));
         emit_li(&q, T0, 0xA4600000u);
         emit_li(&q, T4, DATA + 0x100);
         emit(&q, mips_sw(T4, 0, T0));
         emit_li(&q, T4, 0x10000000u);
         emit(&q, mips_sw(T4, 4, T0));
         emit_li(&q, T4, 7);
         emit(&q, mips_sw(T4, 0xC, T0));
         emit_stop(&q);
         {
            const struct expect beside = { 0, 0, ROM_WORD0 };
            check(e, "PI DMA beside a mark", &q, DATA, 8, DATA + 0x100, beside);
         }
      }
   }
   return failures ? 1 : 0;
}

/* MI repeat mode on every harness engine (m64p_memory.c, write_rdram_repeat).
 * With MI_MODE's repeat bit set, the next uncached CPU store to RDRAM fills
 * the bytes from its address up to its 8-byte aligned doubleword plus the
 * count plus one, each byte taking its lane of the store's bus data, wrapping
 * within the 2 KiB row, and repeat mode then clears itself. The expected
 * bytes restate the nemu64-test "MI Repeat" sub-tests (SB, SH, SW, SD,
 * Wrap2KiB). Also checked: a cached store leaves repeat mode set, the
 * recompiler keeps its inline store while repeat mode is clear and leaves it
 * while it is set, and a savestate carries repeat mode both ways. */
#include <stdio.h>
#include <string.h>

#include "support/cpu_harness.h"
#include "main/device.h"
#include "main/main.h"
#include "main/savestates.h"
#include "memory/memory.h"
#include "r4300/cached_interp.h"
#include "r4300/mi_controller.h"
#include "r4300/r4300_core.h"
#include "ri/rdram_guard.h"

#define CODE 0x00001000u
#define BUF 0x00100000u        /* physical; buffers of 256 bytes from here */
#define ROW 0x00110000u        /* physical, 2 KiB aligned, for the wrap */
#define KSEG0 0x80000000u
#define KSEG1 0xA0000000u
#define MI_MODE 0xA4300000u
#define VALUE UINT64_C(0x123456789ABCDEF1)
#define SET_REPEAT 0x100u

static const unsigned lengths[] = { 1, 2, 3, 4, 5, 7, 8, 9, 15, 16, 17, 31, 32, 33, 64, 100, 127, 128 };
#define LENGTHS (sizeof(lengths) / sizeof(lengths[0]))

static int failures;

static uint8_t rdram_byte(uint32_t physical)
{
   return (uint8_t)(cpu_harness_read_word(physical & ~3u) >> (24 - 8 * (physical & 3)));
}

static uint32_t store_op(unsigned size)
{
   return size == 1 ? 0x28 : size == 2 ? 0x29 : size == 4 ? 0x2B : 0x3F;
}

/* Fills [physical, physical + bytes) with 0xFF through kseg0 stores. */
static void emit_fill(struct mips_program *p, uint32_t physical, uint32_t bytes)
{
   size_t loop;
   emit_li(p, T4, KSEG0 | physical);
   emit_li(p, T5, KSEG0 | (physical + bytes));
   emit(p, mips_addiu(T6, R0, -1));
   loop = emit(p, mips_sw(T6, 0, T4));
   emit(p, mips_addiu(T4, T4, 4));
   emit(p, mips_bne(T4, T5, (int16_t)(loop - p->count - 1)));
   emit(p, mips_nop());
}

static void emit_arm(struct mips_program *p, unsigned count)
{
   emit(p, mips_ori(T0, R0, (uint16_t)(SET_REPEAT | (count - 1))));
   emit(p, mips_sw(T0, 0, S7));
}

static void emit_prologue(struct mips_program *p)
{
   p->count = 0;
   emit_li(p, S7, MI_MODE);
   cpu_harness_set_gpr(T2, VALUE);
}

/* The byte a repeated store of `size` at buffer offset `start` leaves at
 * offset `x` (buffers are 256-byte aligned, so offsets have the addresses'
 * lanes), or 0xFF where it writes nothing. */
static uint8_t expected_byte(unsigned size, uint32_t start, uint32_t length, uint32_t x)
{
   const uint32_t end = (start & ~7u) + length;
   uint32_t bus;
   if (x < start || x >= end)
      return 0xFF;
   if (size == 8)
      return (uint8_t)(VALUE >> (56 - 8 * (x & 7)));
   bus = (uint32_t)(VALUE << (8 * (4 - size - (start & 3))));
   return (uint8_t)(bus >> (24 - 8 * (x & 3)));
}

/* Every start from 0 to 16 in steps of the store size, with every length. */
static void check_lengths(enum cpu_engine e, unsigned size)
{
   struct mips_program p;
   uint32_t start, cases = 0, bad = 0;
   size_t l;

   emit_prologue(&p);
   for (start = 0; start <= 16; start += size)
      cases += LENGTHS;
   emit_fill(&p, BUF, cases * 256);
   cases = 0;
   for (start = 0; start <= 16; start += size)
      for (l = 0; l < LENGTHS; ++l, ++cases) {
         emit_arm(&p, lengths[l]);
         emit_li(&p, T1, KSEG1 | (BUF + cases * 256 + start));
         emit(&p, mips_i(store_op(size), T1, T2, 0));
      }
   emit_stop(&p);

   if (!cpu_harness_run(e, p.words, p.count, CODE)) {
      printf("FAIL %-18s size %u: program did not stop\n", cpu_engine_names[e], size);
      failures++;
      return;
   }
   cases = 0;
   for (start = 0; start <= 16; start += size)
      for (l = 0; l < LENGTHS; ++l, ++cases) {
         uint32_t x;
         for (x = 0; x < 256; ++x) {
            const uint8_t got = rdram_byte(BUF + cases * 256 + x);
            const uint8_t want = expected_byte(size, start, lengths[l], x);
            if (got != want) {
               if (bad++ < 4)
                  printf("FAIL %-18s size %u start %u length %u: byte %u is %02x, want %02x\n",
                         cpu_engine_names[e], size, start, lengths[l], x, got, want);
               break;
            }
         }
      }
   if (bad)
      failures++;
   printf("%s %-18s size %u: %u cases, %u wrong\n", bad ? "FAIL" : "ok  ",
          cpu_engine_names[e], size, cases, bad);
}

/* An SD of zero 8 bytes before the end of a row with count 128 writes those
 * 8 bytes and the first 120 of the same row (nemu64-test Wrap2KiB). */
static void check_wrap(enum cpu_engine e)
{
   struct mips_program p;
   uint32_t x, bad = 0;

   emit_prologue(&p);
   emit_fill(&p, ROW, 0x1000);
   emit_arm(&p, 128);
   emit_li(&p, T1, KSEG1 | (ROW + 0x7F8));
   emit(&p, mips_sd(R0, 0, T1));
   emit_stop(&p);
   if (!cpu_harness_run(e, p.words, p.count, CODE))
      bad++;
   for (x = 0; x < 0x1000 && !bad; ++x) {
      const uint8_t want = (x >= 0x7F8 && x < 0x800) || x < 0x78 ? 0 : 0xFF;
      if (rdram_byte(ROW + x) != want) {
         printf("FAIL %-18s wrap: byte %03x is %02x, want %02x\n",
                cpu_engine_names[e], x, rdram_byte(ROW + x), want);
         bad++;
      }
   }
   failures += bad != 0;
   printf("%s %-18s wrap within the 2 KiB row\n", bad ? "FAIL" : "ok  ", cpu_engine_names[e]);
}

/* Counts handler calls for the kseg1 region of BUF: the recompiler reaches
 * them only from its slow path. Installed by a hook at the program's start,
 * after the harness has built the memory map. */
static unsigned handler_calls;
static void (*saved_handlers[4])(void);
static void counted_b(void) { handler_calls++; saved_handlers[0](); }
static void counted_h(void) { handler_calls++; saved_handlers[1](); }
static void counted_w(void) { handler_calls++; saved_handlers[2](); }
static void counted_d(void) { handler_calls++; saved_handlers[3](); }

static void install_counters(void)
{
   const uint32_t region = (KSEG1 | BUF) >> 16;
   saved_handlers[0] = writememb[region]; writememb[region] = counted_b;
   saved_handlers[1] = writememh[region]; writememh[region] = counted_h;
   saved_handlers[2] = writemem[region];  writemem[region] = counted_w;
   saved_handlers[3] = writememd[region]; writememd[region] = counted_d;
   handler_calls = 0;
}

static void emit_hook(struct mips_program *p)
{
   emit_li(p, K0, CPU_HARNESS_HOOK);
   emit(p, mips_sw(R0, 0, K0));
}

/* Bytes [0, 16) of buffer `n` read as two words each from BUF + n * 256. */
static int check_buffer(enum cpu_engine e, const char *what, unsigned n, unsigned written,
                        uint64_t first, uint64_t second)
{
   const uint32_t base = BUF + n * 256;
   uint32_t x;
   for (x = 0; x < 32; ++x) {
      const uint64_t dword = x < 8 ? first : second;
      const uint8_t want = x < written ? (uint8_t)(dword >> (56 - 8 * (x & 7))) : 0xFF;
      if (rdram_byte(base + x) != want) {
         printf("FAIL %-18s %s: byte %u is %02x, want %02x\n",
                cpu_engine_names[e], what, x, rdram_byte(base + x), want);
         return 0;
      }
   }
   return 1;
}

static int check_value(enum cpu_engine e, const char *what, uint64_t got, uint64_t want)
{
   if (got == want)
      return 1;
   printf("FAIL %-18s %s: %llx, want %llx\n", cpu_engine_names[e], what,
          (unsigned long long)got, (unsigned long long)want);
   return 0;
}

/* Repeat mode survives a cached store, takes the next uncached one and then
 * clears itself, keeping the count. */
static void check_clears(enum cpu_engine e)
{
   struct mips_program p;
   int ok;

   emit_prologue(&p);
   emit_fill(&p, BUF, 3 * 256);
   emit_hook(&p);
   emit_arm(&p, 16);
   emit(&p, mips_lw(S0, 0, S7));                        /* MI_MODE while set */
   emit_li(&p, T1, KSEG0 | BUF);
   emit(&p, mips_sw(T2, 0, T1));                        /* cached: just 4 bytes */
   emit_li(&p, T1, KSEG1 | (BUF + 256));
   emit(&p, mips_sd(T2, 0, T1));                        /* repeated to 16 bytes */
   emit_li(&p, T1, KSEG1 | (BUF + 512));
   emit(&p, mips_sd(T2, 0, T1));                        /* plain again */
   emit(&p, mips_lw(S1, 0, S7));                        /* MI_MODE after */
   emit_stop(&p);

   cpu_harness_set_hook(install_counters);
   ok = check_value(e, "program stopped", (uint64_t)cpu_harness_run(e, p.words, p.count, CODE), 1);
   cpu_harness_set_hook(NULL);
   ok &= check_value(e, "MI_MODE while set", cpu_harness_gpr(S0), 0x8F);
   ok &= check_value(e, "MI_MODE after the repeated store", cpu_harness_gpr(S1), 0x0F);
   ok &= check_buffer(e, "cached SW", 0, 4, (uint64_t)(uint32_t)VALUE << 32, 0);
   ok &= check_buffer(e, "first uncached SD", 1, 16, VALUE, VALUE);
   ok &= check_buffer(e, "second uncached SD", 2, 8, VALUE, 0);
   /* The interpreters always call the handlers; the recompiler calls them
    * only for the repeated store, unless the RDRAM guard is routing every
    * store to them (the *.all_guarded run), when the count shows nothing. */
   if (e == ENGINE_DYNAREC && !rdram_guard_pending())
      ok &= check_value(e, "recompiler handler calls", handler_calls, 1);
   failures += !ok;
   printf("%s %-18s a cached store leaves repeat mode set; the next uncached one clears it\n",
          ok ? "ok  " : "FAIL", cpu_engine_names[e]);
}

/* With repeat mode clear (a count alone, or set and cleared again) stores
 * write their own bytes, and the recompiler stays on its inline path. */
static void check_inactive(enum cpu_engine e)
{
   struct mips_program p;
   int ok;

   emit_prologue(&p);
   emit_fill(&p, BUF, 6 * 256);
   emit_hook(&p);
   emit(&p, mips_ori(T0, R0, 0x7F));                    /* count only */
   emit(&p, mips_sw(T0, 0, S7));
   emit(&p, mips_lw(S0, 0, S7));
   emit_li(&p, T1, KSEG1 | BUF);
   emit(&p, mips_sb(T2, 1, T1));
   emit(&p, mips_sh(T2, 256 + 2, T1));
   emit(&p, mips_sw(T2, 512 + 4, T1));
   emit(&p, mips_sd(T2, 768, T1));
   emit(&p, mips_ori(T0, R0, SET_REPEAT | 0x7F));       /* set, then clear */
   emit(&p, mips_sw(T0, 0, S7));
   emit(&p, mips_ori(T0, R0, 0x80 | 0x0F));
   emit(&p, mips_sw(T0, 0, S7));
   emit(&p, mips_lw(S1, 0, S7));
   emit(&p, mips_sd(T2, 1024, T1));
   emit_li(&p, T1, KSEG0 | (BUF + 1280));
   emit(&p, mips_sd(T2, 0, T1));
   emit_stop(&p);

   cpu_harness_set_hook(install_counters);
   ok = check_value(e, "program stopped", (uint64_t)cpu_harness_run(e, p.words, p.count, CODE), 1);
   cpu_harness_set_hook(NULL);
   ok &= check_value(e, "MI_MODE with a count alone", cpu_harness_gpr(S0), 0x7F);
   ok &= check_value(e, "MI_MODE set and cleared", cpu_harness_gpr(S1), 0x0F);
   ok &= check_buffer(e, "SB", 0, 2, UINT64_C(0xFFF1FFFFFFFFFFFF), 0);
   ok &= check_buffer(e, "SH", 1, 4, UINT64_C(0xFFFFDEF1FFFFFFFF), 0);
   ok &= check_buffer(e, "SW", 2, 8, UINT64_C(0xFFFFFFFF9ABCDEF1), 0);
   ok &= check_buffer(e, "SD", 3, 8, VALUE, 0);
   ok &= check_buffer(e, "SD after set and clear", 4, 8, VALUE, 0);
   ok &= check_buffer(e, "cached SD", 5, 8, VALUE, 0);
   if (e == ENGINE_DYNAREC && !rdram_guard_pending())   /* as above */
      ok &= check_value(e, "recompiler handler calls", handler_calls, 0);
   failures += !ok;
   printf("%s %-18s stores with repeat mode clear write only their bytes\n",
          ok ? "ok  " : "FAIL", cpu_engine_names[e]);
}

/* The hook saves a state, puts the opposite repeat bit in the live machine
 * (as a loading process may have) and loads the state, as a fresh process's
 * load does (savestate_cop0 test). */
static unsigned char state[24u << 20];
static int hook_failures;

static void flip_and_load(void)
{
   const size_t size = savestates_get_m64p_size();
   if (size > sizeof(state) || !savestates_save_m64p(state, sizeof(state))) {
      hook_failures++;
      return;
   }
   g_dev.r4300.mi.regs[MI_INIT_MODE_REG] ^= MI_MODE_REPEAT;
   mi_repeat_mode_changed(&g_dev.r4300);
   if (get_r4300_emumode() != 0) {
      free_blocks();
      init_blocks();
      savestates_load_set_pc(UINT32_C(0xa4000040));
   }
   if (!savestates_load_m64p(state, size))
      hook_failures++;
}

static void check_savestate(enum cpu_engine e, int armed)
{
   struct mips_program p;
   const char *what = armed ? "state saved with repeat mode set" : "state saved with repeat mode clear";
   int ok;

   emit_prologue(&p);
   emit_fill(&p, BUF, 256);
   if (armed)
      emit_arm(&p, 16);
   else {
      emit(&p, mips_ori(T0, R0, 0x0F));
      emit(&p, mips_sw(T0, 0, S7));
   }
   emit_hook(&p);                                       /* save, flip, load */
   emit_li(&p, T1, KSEG1 | BUF);
   emit(&p, mips_sd(T2, 0, T1));
   emit(&p, mips_lw(S1, 0, S7));
   emit_stop(&p);

   cpu_harness_set_hook(flip_and_load);
   ok = check_value(e, "program stopped", (uint64_t)cpu_harness_run(e, p.words, p.count, CODE), 1);
   cpu_harness_set_hook(NULL);
   ok &= check_value(e, "MI_MODE after the store", cpu_harness_gpr(S1), 0x0F);
   ok &= check_buffer(e, what, 0, armed ? 16 : 8, VALUE, VALUE);
   failures += !ok;
   printf("%s %-18s %s loads as saved\n", ok ? "ok  " : "FAIL", cpu_engine_names[e], what);
}

int main(void)
{
   enum cpu_engine e;
   unsigned size;

   setvbuf(stdout, NULL, _IONBF, 0);
   for (e = ENGINE_PURE; e <= ENGINE_DYNAREC; ++e) {
      for (size = 1; size <= 8; size *= 2)
         check_lengths(e, size);
      check_wrap(e);
      check_clears(e);
      check_inactive(e);
      check_savestate(e, 1);
      check_savestate(e, 0);
   }
   if (hook_failures)
      printf("FAIL %d savestate calls failed\n", hook_failures);
   return failures || hook_failures ? 1 : 0;
}

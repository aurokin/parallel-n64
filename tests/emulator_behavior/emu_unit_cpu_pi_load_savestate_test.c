/* A cartridge load with device time lands piece by piece, so a state saved in
 * the middle of one has to bring the rest (the "PRPL" chunk).
 *
 * The program loads 64 KiB from two places of the cartridge in turn. During
 * each load it reads PI_STATUS, PI_DRAM_ADDR and a word in the middle of the
 * target over and over and folds them into a running hash, so what it does
 * next depends on when each piece lands.
 *
 * The saving run saves at the first frame end from SAVE_FRAME on with a load
 * partly done, and records its state FRAMES_AFTER frames later. A run without
 * the save and a fresh process that loads the state must record the same
 * bytes, on each CPU engine.
 *
 * Two more loads of the same state, with the program told to stop after the
 * load in progress:
 * - without device time (a state from N64 speed at full speed): the rest
 *   lands, the PI goes idle and the target holds the whole load;
 * - without the chunk, as a state of a core that moved all bytes at the
 *   request: nothing is still to come, and the load ends all the same. */
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

#include "support/cpu_harness.h"
#include "main/device.h"
#include "main/main.h"
#include "main/savestates.h"
#include "r4300/interrupt.h"
#include "r4300/r4300_core.h"

#define SAVE_FRAME 3
#define FRAMES_AFTER 3
#define STATE_MAX (24u << 20)
#define PI_BASE 0xA4600000u
#define SCRATCH 0x00002000u
#define TARGET 0x00100000u
#define SOURCE 0x00010000u        /* and SOURCE + LENGTH */
#define LENGTH 0x00010000u

enum role { SAVER, LOADER, PLAIN, FULL_SPEED_LOADER, OLD_STATE_LOADER };

struct record {
   size_t size;
   uint32_t pc, count;
   unsigned char bytes[STATE_MAX];
};

/* Shared with the forked runs. */
struct shared {
   int saved_ok, loaded_ok, save_frame;
   uint32_t saved_left, loaded_left;
   uint32_t end_status, end_left, wrong_words;
   size_t saved_size;
   unsigned char saved[STATE_MAX];
   struct record end[3];
};

static struct shared *sh;
static enum role role;
static int frames;

static uint32_t mips_addu(unsigned rd, unsigned rs, unsigned rt) { return mips_r(rs, rt, rd, 0, 0x21); }
static uint32_t mips_xor(unsigned rd, unsigned rs, unsigned rt) { return mips_r(rs, rt, rd, 0, 0x26); }
static uint32_t mips_sll(unsigned rd, unsigned rt, unsigned sa) { return mips_r(0, rt, rd, sa, 0x00); }
static uint32_t mips_andi(unsigned rt, unsigned rs, uint16_t imm) { return mips_i(0x0C, rs, rt, imm); }

static uint32_t rom_word(uint32_t offset) { return offset * 0x01000193u ^ 0x5bd1e995u; }

static void prepare(void)
{
   uint32_t *rom = (uint32_t *)cpu_harness_cartridge(0x40000);
   uint32_t i;
   for (i = 0; i < 0x40000; i += 4)
      rom[i / 4] = rom_word(i);
   g_dev.pi.device_time = role != FULL_SPEED_LOADER;
}

static void record_end(struct record *r)
{
   r->pc = *r4300_pc();
   r->count = cpu_harness_cp0(9);
   r->size = savestates_get_m64p_size();
   if (r->size > STATE_MAX || !savestates_save_m64p(r->bytes, STATE_MAX))
      r->size = 0;
}

/* Renames the chunk, so the state reads like one saved before it existed. */
static void hide_load_chunk(unsigned char *state, size_t size)
{
   size_t i;
   for (i = 0; i + 36 <= size; ++i)
      if (memcmp(state + i, "PRPL\1\0\0\0\24\0\0\0", 12) == 0 && memcmp(state + i + 32, "PRSP", 4) == 0) {
         memcpy(state + i, "ZZZZ", 4);
         return;
      }
}

/* The frontend's side of each frame end. */
static void frame_end(void)
{
   const int loads_state = role == LOADER || role == FULL_SPEED_LOADER || role == OLD_STATE_LOADER;
   uint32_t i;

   ++frames;
   if (role == SAVER && !sh->save_frame && frames >= SAVE_FRAME && g_dev.pi.load.left && !g_dev.pi.load.first) {
      sh->save_frame = frames;
      sh->saved_left = g_dev.pi.load.left;
      sh->saved_size = savestates_get_m64p_size();
      sh->saved_ok = sh->saved_size <= STATE_MAX && savestates_save_m64p(sh->saved, STATE_MAX);
   }
   if (loads_state && frames == 1) {
      g_dev.pi.load.left = 0x4321;               /* this process's own load */
      sh->loaded_ok = savestates_load_m64p(sh->saved, sh->saved_size);
      sh->loaded_left = g_dev.pi.load.left;
      if (role != LOADER)
         cpu_harness_write_word(SCRATCH + 4, 1);  /* no load after this one */
   }
   if ((role == FULL_SPEED_LOADER || role == OLD_STATE_LOADER) && frames == 1 + FRAMES_AFTER) {
      const uint32_t source = (g_dev.pi.regs[PI_CART_ADDR_REG] & 0xFFFFFFF) - LENGTH;
      sh->end_status = g_dev.pi.regs[PI_STATUS_REG];
      sh->end_left = g_dev.pi.load.left;
      for (i = 0; i < LENGTH; i += 4)
         sh->wrong_words += cpu_harness_read_word(TARGET + i) != rom_word(source + i);
      cpu_harness_stop();
   }
   if ((role == LOADER && frames == 1 + FRAMES_AFTER) ||
       ((role == SAVER || role == PLAIN) && sh->save_frame && frames == sh->save_frame + FRAMES_AFTER)) {
      record_end(&sh->end[role]);
      cpu_harness_stop();
   }
   if (frames > 60)
      cpu_harness_stop();   /* never found a load in progress */
}

static void build(struct mips_program *p)
{
   size_t start, poll;
   p->count = 0;
   emit(p, mips_mtc0(R0, 13));
   emit(p, mips_mtc0(R0, 9));
   emit(p, mips_lui(T5, PI_BASE >> 16));
   emit_li(p, GP, 0xA0000000u | SCRATCH);
   emit(p, mips_sw(R0, 4, GP));
   emit_li(p, T0, 0x40); emit(p, mips_sw(T0, 0x14, T5));   /* a cartridge's bus timing */
   emit_li(p, T0, 0x12); emit(p, mips_sw(T0, 0x18, T5));
   emit_li(p, T0, 0x07); emit(p, mips_sw(T0, 0x1C, T5));
   emit_li(p, T0, 0x03); emit(p, mips_sw(T0, 0x20, T5));
   emit_li(p, S3, TARGET);
   emit_li(p, S4, 0x10000000u | SOURCE);
   emit_li(p, S5, SOURCE ^ (SOURCE + LENGTH));
   emit_li(p, S6, LENGTH - 1);
   emit_li(p, A0, 0xA0000000u | (TARGET + LENGTH / 2));
   start = p->count;
   emit(p, mips_sw(S3, 0x00, T5));                /* PI_DRAM_ADDR */
   emit(p, mips_sw(S4, 0x04, T5));                /* PI_CART_ADDR */
   emit(p, mips_sw(S6, 0x0C, T5));                /* PI_WR_LEN */
   poll = p->count;
   emit(p, mips_lw(T1, 0x00, T5));
   emit(p, mips_lw(T2, 0, A0));                   /* the middle of the target */
   emit(p, mips_lw(T0, 0x10, T5));                /* PI_STATUS */
   emit(p, mips_sll(S1, S1, 1));
   emit(p, mips_addu(S1, S1, T1));
   emit(p, mips_xor(S1, S1, T2));
   emit(p, mips_addu(S1, S1, T0));
   emit(p, mips_sw(S1, 0, GP));
   emit(p, mips_andi(T3, T0, 1));
   emit(p, mips_bne(T3, R0, (int16_t)(poll - p->count - 1)));
   emit(p, mips_nop());
   emit(p, mips_addiu(T0, R0, 2));
   emit(p, mips_sw(T0, 0x10, T5));                /* acknowledge */
   emit(p, mips_lw(T6, 4, GP));
   emit(p, mips_bne(T6, R0, -1));                 /* told to stop: stay here */
   emit(p, mips_xor(S4, S4, S5));
   emit(p, mips_beq(R0, R0, (int16_t)(start - p->count - 1)));
   emit(p, mips_nop());
}

/* Runs one role in a fresh process: NULL when it finished, else a description. */
static const char *run_forked(enum cpu_engine e, const struct mips_program *p, enum role r)
{
   static char why[64];
   int status;
   pid_t pid = fork();
   if (pid == 0) {
      role = r;
      frames = 0;
      cpu_harness_set_prepare_hook(prepare);
      cpu_harness_set_frame_hook(frame_end);
      _exit(cpu_harness_run_boot(e, p->words, p->count) ? 0 : 3);
   }
   if (pid < 0 || waitpid(pid, &status, 0) != pid)
      return "fork failed";
   if (WIFSIGNALED(status))
      snprintf(why, sizeof(why), "killed by signal %d", WTERMSIG(status));
   else if (WEXITSTATUS(status) == 3)
      snprintf(why, sizeof(why), "hung");
   else
      return NULL;
   return why;
}

static size_t differing(const struct record *a, const struct record *b)
{
   size_t diff = 0, i;
   if (a->size != b->size)
      return (size_t)-1;
   for (i = 0; i < a->size; ++i)
      diff += a->bytes[i] != b->bytes[i];
   return diff;
}

int main(void)
{
   enum cpu_engine e;
   int failures = 0;

   setvbuf(stdout, NULL, _IONBF, 0);
   sh = mmap(NULL, sizeof(*sh), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
   if (sh == MAP_FAILED)
      return 2;

   for (e = ENGINE_PURE; e <= ENGINE_CACHED; ++e) {
      const struct record *s = &sh->end[SAVER];
      struct mips_program p;
      const char *why;
      size_t diff;
      int ok;

      build(&p);
      memset(sh, 0, sizeof(*sh));
      why = run_forked(e, &p, SAVER);
      if (why || !sh->saved_ok || !s->size) {
         printf("FAIL %-18s saving run %s\n", cpu_engine_names[e],
                why ? why : sh->save_frame ? "wrote no state" : "never saw a load in progress");
         failures++;
         continue;
      }

      why = run_forked(e, &p, PLAIN);
      diff = why ? 0 : differing(s, &sh->end[PLAIN]);
      ok = !why && diff == 0;
      printf("%s %-18s saving run vs a run without the save (frame %d, %u bytes to come): %s, %zu bytes differ\n",
             ok ? "ok  " : "FAIL", cpu_engine_names[e], sh->save_frame, sh->saved_left,
             why ? why : "finished", diff);
      failures += !ok;

      why = run_forked(e, &p, LOADER);
      diff = why ? 0 : differing(s, &sh->end[LOADER]);
      ok = !why && sh->loaded_ok && diff == 0 && sh->loaded_left == sh->saved_left;
      printf("%s %-18s fresh process loads mid-load: %u/%u bytes to come, %s, %zu bytes differ\n",
             ok ? "ok  " : "FAIL", cpu_engine_names[e], sh->loaded_left, sh->saved_left,
             why ? why : "finished", diff);
      failures += !ok;

      sh->end_status = sh->end_left = sh->wrong_words = 0;
      why = run_forked(e, &p, FULL_SPEED_LOADER);
      ok = !why && sh->loaded_ok && sh->loaded_left == sh->saved_left && sh->end_left == 0
         && !(sh->end_status & (PI_STATUS_DMA_BUSY | PI_STATUS_IO_BUSY)) && sh->wrong_words == 0;
      printf("%s %-18s loaded without device time: status %x, %u bytes to come, %u words wrong\n",
             ok ? "ok  " : "FAIL", cpu_engine_names[e], sh->end_status, sh->end_left, sh->wrong_words);
      failures += !ok;

      hide_load_chunk(sh->saved, sh->saved_size);
      why = run_forked(e, &p, OLD_STATE_LOADER);
      ok = !why && sh->loaded_ok && sh->loaded_left == 0 && sh->end_left == 0
         && !(sh->end_status & (PI_STATUS_DMA_BUSY | PI_STATUS_IO_BUSY));
      printf("%s %-18s state without PRPL: %u bytes to come, the load ends: status %x\n",
             ok ? "ok  " : "FAIL", cpu_engine_names[e], sh->loaded_left, sh->end_status);
      failures += !ok;
   }
   return failures ? 1 : 0;
}

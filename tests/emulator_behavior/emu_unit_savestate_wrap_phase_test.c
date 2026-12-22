/* A savestate records the event queue's wrap phase (PRIQ), and every load
 * applies the phase the saving run had, so a state continues exactly in any
 * session, whichever half of the Count range the loading session was in.
 *
 * The wrap phase says whether the marker for the last Count wrap (SPECIAL_INT
 * at Count 0) has been serviced. Below Count 0x10000000 it decides whether a
 * new event goes ahead of the marker, and the marker refuses service above
 * 0x10000000. Engines that queue their events again on save (every engine but
 * the x86-64 recompiler) used to write no phase; a load then kept the loading
 * session's. A session past Count 0x80000000 has phase 0, so loading a state
 * saved just below 0x10000000 put the next VI behind a serviced marker and
 * held it for a whole turn of Count (2^32, about 92 s of emulated time).
 *
 * This runs the real savestates.c, r4300/interrupt.c and main/scheduler.c:
 * a machine is brought to a state, saved, run on (the saving run), then
 * loaded by other sessions and run on. Every load must take the same events
 * at the same Counts as the saving run, or, for a legacy state whose phase
 * cannot be recovered, at least every VI at its Count. */

#include "main/device.h"
#include "main/rom.h"
#include "main/savestates.h"
#include "main/scheduler.h"
#include "plugin/plugin.h"
#include "r4300/cp0.h"
#include "r4300/cp0_private.h"
#include "r4300/cp1.h"
#include "r4300/interrupt.h"
#include "r4300/r4300.h"
#include "r4300/r4300_core.h"
#include "r4300/recomp.h"
#include "r4300/tlb.h"
#include "rsp/rsp_state.h"

#include <boolean.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* What interrupt.c links against. */
struct device g_dev;
uint32_t g_cp0_regs[CP0_REGS_COUNT];
uint32_t g_cp0_regs_hi[CP0_REGS_COUNT];
struct precomp_instr *PC;
uint32_t skip_jump;
unsigned int dyna_interp;
unsigned int r4300emu = CORE_PURE_INTERPRETER;
uint32_t next_interrupt;
uint32_t last_addr;
unsigned int count_per_op = 2;
int stop;
int reset_hard_job;
int g_gs_vi_counter;
static struct precomp_instr current_instr;

void generic_jump_to(uint32_t address) { current_instr.addr = address; }
uint32_t cp0_upper_half_of(unsigned reg, uint32_t low) { (void)reg; (void)low; return 0; }
unsigned int tlb_extended_entries;
void tlb_change_addressing(uint32_t status) { g_cp0_regs[CP0_STATUS_REG] = status; }
void exception_general(void) {}
void dyna_stop(void) {}
void init_blocks(void) {}
void free_blocks(void) {}
void reset_hard(void) {}
int retro_return(bool just_flipping) { (void)just_flipping; return 0; }
void DebugMessage(int level, const char *message, ...) { (void)level; (void)message; }
void pifbootrom_hle_execute(struct device *dev) { (void)dev; }
void si_end_of_dma_event(struct si_controller *si) { (void)si; }
void si_drop_transfer(struct si_controller *si) { (void)si; }
void pi_end_of_dma_event(struct pi_controller *pi) { (void)pi; }
void ai_end_of_dma_event(struct ai_controller *ai) { (void)ai; }
void rsp_interrupt_event(struct rsp_core *sp) { (void)sp; }
void rdp_interrupt_event(struct rdp_core *dp) { (void)dp; }
void rsp_slice_event(struct rsp_core *sp) { (void)sp; }
/* The VI schedules its next interrupt from the Count of this one, and every
 * one ends a frame. */
int vi_vertical_interrupt_event(struct vi_controller *vi)
{
   vi->next_vi += vi->delay;
   add_interrupt_event_count(VI_INT, vi->next_vi);
   return 1;
}
void vi_restart(struct vi_controller *vi) { (void)vi; }

/* What savestates.c links against, as in emu_unit_savestate_queue_size_test. */
int pi_finish_io_write(struct pi_controller *pi, uint32_t *latch) { (void)pi; (void)latch; return 0; }
void mi_repeat_mode_changed(struct r4300_core *r4300) { (void)r4300; }
void ai_format_after_load(struct ai_controller* ai) { (void)ai; }
void flashram_after_load(struct pi_controller* pi) { (void)pi; }
m64p_rom_settings ROM_SETTINGS;
gfx_plugin_functions gfx;
rsp_plugin_functions rsp;
uint32_t tlb_LUT_r[0x100000], tlb_LUT_w[0x100000];
tlb tlb_e[32];
static uint32_t ram[0x800000 / 4];
static uint32_t fcr0, fcr31, pc;
static unsigned int link_bit;
static int64_t regs[32], fprs[32];
int64_t hi, lo;   /* r4300.h declares them */
uint32_t *r4300_cp0_regs(void) { return g_cp0_regs; }
int64_t *r4300_regs(void) { return regs; }
int64_t *r4300_mult_hi(void) { return &hi; }
int64_t *r4300_mult_lo(void) { return &lo; }
unsigned int *r4300_llbit(void) { return &link_bit; }
uint32_t *r4300_pc(void) { return &pc; }
uint32_t *r4300_last_addr(void) { return &last_addr; }
unsigned int *r4300_next_interrupt(void) { return &next_interrupt; }
unsigned int get_r4300_emumode(void) { return r4300emu; }
int64_t *r4300_cp1_regs(void) { return fprs; }
uint32_t *r4300_cp1_fcr0(void) { return &fcr0; }
uint32_t *r4300_cp1_fcr31(void) { return &fcr31; }
void set_fpr_pointers(uint32_t status) { (void)status; }
void cp0_savestate_write(unsigned char *payload) { memset(payload, 0, CP0_SAVESTATE_PAYLOAD); }
void cp0_savestate_load(const unsigned char *payload) { (void)payload; }
void tlb_complete_loaded_entries(int entries_complete) { (void)entries_complete; }
void shuffle_fpr_data(uint32_t old_status, uint32_t new_status) { (void)old_status; (void)new_status; }
void update_x86_rounding_mode(uint32_t value) { (void)value; }
void cp0_update_count(void) { }
void savestates_load_set_pc(uint32_t value) { pc = value; }
void StateChanged(m64p_core_param param, int value) { (void)param; (void)value; }
void do_SP_Task(struct rsp_core *sp) { (void)sp; }
static void vi_changed(void) {}
static struct rsp_arch_state rsp_regs;
static int get_rsp(struct rsp_arch_state *state) { *state = rsp_regs; return 1; }
static void set_rsp(const struct rsp_arch_state *state) { (void)state; }

#define COUNT g_cp0_regs[CP0_COUNT_REG]
#define FIELD 781250u          /* one NTSC field in Count */
#define CLOCK_CHUNK (12 + SCHEDULER_SAVE_SIZE)

/* Builds with the x86-64 recompiler have an engine that goes on with its live
 * queue after a save (savestates.c, engine_keeps_live_queue). */
#if defined(HAVE_DYNAREC_HACKTARUX) && (defined(__x86_64__) || defined(__LIBRETRO_WIN64__))
static const unsigned int engines[] = { CORE_PURE_INTERPRETER, CORE_DYNAREC };
#else
static const unsigned int engines[] = { CORE_PURE_INTERPRETER };
#endif
#define ENGINES (sizeof(engines) / sizeof(engines[0]))

static const char *case_name = "start";

#define CHECK(condition) \
   do { if (!(condition)) { \
      fprintf(stderr, "%s:%d: %s\n  case: %s\n", __FILE__, __LINE__, #condition, case_name); \
      exit(1); } } while (0)

/* A process that has just started content: Count 0x5000, the power-on
 * phase (1), the VI every FIELD. */
static void poweron(unsigned int engine)
{
   memset(g_cp0_regs, 0, sizeof(g_cp0_regs));
   PC = &current_instr;
   skip_jump = 0;
   r4300emu = engine;
   clear_deferred_frame_end();
   COUNT = 0x5000;
   master_clock_poweron();
   init_interrupt();
   g_dev.vi.delay = FIELD;
   g_dev.vi.next_vi = 0x5000 + FIELD;
   add_interrupt_event_count(VI_INT, g_dev.vi.next_vi);
   while ((int)(COUNT - next_interrupt) >= 0)
      gen_interrupt();
}

/* A session that has played on past a Count wrap and into the upper half
 * of the Count range, as half of any long session is: queueing an event
 * there sets the phase to 0. */
static void upper_half_session(unsigned int engine)
{
   uint32_t last;
   int wrapped = 0;

   poweron(engine);
   last = COUNT;
   while (!(wrapped && COUNT > 0x90000000u))
   {
      if ((int)(COUNT - next_interrupt) < 0)
         COUNT = next_interrupt;
      else
         gen_interrupt();
      wrapped |= COUNT < last;
      last = COUNT;
   }
   CHECK(interrupt_wrap_marker_serviced() == 0);
}

struct taken
{
   unsigned int count;
   int type[16];
   uint32_t at[16];
   int held;              /* checks that took nothing */
};

static int head_type(void)
{
   char queue[EVENT_QUEUE_SAVE_SIZE];
   int32_t type;
   save_eventqueue_infos(queue);
   memcpy(&type, queue, 4);
   return type;
}

/* Runs as an engine does: Count goes to the next interrupt check, and a check
 * that takes nothing (the marker refusing service) costs the engine 0x1000
 * Count. Stops at the third VI or after `limit` Count. */
static struct taken run(uint32_t limit)
{
   struct taken taken;
   const uint32_t start = COUNT;
   unsigned int vis = 0;

   memset(&taken, 0, sizeof(taken));
   while (COUNT - start < limit && vis < 3 && taken.count < 16)
   {
      int type;
      if ((int)(COUNT - next_interrupt) < 0)
      {
         COUNT = next_interrupt;
         continue;
      }
      type = head_type();
      gen_interrupt();
      if (type == SPECIAL_INT && head_type() == SPECIAL_INT)
      {
         taken.held++;
         COUNT += 0x1000;
         continue;
      }
      taken.type[taken.count] = type;
      taken.at[taken.count++] = COUNT;
      if (type == VI_INT)
         vis++;
   }
   return taken;
}

static int same(const struct taken *a, const struct taken *b)
{
   return a->count == b->count && a->held == b->held
      && memcmp(a->type, b->type, sizeof(a->type)) == 0
      && memcmp(a->at, b->at, sizeof(a->at)) == 0;
}

/* The VIs of `b` come at the Counts of those of `a`, and nothing is held. */
static int vis_on_time(const struct taken *a, const struct taken *b)
{
   unsigned int i, j = 0;
   if (b->held)
      return 0;
   for (i = 0; i < a->count; i++)
   {
      if (a->type[i] != VI_INT)
         continue;
      while (j < b->count && b->type[j] != VI_INT)
         j++;
      if (j == b->count || b->at[j] != a->at[i])
         return 0;
      j++;
   }
   return 1;
}

static unsigned char *save(size_t *size)
{
   unsigned char *data;
   *size = savestates_get_m64p_size();
   CHECK(*size != 0);
   data = malloc(*size);
   CHECK(data && savestates_save_m64p(data, *size));
   return data;
}

static size_t find_clock(const unsigned char *data, size_t size)
{
   size_t at;
   for (at = 0; at + CLOCK_CHUNK <= size; at++)
      if (memcmp(data + at, "PRMC\1\0\0\0", 8) == 0 && data[at + 8] == (SCHEDULER_SAVE_SIZE & 0xFF)
            && data[at + 9] == (SCHEDULER_SAVE_SIZE >> 8))
         return at;
   CHECK(!"no PRMC");
   return 0;
}

/* The forms in which a state reaches a core. */
enum form
{
   CURRENT,          /* as this core writes it */
   LEGACY_PAYLOAD,   /* PRIQ payload 2: an older core's engine that queued again */
   LEGACY_NO_PRIQ,   /* no PRIQ: an older core without the x86-64 recompiler */
   LEGACY_NO_CLOCK,  /* no PRIQ and no PRMC: older still; the phase cannot be recovered */
   FORMS
};
static const char *const form_names[FORMS] = { "current", "PRIQ payload 2", "no PRIQ", "no PRIQ, no PRMC" };

static unsigned char *in_form(const unsigned char *data, size_t size, enum form form, size_t *out_size)
{
   unsigned char *out = malloc(size);
   CHECK(out != NULL);
   memcpy(out, data, size);
   *out_size = size;
   CHECK(memcmp(out + size - SAVESTATE_IRQ_CHUNK_SIZE, "PRIQ\1\0\0\0\1\0\0\0", 12) == 0);
   if (form == LEGACY_PAYLOAD)
      out[size - 1] = 2;
   if (form >= LEGACY_NO_PRIQ)
      *out_size -= SAVESTATE_IRQ_CHUNK_SIZE;
   if (form == LEGACY_NO_CLOCK)
   {
      const size_t at = find_clock(out, *out_size);
      memmove(out + at, out + at + CLOCK_CHUNK, *out_size - at - CLOCK_CHUNK);
      *out_size -= CLOCK_CHUNK;
   }
   return out;
}

typedef void (*setup_fn)(void);

/* Below Count 0x10000000, the wrap serviced (phase 1): a VI due just before
 * 0x10000000 and an AI end just after it, nothing due after the next VI. */
static void below_0x10000000(void)
{
   translate_event_queue(0x0FFF0000u);
   remove_event(VI_INT);
   g_dev.vi.next_vi = 0x0FFF1000u;
   add_interrupt_event_count(VI_INT, g_dev.vi.next_vi);
   add_interrupt_event_count(AI_INT, 0x10001000u);
   CHECK(interrupt_wrap_marker_serviced() == 1);
}

/* Just past a wrap, the marker not yet serviced (phase 0): the VI was due
 * just before the wrap and is taken first, which ends the frame there. */
static void just_past_a_wrap(void)
{
   translate_event_queue(0xFFF00000u);
   remove_event(VI_INT);
   g_dev.vi.next_vi = 0xFFFFFFF0u;
   add_interrupt_event_count(VI_INT, g_dev.vi.next_vi);
   COUNT = 0x10;
   CHECK(head_type() == VI_INT);
   gen_interrupt();
   CHECK(head_type() == SPECIAL_INT && interrupt_wrap_marker_serviced() == 0);
}

/* In the upper half (phase 0), an SI due before the next VI. */
static void upper_half(void)
{
   translate_event_queue(0x90000000u);
   remove_event(VI_INT);
   g_dev.vi.next_vi = 0x90001000u;
   add_interrupt_event_count(VI_INT, g_dev.vi.next_vi);
   add_interrupt_event_count(SI_INT, 0x90002000u);
   CHECK(interrupt_wrap_marker_serviced() == 0);
}

/* `phase` is the wrap phase the state records. `recoverable` is whether a
 * state without PRIQ and PRMC still says it: only one just past a wrap does
 * not, as its marker's Count alone does not tell it from a serviced one. */
static const struct
{
   const char *name;
   setup_fn setup;
   int phase;
   int recoverable;
} machines[] = {
   { "below 0x10000000", below_0x10000000, 1, 1 },
   { "just past a wrap", just_past_a_wrap, 0, 0 },
   { "upper half", upper_half, 0, 1 },
};
#define MACHINES (sizeof(machines) / sizeof(machines[0]))

int main(void)
{
   static char name[256];
   unsigned int m, saver, loader, upper;
   int form;

   g_dev.ri.rdram.dram = ram;
   g_dev.ri.rdram.dram_size = sizeof(ram);
   gfx.viStatusChanged = vi_changed;
   gfx.viWidthChanged = vi_changed;
   rsp.getState = get_rsp;
   rsp.setState = set_rsp;
   g_cp0_regs[CP0_STATUS_REG] = CP0_STATUS_FR;
   pc = 0x80000400;

   for (m = 0; m < MACHINES; m++)
      for (saver = 0; saver < ENGINES; saver++)
      {
         struct taken saving;
         char live[EVENT_QUEUE_SAVE_SIZE], after[EVENT_QUEUE_SAVE_SIZE];
         unsigned char *data;
         size_t size;

         snprintf(name, sizeof(name), "%s, saved by engine %u", machines[m].name, engines[saver]);
         case_name = name;
         poweron(engines[saver]);
         machines[m].setup();
         memset(live, 0, sizeof(live));
         memset(after, 0, sizeof(after));
         save_eventqueue_infos(live);
         data = save(&size);
         save_eventqueue_infos(after);

         /* Every engine records its phase. The recompiler goes on with its
          * live queue, untouched by the save. */
         CHECK(data[size - 1] == machines[m].phase);
         if (engines[saver] == CORE_DYNAREC)
            CHECK(memcmp(live, after, sizeof(live)) == 0);
         saving = run(0x30000000u);
         CHECK(saving.held == 0);

         for (form = CURRENT; form < FORMS; form++)
            for (loader = 0; loader < ENGINES; loader++)
               for (upper = 0; upper < 2; upper++)
               {
                  struct taken loading;
                  size_t form_size;
                  unsigned char *state = in_form(data, size, (enum form)form, &form_size);

                  snprintf(name, sizeof(name), "%s, saved by engine %u, %s, loaded by engine %u in a %s",
                        machines[m].name, engines[saver], form_names[form], engines[loader],
                        upper ? "session past Count 0x80000000" : "fresh process");
                  case_name = name;
                  if (upper)
                     upper_half_session(engines[loader]);
                  else
                     poweron(engines[loader]);
                  CHECK(savestates_load_m64p(state, form_size));
                  loading = run(0xF0000000u);
                  /* Without PRMC a state just past a wrap does not say that
                   * its marker is unserviced; the load takes phase 1, which
                   * moves the marker's service to the next wrap and holds
                   * nothing. Every other form continues exactly. */
                  if (form == LEGACY_NO_CLOCK && !machines[m].recoverable)
                     CHECK(vis_on_time(&saving, &loading));
                  else
                     CHECK(same(&saving, &loading));
                  free(state);
               }
         free(data);
      }

   printf("wrap phase: %u machines x %u saving engines x %u forms x %u loading engines x 2 sessions\n",
         (unsigned)MACHINES, (unsigned)ENGINES, (unsigned)FORMS, (unsigned)ENGINES);
   return 0;
}

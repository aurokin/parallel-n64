/* * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * *
 *   Mupen64plus - interrupt.c                                              *
 *   Mupen64Plus homepage: http://code.google.com/p/mupen64plus/           *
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

#define M64P_CORE_PROTOTYPES 1

#include "interrupt.h"

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "ai/ai_controller.h"
#include "api/callbacks.h"
#include "api/m64p_types.h"
#include "pifbootrom/pifbootrom.h"
#include "cached_interp.h"
#include "cp0_private.h"
#include "dd/dd_controller.h"
#include "exception.h"
#include "main/main.h"
#include "main/device.h"
#include "main/savestates.h"
#include "mi_controller.h"
#include "new_dynarec/new_dynarec.h"
#include "pi/pi_controller.h"
#include "r4300.h"
#include "tlb.h"
#include "r4300_core.h"
#include "rdp/rdp_core.h"
#include "recomp.h"
#include "reset.h"
#include "rsp/rsp_core.h"
#include "si/si_controller.h"
#include "vi/vi_controller.h"

#include <boolean.h>

extern int retro_return(bool just_flipping);

int interrupt_unsafe_state = 0;

/* Frame-end switch to the frontend (see take_deferred_frame_end). Pending: a
 * VI was taken where the core cannot yield. Forced: the pending switch waits
 * for the interrupt check that ends the branch whose delay slot took the VI,
 * so next_interrupt holds Count until that check runs and puts the real value
 * back. That check then calls gen_interrupt even when no event is due; it
 * handles exactly the events it would have handled anyway, so the emulated
 * instruction stream is unchanged. Nothing between the delay slot and that
 * check reads or writes next_interrupt (an idle-loop skip needs a NOP slot). */
static int frame_end_pending;
static int frame_end_forced;
static uint32_t frame_end_next_interrupt;

/* Whole-instruction point: not inside an instruction's own interrupt check
 * and not inside a branch delay slot (whose branch has yet to finish).
 * new_dynarec does not keep the delay_slot flag (and keeps its cycle counter
 * relative to next_interrupt, which force_interrupt_check would disturb), so
 * there only the instruction's own check defers the switch. */
static int frame_end_can_switch(void)
{
#ifdef NEW_DYNAREC
   if (r4300emu == CORE_DYNAREC)
      return !interrupt_unsafe_state;
#endif
   return !interrupt_unsafe_state && !g_dev.r4300.delay_slot;
}

static void switch_to_frontend_if_pending(void)
{
   if (frame_end_pending && frame_end_can_switch())
   {
      frame_end_pending = 0;
      retro_return(false);
   }
}

static void force_interrupt_check(void)
{
   frame_end_next_interrupt = next_interrupt;
   next_interrupt = g_cp0_regs[CP0_COUNT_REG];
   frame_end_forced = 1;
}

void take_deferred_frame_end(void)
{
   if (!frame_end_pending || frame_end_forced)
      return;
   if (frame_end_can_switch())
      switch_to_frontend_if_pending();
   else
      force_interrupt_check();
}

void clear_deferred_frame_end(void)
{
   frame_end_pending = 0;
   frame_end_forced = 0;
}

struct interrupt_event
{
   int type;
   unsigned int count;
};


/***************************************************************************
 * Pool of Single Linked List Nodes
 **************************************************************************/
#define POOL_CAPACITY EVENT_QUEUE_CAPACITY

struct node
{
   struct interrupt_event data;
   struct node *next;
};

struct pool
{
   struct node nodes[POOL_CAPACITY];
   struct node* stack[POOL_CAPACITY];
   size_t index;
};

/* node allocation/deallocation on a given pool */
static struct node* alloc_node(struct pool* p)
{
   /* return NULL if pool is too small */
   if (p->index >= POOL_CAPACITY)
      return NULL;

   return p->stack[p->index++];
}

static void free_node(struct pool* p, struct node* node)
{
   if (p->index == 0 || node == NULL)
      return;

   p->stack[--p->index] = node;
}

/* release all nodes */
static void clear_pool(struct pool* p)
{
   size_t i;

   for(i = 0; i < POOL_CAPACITY; ++i)
      p->stack[i] = &p->nodes[i];

   p->index = 0;
}

/***************************************************************************
 * Interrupt Queue
 **************************************************************************/

struct interrupt_queue
{
   struct pool pool;
   struct node* first;
};

static struct interrupt_queue q;

static void clear_queue(struct interrupt_queue *_q)
{
   _q->first = NULL;
   clear_pool(&_q->pool);
}

static int SPECIAL_done = 0;

static int before_event(unsigned int evt1, unsigned int evt2, int type2)
{
   uint32_t count = g_cp0_regs[CP0_COUNT_REG];

   if(evt1 - count < UINT32_C(0x80000000))
   {
      if(evt2 - count < UINT32_C(0x80000000))
      {
         if((evt1 - count) < (evt2 - count))
            return 1;
         return 0;
      }
      else
      {
         if((count - evt2) < UINT32_C(0x10000000))
         {
            switch(type2)
            {
               case SPECIAL_INT:
                  if(SPECIAL_done)
                     return 1;
                  break;
               default:
                  break;
            }
            return 0;
         }
         return 1;
      }
   }
   else return 0;
}

void add_interrupt_event(int type, unsigned int delay)
{
   add_interrupt_event_count(type, g_cp0_regs[CP0_COUNT_REG] + delay);
}

static void queue_event(int type, unsigned int count, int check_duplicate);

void add_interrupt_event_count(int type, unsigned int count)
{
   queue_event(type, count, 1);
}

/* For an event whose only queued instance the caller has just taken off the
 * queue (the Count-budgeted RSP's periodic wake): skips the duplicate scan,
 * whose only effect is a warning. The placement is add_interrupt_event's. */
void add_unique_interrupt_event(int type, unsigned int delay)
{
   queue_event(type, g_cp0_regs[CP0_COUNT_REG] + delay, 0);
}

static void queue_event(int type, unsigned int count, int check_duplicate)
{
   struct node* event;
   struct node* e;
   int special;

   special = (type == SPECIAL_INT);

   if(g_cp0_regs[CP0_COUNT_REG] > UINT32_C(0x80000000)) SPECIAL_done = 0;

   if (check_duplicate && get_event(type))
   {
      DebugMessage(M64MSG_WARNING, "two events of type 0x%x in interrupt queue", type);
   }

   event = alloc_node(&q.pool);
   if (event == NULL)
   {
      DebugMessage(M64MSG_ERROR, "Failed to allocate node for new interrupt event");
      return;
   }

   event->data.count = count;
   event->data.type = type;

   if (q.first == NULL)
   {
      q.first = event;
      event->next = NULL;
      next_interrupt = q.first->data.count;
   }
   else if (before_event(count, q.first->data.count, q.first->data.type) && !special)
   {
      event->next = q.first;
      q.first = event;
      next_interrupt = q.first->data.count;
   }
   else
   {
      for(e = q.first;
            e->next != NULL &&
            (!before_event(count, e->next->data.count, e->next->data.type) || special);
            e = e->next);

      if (e->next == NULL)
      {
         e->next = event;
         event->next = NULL;
      }
      else
      {
         if (!special)
            for(; e->next != NULL && e->next->data.count == count; e = e->next);

         event->next = e->next;
         e->next = event;
      }
   }
}

/* next_interrupt for the current queue head: its Count, or 0 when the head
 * is more than half the Count range behind (the wrap marker's case). */
static void set_next_interrupt_from_queue(void)
{
   uint32_t count = g_cp0_regs[CP0_COUNT_REG];

   next_interrupt = (q.first != NULL
         && (q.first->data.count >count 
            || (count - q.first->data.count) < UINT32_C(0x80000000)))
      ? q.first->data.count
      : 0;
}

static void remove_interrupt_event(void)
{
   struct node* e = q.first;

   q.first = e->next;

   free_node(&q.pool, e);

   set_next_interrupt_from_queue();
}

unsigned int get_event(int type)
{
   struct node* e = q.first;

   if (e == NULL)
      return 0;

   if (e->data.type == type)
      return e->data.count;

   for(; e->next != NULL && e->next->data.type != type; e = e->next);

   return (e->next != NULL)
      ? e->next->data.count
      : 0;
}

int has_interrupt_event(int type)
{
   struct node* event;
   for (event = q.first; event != NULL; event = event->next)
      if (event->data.type == type)
         return 1;
   return 0;
}

int get_next_event_type(void)
{
   return (q.first == NULL)
      ? 0
      : q.first->data.type;
}

/* Drops the first event of this type. Dropping the head moves the next
 * interrupt check to the new head; otherwise the check would come at the
 * dropped event's Count and take whatever is first then, early. */
void remove_event(int type)
{
   struct node* to_del;
   struct node* e = q.first;

   if (e == NULL)
      return;

   if (e->data.type == type)
   {
      q.first = e->next;
      free_node(&q.pool, e);
      set_next_interrupt_from_queue();
   }
   else
   {
      for(; e->next != NULL && e->next->data.type != type; e = e->next);

      if (e->next != NULL)
      {
         to_del = e->next;
         e->next = to_del->next;
         free_node(&q.pool, to_del);
      }
   }
}

/* Queues the wrap marker (SPECIAL_INT at Count 0) where Count 0 falls for
 * the current Count. add_interrupt_event_count always appends it, which is
 * right only while the wrap is more than half the Count range away: below
 * 0x80000000 the marker goes last and counts as passed (SPECIAL_done), above
 * it every event due after the wrap must come after the marker. */
static void queue_wrap_marker(void)
{
   uint32_t count = g_cp0_regs[CP0_COUNT_REG];
   struct node **link = &q.first;
   struct node *marker = alloc_node(&q.pool);

   if (marker == NULL)
   {
      DebugMessage(M64MSG_ERROR, "Failed to allocate node for new interrupt event");
      return;
   }
   marker->data.type = SPECIAL_INT;
   marker->data.count = 0;
   SPECIAL_done = count <= UINT32_C(0x80000000);

   if (count > UINT32_C(0x80000000))
      for (; *link != NULL; link = &(*link)->next)
      {
         uint32_t distance = (*link)->data.count - count;
         if (distance < UINT32_C(0x80000000) && distance >= 0u - count)
            break;
      }
   else
      while (*link != NULL)
         link = &(*link)->next;

   marker->next = *link;
   *link = marker;
}

/* A write of base to Count. Count is the only thing it changes: every event
 * keeps its distance in Count from now (VI, AI, PI, SI, SP and DP run on
 * their own clocks), Compare fires when the new Count reaches it, and the
 * wrap marker goes back to Count 0. The VI's own next_vi moves with the
 * queue. The new Count is in place before those
 * two are queued, since the queue order is taken relative to Count; the wrap
 * marker goes in first so that a Compare already passed waits behind it for
 * the next match; and next_interrupt follows the new head. */
void translate_event_queue(unsigned int base)
{
   struct node* e;

   remove_event(COMPARE_INT);
   remove_event(SPECIAL_INT);

   for(e = q.first; e != NULL; e = e->next)
   {
      e->data.count = (e->data.count - g_cp0_regs[CP0_COUNT_REG]) + base;
   }
   /* The VI keeps the Count of its next interrupt to schedule the one after
    * and to compute VI_CURRENT; it moves with the queue. */
   if (g_dev.sp.active) g_dev.sp.last_count += base - g_cp0_regs[CP0_COUNT_REG];
   g_dev.vi.next_vi = (g_dev.vi.next_vi - g_cp0_regs[CP0_COUNT_REG]) + base;
   /* Count writes change the epoch, preserving elapsed time for the RDP. */
   g_dev.dp.dpc_clock_last_count += base - g_cp0_regs[CP0_COUNT_REG];
   g_cp0_regs[CP0_COUNT_REG] = base;
   queue_wrap_marker();
   add_interrupt_event_count(COMPARE_INT, g_cp0_regs[CP0_COMPARE_REG]);
   set_next_interrupt_from_queue();
}

int save_eventqueue_infos(char *buf)
{
   int len;
   struct node* e;

   len = 0;

   for(e = q.first; e != NULL; e = e->next)
   {
      memcpy(buf + len    , &e->data.type , 4);
      memcpy(buf + len + 4, &e->data.count, 4);
      len += 8;
   }

   *((unsigned int*)&buf[len]) = 0xFFFFFFFF;
   return len+4;
}

int interrupt_wrap_marker_serviced(void)
{
   return SPECIAL_done;
}

void load_eventqueue_infos(char *buf, int serviced)
{
   int len = 0;
   clear_queue(&q);
   if (serviced >= 0)
   {
      struct node **tail = &q.first;
      /* A tagged checkpoint carries the exact service order, deadline and
       * wrap phase. Insertion would order a pending marker against the
       * loader's previous phase and could replace the serialized deadline. */
      SPECIAL_done = serviced;
      while (q.pool.index < POOL_CAPACITY)
      {
         uint32_t type;
         struct node *event;
         memcpy(&type, buf + len, 4);
         if (type == UINT32_MAX)
            break;
         event = alloc_node(&q.pool);
         event->data.type = type;
         memcpy(&event->data.count, buf + len + 4, 4);
         *tail = event;
         tail = &event->next;
         len += 8;
      }
      *tail = NULL;
      return;
   }
   while (*((unsigned int*)&buf[len]) != 0xFFFFFFFF)
   {
      int type = *((unsigned int*)&buf[len]);
      unsigned int count = *((unsigned int*)&buf[len+4]);
      add_interrupt_event_count(type, count);
      len += 8;
   }
}

void init_interrupt(void)
{
   SPECIAL_done = 1;
   /* Every caller sets next_interrupt afresh; a pending frame end survives
    * (it is taken at the next whole-instruction point). */
   frame_end_forced = 0;


   clear_queue(&q);
   add_interrupt_event_count(SPECIAL_INT, 0);
}

void check_interrupt(void)
{
   struct node* event;

   if (g_dev.r4300.mi.regs[MI_INTR_REG] & g_dev.r4300.mi.regs[MI_INTR_MASK_REG])
      g_cp0_regs[CP0_CAUSE_REG] |= CP0_CAUSE_IP2;
   else
      g_cp0_regs[CP0_CAUSE_REG] &= ~CP0_CAUSE_IP2;
   if ((g_cp0_regs[CP0_STATUS_REG] & (CP0_STATUS_IE | CP0_STATUS_EXL | CP0_STATUS_ERL)) != CP0_STATUS_IE) return;
   if (g_cp0_regs[CP0_STATUS_REG] & g_cp0_regs[CP0_CAUSE_REG] & UINT32_C(0xFF00))
   {
      event = alloc_node(&q.pool);

      if (event == NULL)
      {
         DebugMessage(M64MSG_ERROR, "Failed to allocate node for new interrupt event");
         return;
      }

      event->data.count = next_interrupt = g_cp0_regs[CP0_COUNT_REG];
      event->data.type = CHECK_INT;

      if (q.first == NULL)
      {
         q.first = event;
         event->next = NULL;
      }
      else
      {
         event->next = q.first;
         q.first = event;

      }
   }
}

/* Delivers an interrupt exception. A synchronous exception taken while the
 * interrupt was pending left its code in Cause, so the code is reset here
 * rather than relying on whoever raised the interrupt to clear it. CE is
 * cleared too: every exception writes it, 0 for all but coprocessor-unusable
 * ones (ares cpu/exceptions.cpp trigger(); n64-systemtest
 * exception_instructions "SoftwareInterrupt*" preset CE to 2 first). */
static void wrapped_exception_general(void)
{
   g_cp0_regs[CP0_CAUSE_REG] &= ~(CP0_CAUSE_EXCCODE_MASK | CP0_CAUSE_CE_MASK);
#ifdef NEW_DYNAREC
   if (r4300emu == CORE_DYNAREC)
   {
      g_cp0_regs[CP0_EPC_REG] = (pcaddr&~3)-(pcaddr&1)*4;
      g_cp0_regs_hi[CP0_EPC_REG] = cp0_upper_half_of(CP0_EPC_REG, g_cp0_regs[CP0_EPC_REG]);
      pcaddr = 0x80000180;
      tlb_set_status(g_cp0_regs[CP0_STATUS_REG] | CP0_STATUS_EXL);
      if(pcaddr&1)
         g_cp0_regs[CP0_CAUSE_REG] |= CP0_CAUSE_BD;
      else
         g_cp0_regs[CP0_CAUSE_REG] &= ~CP0_CAUSE_BD;
      pending_exception=1;
   }
   else
   {
      exception_general();
   }
#else
   exception_general();
#endif
}

void raise_maskable_interrupt(uint32_t cause)
{
   /* Asserting a line is not an exception; delivery sets ExcCode below. */
   g_cp0_regs[CP0_CAUSE_REG] |= cause;

   if (!(g_cp0_regs[CP0_STATUS_REG] & g_cp0_regs[CP0_CAUSE_REG] & UINT32_C(0xff00)))
      return;

   if ((g_cp0_regs[CP0_STATUS_REG] & (CP0_STATUS_IE | CP0_STATUS_EXL | CP0_STATUS_ERL)) != CP0_STATUS_IE)
      return;

   wrapped_exception_general();
}

static void special_int_handler(void)
{
   if (g_cp0_regs[CP0_COUNT_REG] > UINT32_C(0x10000000))
      return;

   SPECIAL_done = 1;
   remove_interrupt_event();
   add_interrupt_event_count(SPECIAL_INT, 0);
}

static void compare_int_handler(void)
{
   remove_interrupt_event();
   g_cp0_regs[CP0_COUNT_REG]+=count_per_op;
   add_interrupt_event_count(COMPARE_INT, g_cp0_regs[CP0_COMPARE_REG]);
   g_cp0_regs[CP0_COUNT_REG]-=count_per_op;

   raise_maskable_interrupt(CP0_CAUSE_IP7);
}

static void hw2_int_handler(void)
{
   /* Hardware Interrupt 2 -- remove interrupt event from queue */
   remove_interrupt_event();

   g_cp0_regs[CP0_STATUS_REG] = (g_cp0_regs[CP0_STATUS_REG] & ~(CP0_STATUS_SR | CP0_STATUS_TS | UINT32_C(0x00080000))) | CP0_STATUS_IM4;
   g_cp0_regs[CP0_CAUSE_REG] = (g_cp0_regs[CP0_CAUSE_REG] | CP0_CAUSE_IP4) & ~CP0_CAUSE_EXCCODE_MASK;

   wrapped_exception_general();
}

static void nmi_int_handler(void)
{
   /* Non Maskable Interrupt -- remove interrupt event from queue */
   remove_interrupt_event();
   /* setup r4300 Status flags: reset TS and SR, set BEV, ERL, and SR */
   tlb_set_status((g_cp0_regs[CP0_STATUS_REG] & ~(CP0_STATUS_SR | CP0_STATUS_TS | UINT32_C(0x00080000)))
      | (CP0_STATUS_ERL | CP0_STATUS_BEV | CP0_STATUS_SR));
   g_cp0_regs[CP0_CAUSE_REG]  = 0x00000000;
   /* simulate the soft reset code which would run from the PIF ROM */
   pifbootrom_hle_execute(&g_dev);
   g_dev.sp.active = 0;
   /* clear all interrupts, reset interrupt counters back to 0 */
   g_dev.dp.dpc_clock_last_count -= g_cp0_regs[CP0_COUNT_REG];
   g_cp0_regs[CP0_COUNT_REG] = 0;
   g_gs_vi_counter = 0;
   init_interrupt();

   g_dev.vi.delay = g_dev.vi.next_vi = 5000;
   add_interrupt_event_count(VI_INT, g_dev.vi.next_vi);

   /* clear the audio status register so that subsequent write_ai() calls will work properly */
   g_dev.ai.regs[AI_STATUS_REG] = 0;
   /* set ErrorEPC with the last instruction address */
   g_cp0_regs[CP0_ERROREPC_REG] = PC->addr;
   /* reset the r4300 internal state */
   if (r4300emu != CORE_PURE_INTERPRETER)
   {
      /* clear all the compiled instruction blocks and re-initialize */
      free_blocks();
      init_blocks();
   }
   /* adjust ErrorEPC if we were in a delay slot, and clear the delay_slot and dyna_interp flags */
   if(g_dev.r4300.delay_slot==1 || g_dev.r4300.delay_slot==3)
   {
      g_cp0_regs[CP0_ERROREPC_REG]-=4;
   }
   g_cp0_regs_hi[CP0_ERROREPC_REG] = cp0_upper_half_of(CP0_ERROREPC_REG, g_cp0_regs[CP0_ERROREPC_REG]);
   g_dev.r4300.delay_slot = 0;
   dyna_interp = 0;
   /* set next instruction address to reset vector */
   last_addr = UINT32_C(0xa4000040);
   generic_jump_to(UINT32_C(0xa4000040));

#ifdef NEW_DYNAREC
   if (r4300emu == CORE_DYNAREC)
   {
      g_cp0_regs[CP0_ERROREPC_REG]=(pcaddr&~3)-(pcaddr&1)*4;
      g_cp0_regs_hi[CP0_ERROREPC_REG] = cp0_upper_half_of(CP0_ERROREPC_REG, g_cp0_regs[CP0_ERROREPC_REG]);
      pcaddr = 0xa4000040;
      pending_exception = 1;
      invalidate_all_pages();
   }
#endif
}


#if defined(__x86_64__) && defined(DYNAREC) && !defined(NEW_DYNAREC)
#define RSP_IDLE_BATCHING 1
#include "plugin/plugin.h"

/* Count-budgeted RSP work across idle CPU wakes.
 *
 * The regular schedule wakes the RSP every 48 Count (rsp_slice_event). While
 * the x86-64 recompiler sits in an idle self-branch (BEQ zero, zero or J to
 * itself, NOP slot) those wakes are evenly spaced: each dispatch comes
 * 48 + 2 * CountPerOp Count after the last, the 48 the wake asks for plus the
 * branch and its slot. The loop touches no memory, so until the next queued
 * event nothing can observe the RSP. Its private instructions (everything but
 * BREAK, MTC0 and a semaphore read; rsp_plugin_functions.runPrivate stops
 * before one) can therefore run ahead across those wakes, and Count can jump
 * to the wake at which the regular schedule would issue the first
 * instruction that is not private, or to the last wake before the next event.
 * rsp_idle_slice_event then performs that wake as usual. The RSP, CPU and
 * queue state afterwards are those of the regular schedule.
 *
 * Returns the instructions issued ahead (0 when the conditions do not hold:
 * another engine or RSP plugin, a pending frame end or delay slot, a branch
 * that is not the idle form, or a wake that is not recent). */
static unsigned run_idle_private(void)
{
   struct rsp_core *sp = &g_dev.sp;
   uint32_t now = g_cp0_regs[CP0_COUNT_REG];
   uint32_t pc, *op, initial_ticks;
   unsigned stride, steps, maximum, consumed;

   if (!sp->active || !rsp.runPrivate ||
       r4300emu != CORE_DYNAREC || frame_end_pending || frame_end_forced ||
       g_dev.r4300.delay_slot || interrupt_unsafe_state || dyna_interp ||
       no_compiled_jump || stop || !PC || PC->addr != last_addr ||
       !(PC->ops == current_instruction_table.BEQ_IDLE ||
         PC->ops == current_instruction_table.J_IDLE))
      return 0;
   pc = PC->addr;
   if ((pc & 0xc0000000) != 0x80000000 || (pc & 0x1fffffffu) >= 0x7ffffc ||
       (pc & 0xfff) == 0xffc || invalid_code[pc >> 12] ||
       !q.first || !next_interrupt || next_interrupt <= now ||
       next_interrupt - now > 0x40000000 || now - sp->last_count > 1024 ||
       count_per_op == 0 || count_per_op > 16)
      return 0;
   /* The words themselves, not just the decoded op: BEQ zero, zero, -1 or
    * J to itself, then a NOP. */
   op = g_dev.ri.rdram.dram + ((pc & 0x7fffff) >> 2);
   if (op[1] || (op[0] != 0x1000ffff && op[0] != (0x08000000 | ((pc >> 2) & 0x3ffffff))))
      return 0;

   stride = 48 + 2 * count_per_op;
   steps = (next_interrupt - now - 1) / stride;
   if (steps > 64)
      steps = 64;
   if (!steps)
      return 0;
   /* Budget the regular schedule grants by the last of those wakes. */
   initial_ticks = 4 * (now - sp->last_count) + sp->phase;
   maximum = (initial_ticks + 4 * stride * steps) / 3;
   consumed = rsp.runPrivate(maximum);
   if (consumed != maximum)
   {
      /* The first wake whose budget reaches the stopping instruction. */
      unsigned first_barrier = 3 * (consumed + 1);
      steps = first_barrier <= initial_ticks ? 0 :
              (first_barrier - initial_ticks + 4 * stride - 1) / (4 * stride);
   }
   g_cp0_regs[CP0_COUNT_REG] = now + stride * steps;
   if (consumed)
   {
      ++rsp_slice_stats.idle_batches;
      rsp_slice_stats.idle_skipped += steps;
      rsp_slice_stats.idle_issued += consumed;
   }
   return consumed;
}
#endif

void gen_interrupt(void)
{
   if (stop == 1)
   {
      g_gs_vi_counter = 0; /* debug */
      dyna_stop();
   }

   if (frame_end_forced)
   {
      frame_end_forced = 0;
      next_interrupt = frame_end_next_interrupt;
      /* Called only for the pending frame end: nothing else is due. */
      if ((int)(g_cp0_regs[CP0_COUNT_REG] - next_interrupt) < 0)
      {
         if (frame_end_can_switch())
            switch_to_frontend_if_pending();
         else
            force_interrupt_check();
         return;
      }
   }

   if (!interrupt_unsafe_state)
   {
      if (reset_hard_job)
      {
         reset_hard();
         reset_hard_job = 0;
         switch_to_frontend_if_pending();
         return;
      }
   }

   if (skip_jump)
   {
      uint32_t dest  = skip_jump;
      uint32_t count = g_cp0_regs[CP0_COUNT_REG];
      skip_jump = 0;

      next_interrupt = (q.first->data.count > count 
            || (count - q.first->data.count) < UINT32_C(0x80000000))
         ? q.first->data.count
         : 0;

      last_addr = dest;
      generic_jump_to(dest);
      switch_to_frontend_if_pending();
      return;
   } 

   switch(q.first->data.type)
   {
      case SPECIAL_INT:
         special_int_handler();
         break;

      case VI_INT:
         rdp_sync_clock(&g_dev.dp, g_cp0_regs[CP0_COUNT_REG]);
         remove_interrupt_event();
         vi_vertical_interrupt_event(&g_dev.vi);
         /* The frame ends here; the frontend gets control below, or once the
          * instruction (or branch) running this check has finished. */
         frame_end_pending = 1;
         break;

      case COMPARE_INT:
         compare_int_handler();
         break;

      case CHECK_INT:
         remove_interrupt_event();
         /* The check was queued when an interrupt became pending; take it
          * only if it still is, and is still enabled, now that it fires. */
         raise_maskable_interrupt(0);
         break;

      case SI_INT:
         remove_interrupt_event();
         si_end_of_dma_event(&g_dev.si);
         break;

      case PI_INT:
         remove_interrupt_event();
         pi_end_of_dma_event(&g_dev.pi);
         break;

      case AI_INT:
         remove_interrupt_event();
         ai_end_of_dma_event(&g_dev.ai);
         break;

      case RSP_SLICE_INT:
         remove_interrupt_event();
#ifdef RSP_IDLE_BATCHING
         rsp_idle_slice_event(&g_dev.sp, run_idle_private());
#else
         rsp_slice_event(&g_dev.sp);
#endif
         break;

      case SP_INT:
         remove_interrupt_event();
         rsp_interrupt_event(&g_dev.sp);
         break;

      case DP_INT:
         remove_interrupt_event();
         rdp_interrupt_event(&g_dev.dp);
         break;

      case HW2_INT:
         hw2_int_handler();
         break;

      case NMI_INT:
         nmi_int_handler();
         break;

      case CART_INT:
         g_cp0_regs[CP0_CAUSE_REG] |= 0x00000800; /* set IP3 */
         g_cp0_regs[CP0_CAUSE_REG] &= 0xFFFFFF83; /* mask out old exception code */
         remove_interrupt_event();

#if 0
         if (dd_end_of_dma_event(&g_dd) == 1)
         {
            remove_interrupt_event();
            g_cp0_regs[CP0_CAUSE_REG] &= ~0x00000800;
         }
#endif
         break;

      default:
         DebugMessage(M64MSG_ERROR, "Unknown interrupt queue event type %.8X.", q.first->data.type);
         remove_interrupt_event();
         wrapped_exception_general();
         break;
   }

   switch_to_frontend_if_pending();
}

/* A frontend writes new instruction words through its RDRAM pointer at VI.
 * Nothing reports the writes, so an engine that keeps compiled code has to
 * compare its source when it next enters the block. (A write behind the back
 * of the block that is running is outside that contract: ADR-0032.) */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>
#include "support/cpu_harness.h"
#include "main/savestates.h"
#include "main/device.h"
#include "main/main.h"
#include "r4300/interrupt.h"
#include "r4300/cp0.h"

enum { CAP = 24 << 20 };
enum { PLAIN, SAVER, LOADER, LEGACY_LOADER };
#define FLAG 0x80006000u
#define VA 0x400000u
static unsigned char *anchor, *reference, *observed;
static int lane, armed, frame;

static void save(unsigned char *p)
{
   if (!savestates_save_m64p(p,CAP)) _exit(3);
}

static void vi(void)
{
   if (!armed || frame) return;
   if (lane>=LOADER) {
      size_t size = savestates_get_m64p_size();
      ++frame;
      if (lane == LEGACY_LOADER) {
         /* Strip just PRIQ. A file from before PRIQ rebuilds the queue by
          * insertion, but its master clock still shows that the wrap marker
          * was pending, so it resumes with the marker ahead of the due VI,
          * as the exact checkpoint does, whatever this session's phase. */
         size_t legacy = size - SAVESTATE_IRQ_CHUNK_SIZE;
         if (memcmp(anchor+legacy,"PRIQ",4) ||
             !savestates_load_m64p(anchor,legacy) || get_next_event_type()!=SPECIAL_INT)
            _exit(9);
         _exit(0);
      }
      if (!savestates_load_m64p(anchor,savestates_get_m64p_size())) _exit(5);
      save(observed);
      if (memcmp(anchor,observed,savestates_get_m64p_size())) {
         fprintf(stderr,"state changed on immediate wrap-window restore\n");
         _exit(8);
      }
      return;
   }
   if (cpu_harness_cp0(9)>0x100 || interrupt_wrap_marker_serviced()) _exit(4);
   ++frame;
   cpu_harness_write_word(0x3104,mips_addiu(S1,S1,7));
   cpu_harness_write_word(0x5000,mips_addiu(S2,S2,7));
   cpu_harness_write_word(0x10000,mips_addiu(S3,S3,7));
   cpu_harness_write_word(FLAG,1);
   if (lane==SAVER) save(anchor);

}

static void hook(void)
{
   switch (cpu_harness_gpr(T7)) {
   case 0: /* Park the fresh loader before it compiles any tested routine. */
   case 1:
      armed=1;
      remove_event(VI_INT);
      g_dev.vi.next_vi=cpu_harness_cp0(9)+48;
      add_interrupt_event_count(VI_INT,g_dev.vi.next_vi);
      break;
   case 2:
      if (frame!=1 || cpu_harness_gpr(S1)!=8 || cpu_harness_gpr(S2)!=8 ||
          cpu_harness_gpr(S3)!=8)
      {
         fprintf(stderr,"lane %d frame %d S1/S2/S3 %llu/%llu/%llu\n",
                 lane,frame,(unsigned long long)cpu_harness_gpr(S1),(unsigned long long)cpu_harness_gpr(S2),
                 (unsigned long long)cpu_harness_gpr(S3));
         _exit(6);
      }
      save(lane==PLAIN?reference:observed);
      cpu_harness_stop();
   }
}
static void call(struct mips_program *p,unsigned pc)
{
   emit_li(p,T6,pc); emit(p,mips_jalr(RA,T6)); emit(p,0);
}
static int run(void)
{
   struct mips_program p={0};
   uint32_t a[]={mips_jr(RA),mips_addiu(S1,S1,1)};
   uint32_t b[]={mips_jr(RA),mips_addiu(S2,S2,1)};
   uint32_t c[]={mips_addiu(S3,S3,1),mips_jr(RA),0};
   size_t loop;
   cpu_harness_load(0x3100,a,2); cpu_harness_load(0x4ffc,b,2);
   cpu_harness_load(0x10000,c,3);
   emit_li(&p,S0,CPU_HARNESS_HOOK);
   if (lane>=LOADER) {
      emit(&p,mips_sw(R0,0,S0));
      emit(&p,mips_beq(R0,R0,-1)); emit(&p,0);
   }
   emit_li(&p,T4,VA); emit(&p,mips_mtc0(T4,10));
   emit_li(&p,T4,(0x10000>>6)|0x1f); emit(&p,mips_mtc0(T4,2));
   emit(&p,mips_mtc0(R0,3)); emit(&p,mips_mtc0(R0,5)); emit(&p,mips_mtc0(R0,0)); emit(&p,mips_tlbwi());
   call(&p,0x80003100); call(&p,0x80004ffc); call(&p,VA);
   emit_li(&p,T4,0xffffff80); emit(&p,mips_mtc0(T4,9));
   emit(&p,mips_addiu(T7,R0,1)); emit(&p,mips_sw(R0,0,S0));
   /* Retire past Count zero before the next branch polls the due VI.
    * The wrap marker is still pending when the frontend receives control. */
   for (int i=0;i<96;++i) emit(&p,mips_addiu(T3,T3,1));
   emit_li(&p,T4,FLAG); loop=p.count;
   emit(&p,mips_lw(T5,0,T4)); emit(&p,mips_beq(T5,R0,(int)(loop-p.count-1))); emit(&p,0);
   call(&p,0x80003100); call(&p,0x80004ffc); call(&p,VA);
   emit(&p,mips_addiu(T7,R0,2)); emit(&p,mips_sw(R0,0,S0));
   cpu_harness_set_hook(hook); cpu_harness_set_frame_hook(vi);
   return cpu_harness_run(ENGINE_PURE,p.words,p.count,0x1000) && frame==1;
}
/* At Count zero these two scheduler histories have identical old fields
 * (Count, next_interrupt and every event), yet inserting the same event
 * two ticks later yields different service orders. */
static int phase_is_independent(void)
{
   uint32_t before[2][EVENT_QUEUE_SAVE_SIZE/4] = {{0}};
   uint32_t after[2][EVENT_QUEUE_SAVE_SIZE/4] = {{0}};
   for (int wrapped=0; wrapped<2; ++wrapped) {
      r4300_cp0_regs()[9]=wrapped ? UINT32_MAX-1 : 0;
      init_interrupt();
      r4300_cp0_regs()[9]=0;
      add_interrupt_event_count(VI_INT, 100);
      save_eventqueue_infos((char *)before[wrapped]);
      if (*r4300_next_interrupt()!=0) return 0;
      r4300_cp0_regs()[9]=2;
      add_interrupt_event_count(PI_INT, 8);
      save_eventqueue_infos((char *)after[wrapped]);
   }
   return !memcmp(before[0],before[1],sizeof before[0]) &&
           memcmp(after[0],after[1],sizeof after[0]);
}

int main(void)
{
   if (!phase_is_independent()) return 1;
   anchor=mmap(NULL,3*CAP,PROT_READ|PROT_WRITE,MAP_ANONYMOUS|MAP_SHARED,-1,0);
   if (anchor==MAP_FAILED) return 1;
   reference=anchor+CAP; observed=reference+CAP;
   for (lane=PLAIN;lane<=LEGACY_LOADER;++lane) {
      int status; pid_t child=fork();
      if (!child) _exit(run()?0:7);
      if (child<0 || waitpid(child,&status,0)!=child || status ||
          ((lane==SAVER || lane==LOADER) && memcmp(reference,observed,CAP))) {
         fprintf(stderr,"opaque resume lane %d status %d\n",lane-PLAIN,status);
         return 1;
      }
   }
   return 0;
}

/* A frontend writes new instruction words through its RDRAM pointer at VI.
 * A device also changes a later instruction while a mapped trace is live. */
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
#include "r4300/tlb.h"

enum { CAP = 24 << 20 };
enum { PLAIN, SAVER, LOADER };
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
   if (lane==LOADER) {
      ++frame;
      if (!savestates_load_m64p(anchor,savestates_get_m64p_size())) _exit(5);
      return;
   }
   if (cpu_harness_cp0(9)<0xfffff000u) _exit(4);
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
      cpu_harness_write_word(0x8008,mips_addiu(S4,S4,7));
      break;
   case 3:
      /* Model a mapping change in a synchronous C handler. No notification
       * reaches the currently running native code; old backing stays intact. */
      tlb_LUT_r[VA>>12]=0x80012fffu;
      break;
   case 4:
      if (frame!=1 || cpu_harness_gpr(S1)!=8 || cpu_harness_gpr(S2)!=8 ||
          cpu_harness_gpr(S3)!=8 || cpu_harness_gpr(S4)!=7 || cpu_harness_gpr(S6)!=9)
         _exit(6);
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
   uint32_t live[]={mips_sw(R0,0,S0),mips_addiu(S4,R0,0),mips_addiu(S4,S4,1),mips_jr(RA),0};
   uint32_t remap[]={mips_sw(R0,0,S0),mips_addiu(S6,R0,1),mips_jr(RA),0};
   size_t loop;
   cpu_harness_load(0x3100,a,2); cpu_harness_load(0x4ffc,b,2);
   cpu_harness_load(0x10000,c,3); cpu_harness_load(0x8000,live,5);
   cpu_harness_load(0x10100,remap,4);
   remap[1]=mips_addiu(S6,R0,9); cpu_harness_load(0x12100,remap,4);
   emit_li(&p,S0,CPU_HARNESS_HOOK);
   if (lane==LOADER) {
      emit(&p,mips_sw(R0,0,S0));
      emit(&p,mips_beq(R0,R0,-1)); emit(&p,0);
   }
   emit_li(&p,T4,VA); emit(&p,mips_mtc0(T4,10));
   emit_li(&p,T4,(0x10000>>6)|0x1f); emit(&p,mips_mtc0(T4,2));
   emit(&p,mips_mtc0(R0,3)); emit(&p,mips_mtc0(R0,5)); emit(&p,mips_mtc0(R0,0)); emit(&p,mips_tlbwi());
   call(&p,0x80003100); call(&p,0x80004ffc); call(&p,VA);
   emit_li(&p,T4,0xffffff00); emit(&p,mips_mtc0(T4,9));
   emit(&p,mips_addiu(T7,R0,1)); emit(&p,mips_sw(R0,0,S0));
   emit_li(&p,T4,FLAG); loop=p.count;
   emit(&p,mips_lw(T5,0,T4)); emit(&p,mips_beq(T5,R0,(int)(loop-p.count-1))); emit(&p,0);
   call(&p,0x80003100); call(&p,0x80004ffc); call(&p,VA);
   emit(&p,mips_addiu(T7,R0,2)); call(&p,0x80008000);
   emit(&p,mips_addiu(T7,R0,3)); call(&p,VA+0x100);
   emit(&p,mips_addiu(T7,R0,4)); emit(&p,mips_sw(R0,0,S0));
   cpu_harness_set_hook(hook); cpu_harness_set_frame_hook(vi);
   return cpu_harness_run(ENGINE_DYNAREC,p.words,p.count,0x1000) && frame==1;
}
int main(void)
{
   anchor=mmap(NULL,3*CAP,PROT_READ|PROT_WRITE,MAP_ANONYMOUS|MAP_SHARED,-1,0);
   if (anchor==MAP_FAILED) return 1;
   reference=anchor+CAP; observed=reference+CAP;
   for (lane=PLAIN;lane<=LOADER;++lane) {
      int status; pid_t child=fork();
      if (!child) _exit(run()?0:7);
      if (child<0 || waitpid(child,&status,0)!=child || status ||
          (lane!=PLAIN && memcmp(reference,observed,CAP))) {
         fprintf(stderr,"opaque resume lane %d status %d\n",lane-PLAIN,status);
         return 1;
      }
   }
   return 0;
}

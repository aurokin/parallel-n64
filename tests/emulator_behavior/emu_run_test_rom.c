/* Runs a test ROM on one CPU engine without a frontend, a renderer or input,
 * and prints what the ROM sent to the IS-Viewer. A run of n64-systemtest
 * takes seconds here and minutes in a frontend session, so this is the tool
 * for working on the CPU; tools/conformance/run_test_roms.py stays the gate.
 *
 *   emu_run_test_rom ROM [--engine NAME] [--rsp cxd4|parallel] [--accurate]
 *                    [--cpu-time SETTING] [--frames N] [--until TEXT]
 *                    [--rdram FILE] [--bjit-inline MASK]
 *
 * --accurate is N64 speed as the core's option gives it, the CPU cost model
 * included. The cached interpreter does not charge that model, and the core
 * runs the block JIT in its place, so the two are refused together.
 *
 * It ends after N frames (default 3600) or once a printed line contains TEXT.
 * The last line states how it ended and what the screen decoders need: r30
 * and the VI's status, origin and width. --rdram writes the end state of RDRAM, big-endian.
 * RDP commands are not drawn, so tests that read back a picture fail here.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "support/cpu_harness.h"
#include "api/callbacks.h"
#include "api/m64p_types.h"
#include "main/device.h"
#include "main/machine_time.h"
#include "main/main.h"
#include "main/util.h"
#include "memory/memory.h"
#include "plugin/plugin.h"
#include "r4300/bjit/bjit.h"
#include "r4300/cpu_time_model.h"
#include "ri/rdram_bus.h"

extern RSP_INFO rsp_info;   /* plugin.c */
/* emu_run_test_rom_rdp.cpp */
extern void emu_run_test_rom_ingest(const void *dram, const void *dmem, const uint32_t *start, uint32_t *end,
      uint32_t *current, uint32_t *status, void (*raise_dp_interrupt)(void *));

static enum rsp_plugin_type rsp_wanted = RSP_CXD4;
static int accurate;

static void raise_dp_interrupt(void *unused)
{
   (void)unused;
   g_dev.r4300.mi.regs[MI_INTR_REG] |= MI_INTR_DP;
   gfx_info.CheckInterrupts();
}

static void process_rdp_list(void)
{
   uint32_t *dpc = g_dev.dp.dpc_regs;
   emu_run_test_rom_ingest(g_dev.ri.rdram.dram, g_dev.sp.mem, &dpc[DPC_START_REG], &dpc[DPC_END_REG],
         &dpc[DPC_CURRENT_REG], &dpc[DPC_STATUS_REG], raise_dp_interrupt);
}

static const char *until;
static unsigned long frames, frame_limit = 3600;
static const char *ending = "frame limit";

static void on_message(void *context, int level, const char *message)
{
   (void)context;
   if (strncmp(message, "isviewer", 8) && level > M64MSG_WARNING)
      return;
   puts(message);
   if (until && strstr(message, until))
   {
      ending = "text seen";
      cpu_harness_stop();
   }
}

static void on_frame(void)
{
   if (++frames >= frame_limit)
      cpu_harness_stop();
}

static void connect_rsp(void)
{
   plugin_connect_all(rsp_wanted);
   gfx.processRDPList = process_rdp_list;
   rsp_info.RDRAM = (unsigned char *)g_dev.ri.rdram.dram;
   rsp.initiateRSP(rsp_info, NULL);
}

static uint8_t *load_rom(const char *path, size_t *size)
{
   FILE *f = fopen(path, "rb");
   uint8_t *image;
   long length;

   if (!f)
      return NULL;
   fseek(f, 0, SEEK_END);
   length = ftell(f);
   rewind(f);
   /* A read may go past an odd-sized image's end by a word. */
   *size = ((size_t)length + 0xFFFF) & ~(size_t)0xFFFF;
   image = calloc(1, *size + 8);
   if (!image || fread(image, 1, (size_t)length, f) != (size_t)length)
      return NULL;
   fclose(f);
   if (image[0] != 0x80)
      return NULL;   /* only big-endian .z64 images */
   swap_buffer(image, 4, *size / 4);
   return image;
}

int main(int argc, char **argv)
{
   const char *path = NULL, *cpu_time = NULL, *rdram_path = NULL;
   enum cpu_engine engine = ENGINE_BLOCK_JIT;
   struct device_time_switches switches;
   char text[1024];
   uint8_t *rom;
   size_t size, i;
   int a;

   for (a = 1; a < argc; ++a)
   {
      const char *value = a + 1 < argc ? argv[a + 1] : NULL;
      if (!strcmp(argv[a], "--accurate")) { accurate = 1; continue; }
      if (argv[a][0] != '-') { path = argv[a]; continue; }
      if (!value) goto usage;
      ++a;
      if (!strcmp(argv[a - 1], "--engine"))
      {
         for (i = 0; i < 5; ++i)
            if (cpu_engine_names[i] && !strcmp(value, cpu_engine_names[i]))
               break;
         if (i == 5) goto usage;
         engine = (enum cpu_engine)i;
      }
      else if (!strcmp(argv[a - 1], "--rsp"))
      {
         if (!strcmp(value, "cxd4")) rsp_wanted = RSP_CXD4;
#ifdef CPU_HARNESS_PARALLEL_RSP
         else if (!strcmp(value, "parallel")) rsp_wanted = RSP_PARALLEL;
#endif
         else goto usage;
      }
      else if (!strcmp(argv[a - 1], "--cpu-time")) cpu_time = value;
      else if (!strcmp(argv[a - 1], "--frames")) frame_limit = strtoul(value, NULL, 0);
      else if (!strcmp(argv[a - 1], "--until")) until = value;
      else if (!strcmp(argv[a - 1], "--rdram")) rdram_path = value;
      else if (!strcmp(argv[a - 1], "--bjit-inline")) bjit_config.inline_mask = (unsigned)strtoul(value, NULL, 0);
      else goto usage;
   }
   if (!path || !(rom = load_rom(path, &size)))
      goto usage;

   setvbuf(stdout, NULL, _IOLBF, 0);
   setenv("PARALLEL_N64_ISVIEWER", "1", 0);
   SetDebugCallback(on_message, NULL);
   cpu_harness_claim_block_jit_variant();
   cpu_time = cpu_time_resolve(cpu_time, accurate);
   if (cpu_time && strcmp(cpu_time, "0") && engine == ENGINE_CACHED)
   {
      fprintf(stderr, "the cached interpreter has no CPU cost model\n");
      return 2;
   }
   if (cpu_time && !cpu_time_configure(cpu_time, text, sizeof(text)))
   {
      fprintf(stderr, "--cpu-time: %s\n", text);
      return 2;
   }
   rdram_bus_wanted = cpu_time != NULL;
   switches = accurate_timing_switches(accurate, NULL, NULL, NULL);
   machine_time_apply(&g_dev, &switches);
   cpu_harness_set_prepare_hook(connect_rsp);
   cpu_harness_set_frame_hook(on_frame);
   cpu_harness_run_rom(engine, rom, size);

   if (rdram_path)
   {
      FILE *f = fopen(rdram_path, "wb");
      uint32_t *memory = g_dev.ri.rdram.dram;
      swap_buffer(memory, 4, CPU_HARNESS_RDRAM_SIZE / 4);
      if (!f || fwrite(memory, 1, CPU_HARNESS_RDRAM_SIZE, f) != CPU_HARNESS_RDRAM_SIZE || fclose(f))
      {
         perror(rdram_path);
         return 2;
      }
   }
   printf("end: %s, frames %lu, engine %s, r30 %lld, vi %x %x %x %x\n", ending, frames, cpu_engine_names[engine],
          (long long)cpu_harness_gpr(30), g_dev.vi.regs[VI_STATUS_REG], g_dev.vi.regs[VI_ORIGIN_REG], g_dev.vi.regs[VI_WIDTH_REG],
          g_dev.vi.regs[VI_Y_SCALE_REG]);
   return 0;

usage:
   fprintf(stderr, "usage: emu_run_test_rom ROM.z64 [--engine pure_interpreter|cached_interpreter|block_jit]\n"
           "  [--rsp cxd4|parallel] [--accurate] [--cpu-time SETTING] [--frames N] [--until TEXT]\n"
           "  [--rdram FILE] [--bjit-inline MASK]\n");
   return 2;
}

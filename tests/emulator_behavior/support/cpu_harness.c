/* See cpu_harness.h. Links the core's CPU, memory and device sources; the
 * libretro frontend, plugins and input glue are replaced by inert stubs. */
#include "cpu_harness.h"

#include <setjmp.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#include "api/m64p_types.h"
#include "main/device.h"
#include "main/main.h"
#include "memory/memory.h"
#include "r4300/cached_interp.h"
#include "r4300/cp0_private.h"
#include "r4300/r4300.h"
#include "r4300/recomp.h"
#include "rsp/rsp_core.h"
#include "rsp/rsp_state.h"
#include "vi/vi_controller.h"
#include "libretro_memory.h"
#include "plugin/plugin.h"
#include "pifbootrom/pifbootrom.h"

const char *const cpu_engine_names[5] = { "pure_interpreter", "cached_interpreter", "dynamic_recompiler", NULL, "block_jit" };

/* ---- frontend and plugin stubs ---------------------------------------- */
/* The core's option lookups go through the frontend's environment callback;
 * "no such option" selects every default. */
static int no_environment(unsigned cmd, void *data) { (void)cmd; (void)data; return 0; }
int (*environ_cb)(unsigned, void *) = no_environment;
void *input_cb, *poll_cb;
int alternate_mapping, pad_present[4], pad_pak_types[4], rumble;
int astick_deadzone, astick_sensitivity, astick_snap_active;
int astick_snap_max_angle, astick_snap_min_displacement_percent;
struct { int dummy[64]; } rsp_conf;
save_memory_data saved_memory;
int retro_stop_stepping(void) { return 0; }
const char *retro_get_system_directory(void) { return "."; }
void set_audio_format_via_libretro(void *u, unsigned int f, unsigned int b) { (void)u; (void)f; (void)b; }
void push_audio_samples_via_libretro(void *u, const void *b, size_t s) { (void)u; (void)b; (void)s; }
#define STUB(name) int name(void) { return 0; }
STUB(parallelInitiateGFX) STUB(parallelViWidthChanged) STUB(parallelViStatusChanged)
STUB(parallelUpdateScreen) STUB(parallelShowCFB) STUB(parallelSetRenderingCallback)
STUB(parallelRomOpen) STUB(parallelRomClosed) STUB(parallelReadScreen2)
STUB(parallelRSPSetState) STUB(parallelRSPRomClosed) STUB(parallelRSPPluginGetVersion)
STUB(parallelRSPInitiateRSP) STUB(parallelRSPGetState) STUB(parallelRSPDoRspCycles)
STUB(parallelProcessRDPList) STUB(parallelProcessDList) STUB(parallelPluginGetVersion)
STUB(parallelMoveScreen) STUB(parallelFBWrite) STUB(parallelFBRead)
STUB(parallelFBGetFrameBufferInfo) STUB(parallelChangeWindow)
STUB(cxd4SetState) STUB(cxd4RomClosed) STUB(cxd4PluginGetVersion)
STUB(cxd4InitiateRSP) STUB(cxd4GetState) STUB(cxd4DoRspCycles)
STUB(egcvip_get_input) STUB(egcvip_is_connected) STUB(inputPluginGetVersion)
STUB(inputControllerCommand) STUB(inputInitiateControllers) STUB(inputReadController)
STUB(inputRomClosed) STUB(inputRomOpen)

/* Every plugin entry point becomes a no-op returning 0. */
static int plugin_noop(void) { return 0; }
static void stub_plugin_table(void *table, size_t size)
{
   size_t i;
   for (i = 0; i < size / sizeof(void (*)(void)); ++i)
      ((int (**)(void))table)[i] = plugin_noop;
}

/* An idle RSP with power-on registers, so savestates (whose RSP trailer asks
 * the plugin for its registers) can be written and loaded. */
static struct rsp_arch_state harness_rsp_registers;
static int harness_rsp_get_state(struct rsp_arch_state *state) { *state = harness_rsp_registers; return 1; }
static void harness_rsp_set_state(const struct rsp_arch_state *state) { harness_rsp_registers = *state; }

/* ---- machine ----------------------------------------------------------- */
static uint32_t harness_rdram[CPU_HARNESS_RDRAM_SIZE / 4];
/* The cartridge is 8 KB, followed by inaccessible address space up to the end
 * of the cartridge window. fast_mem_access does not bound cartridge reads, so
 * a program that jumps far into the window would otherwise execute whatever
 * host memory lies there; a generated case can do that, and what it ran
 * would depend on earlier cases. Now such a fetch faults, every time. */
#define HARNESS_ROM_SIZE 0x2000
#define HARNESS_ROM_WINDOW 0x10000000
static uint8_t *harness_rom;
static void reserve_rom(void)
{
   void *window;
   if (harness_rom)
      return;
   window = mmap(NULL, HARNESS_ROM_WINDOW, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
   if (window == MAP_FAILED || mprotect(window, HARNESS_ROM_SIZE, PROT_READ | PROT_WRITE))
   {
      perror("cpu_harness: cartridge window");
      abort();
   }
   harness_rom = (uint8_t *)window;
}
static uint8_t harness_eeprom[0x200], harness_sram[0x8000], harness_flash[0x20000];
static int64_t seeded_gpr[32];
static uint32_t seeded_cp0[32];
static uint32_t seeded_cp0_mask;
static int stopped;
static void (*harness_hook)(void);
static void (*frame_hook)(void);
static void (*prepare_hook)(void);
static int fault_recovery;
static sigjmp_buf fault_jump;

void cpu_harness_set_prepare_hook(void (*hook)(void)) { prepare_hook = hook; }
void cpu_harness_set_fault_recovery(int enabled) { fault_recovery = enabled; }

void cpu_harness_set_frame_hook(void (*hook)(void)) { frame_hook = hook; }

/* The libretro glue's retro_return: the core yields to the frontend here.
 * just_flipping is the renderer's mid-frame present, which stays inside
 * retro_run; otherwise this is the frame end (the VI), where the frontend
 * gets control between retro_run calls and may save or load a state. The
 * frame hook runs here, with the CPU's frames below it on the stack, as the
 * frontend runs while the emulation coroutine is parked. */
int retro_return(bool just_flipping)
{
   if (stop)
      return 0;
   if (!just_flipping && frame_hook)
      frame_hook();
   return 0;
}

void cpu_harness_set_hook(void (*hook)(void)) { harness_hook = hook; }

static void hook_handler(void)
{
   if (harness_hook)
      harness_hook();
}
static struct { uint32_t address; uint32_t word; } queued[8192];
static size_t queued_count;

void cpu_harness_load(uint32_t address, const uint32_t *words, size_t count)
{
   size_t i;
   for (i = 0; i < count && queued_count < sizeof(queued) / sizeof(queued[0]); ++i) {
      queued[queued_count].address = address + 4 * (uint32_t)i;
      queued[queued_count++].word = words[i];
   }
}

static void stop_handler(void)
{
   stopped = 1;
   stop = 1;
   if (r4300emu == CORE_DYNAREC)
      dyna_stop();
}

static void hang_handler(int sig)
{
   (void)sig;
   static const char msg[] = "cpu_harness: program did not stop (hang)\n";
   if (fault_recovery)
      siglongjmp(fault_jump, 1);
   if (write(2, msg, sizeof(msg) - 1)) {}
   _exit(3);
}

static void fault_handler(int sig)
{
   (void)sig;
   siglongjmp(fault_jump, 1);
}

/* The handlers run on their own stack so that a stack overflow is caught too. */
/* Seconds a run may take before it counts as a hang: 5, or
 * CPU_HARNESS_ALARM, for hosts that run the harness slowly (an emulator
 * such as qemu-user). */
static unsigned run_alarm_seconds(void)
{
   const char *text = getenv("CPU_HARNESS_ALARM");
   const unsigned long seconds = text ? strtoul(text, NULL, 10) : 0;
   return seconds ? (unsigned)seconds : 5;
}

static void install_fault_handlers(int enabled)
{
   static const int signals[] = { SIGSEGV, SIGBUS, SIGFPE, SIGILL };
   static char stack[64 * 1024];
   struct sigaction action;
   stack_t alternate = { stack, 0, sizeof(stack) };
   size_t i;
   memset(&action, 0, sizeof(action));
   sigemptyset(&action.sa_mask);
   action.sa_handler = enabled ? fault_handler : SIG_DFL;
   action.sa_flags = enabled ? SA_ONSTACK | SA_NODEFER : 0;
   if (enabled)
      sigaltstack(&alternate, NULL);
   for (i = 0; i < sizeof(signals) / sizeof(signals[0]); ++i)
      sigaction(signals[i], &action, NULL);
}

void cpu_harness_set_gpr(unsigned index, uint64_t value) { seeded_gpr[index] = (int64_t)value; }
uint64_t cpu_harness_gpr(unsigned index) { return (uint64_t)reg[index]; }
uint32_t cpu_harness_cp0(unsigned index) { return g_cp0_regs[index]; }
void cpu_harness_set_cp0(unsigned index, uint32_t value) { seeded_cp0[index] = value; seeded_cp0_mask |= 1u << index; }
uint32_t cpu_harness_read_word(uint32_t physical_address) { return harness_rdram[(physical_address & 0x7FFFFF) / 4]; }
void cpu_harness_write_word(uint32_t physical_address, uint32_t value) { harness_rdram[(physical_address & 0x7FFFFF) / 4] = value; }

void cpu_harness_install_handlers(void)
{
   writemem[CPU_HARNESS_STOP >> 16] = stop_handler;
   writemem[CPU_HARNESS_HOOK >> 16] = hook_handler;
   writememb[CPU_HARNESS_STOP >> 16] = stop_handler;
   writememh[CPU_HARNESS_STOP >> 16] = stop_handler;
   writememd[CPU_HARNESS_STOP >> 16] = stop_handler;
}

void cpu_harness_stop(void)
{
   stop_handler();
}

/* With boot_words, the program is the ROM's boot code (copied to DMEM 0x40 at
 * power-on here, and by pifbootrom_hle_execute at every reset); otherwise a
 * stub at DMEM 0x40 jumps to the RDRAM program. */
void cpu_harness_set_boot(const uint32_t *words, size_t count)
{
   size_t i;
   reserve_rom();
   memset(harness_rom + 0x40, 0, 0x1000 - 0x40);
   for (i = 0; i < count && 0x40 + 4 * i < 0x1000; ++i)
      ((uint32_t *)harness_rom)[0x40 / 4 + i] = words[i];
}

static int run_machine(enum cpu_engine engine, const uint32_t *words, size_t count,
                       uint32_t load_address, const uint32_t *boot_words, size_t boot_count, int pif_boot)
{
   size_t i;
   uint32_t entry = UINT32_C(0x80000000) | load_address;

   memset(harness_rdram, 0, sizeof(harness_rdram));
   reserve_rom();
   memset(harness_rom, 0, HARNESS_ROM_SIZE);
   harness_rom[0] = 0x80; harness_rom[1] = 0x37; harness_rom[2] = 0x12; harness_rom[3] = 0x40;
   for (i = 0; i < boot_count && 0x40 + 4 * i < 0x1000; ++i)
      ((uint32_t *)harness_rom)[0x40 / 4 + i] = boot_words[i];

   stub_plugin_table(&gfx, sizeof(gfx));
   stub_plugin_table(&rsp, sizeof(rsp));
   stub_plugin_table(&input, sizeof(input));
   rsp_state_power_on(&harness_rsp_registers);
   rsp.getState = harness_rsp_get_state;
   rsp.setState = harness_rsp_set_state;
   /* The block JIT must do everything the pure interpreter does, so every
    * test of the interpreter is also a test of it: with this variable set,
    * runs that ask for the interpreter get the block JIT. */
   if (engine == ENGINE_PURE && getenv("CPU_HARNESS_PURE_AS_BLOCK_JIT"))
      engine = ENGINE_BLOCK_JIT;
#ifndef DYNAREC
   /* A host without the recompiler (it is x86-64 only): its runs use the
    * cached interpreter, so that every test still runs its other engines. */
   if (engine == ENGINE_DYNAREC)
   {
      static int told;
      if (!told)
         fprintf(stderr, "cpu_harness: no dynamic_recompiler on this host; cached_interpreter runs in its place\n");
      told = 1;
      engine = ENGINE_CACHED;
   }
#endif
   init_device(&g_dev, engine, 2, 0,
         NULL, set_audio_format_via_libretro, push_audio_samples_via_libretro, 0,
         harness_rom, HARNESS_ROM_SIZE,
         NULL, NULL, harness_flash, NULL, NULL, harness_sram,
         harness_rdram, CPU_HARNESS_RDRAM_SIZE,
         NULL, NULL, harness_eeprom, sizeof(harness_eeprom), 0x8000,
         NULL, NULL, 0,
         vi_clock_from_tv_standard(SYSTEM_NTSC), 60,
         NULL, 0, NULL, 0);
   poweron_device(&g_dev);
   if (pif_boot)
      pifbootrom_hle_execute(&g_dev);
   cpu_harness_install_handlers();

   for (i = 0; i < queued_count; ++i)
      harness_rdram[(queued[i].address & 0x7FFFFF) / 4] = queued[i].word;
   queued_count = 0;
   for (i = 0; i < count; ++i)
      harness_rdram[(load_address & 0x7FFFFF) / 4 + i] = words[i];
   if (boot_words)
   {
      if (!pif_boot)   /* the PIF boot has copied it */
         memcpy((uint8_t *)g_dev.sp.mem + 0x40, harness_rom + 0x40, 0xfc0);
   }
   else
   {
      /* Boot stub at 0xA4000040: lui k0, entry>>16; ori k0, entry; jr k0; nop. */
      g_dev.sp.mem[0x40 / 4] = mips_lui(K0, (uint16_t)(entry >> 16));
      g_dev.sp.mem[0x44 / 4] = mips_ori(K0, K0, (uint16_t)entry);
      g_dev.sp.mem[0x48 / 4] = mips_jr(K0);
      g_dev.sp.mem[0x4C / 4] = mips_nop();
   }

   if (!pif_boot)
   {
      for (i = 0; i < 32; ++i)
         reg[i] = seeded_gpr[i];
      for (i = 0; i < 32; ++i)
         if (seeded_cp0_mask & (1u << i))
            g_cp0_regs[i] = seeded_cp0[i];
   }
   memset(seeded_gpr, 0, sizeof(seeded_gpr));
   seeded_cp0_mask = 0;
   if (prepare_hook)
      prepare_hook();

   stopped = 0;
   signal(SIGALRM, hang_handler);
   if (fault_recovery)
   {
      install_fault_handlers(1);
      if (sigsetjmp(fault_jump, 1))
      {
         alarm(0);
         install_fault_handlers(0);
         stop = 1;
         return CPU_HARNESS_FAULT;
      }
   }
   alarm(run_alarm_seconds());
   r4300_init();
   if (engine != ENGINE_DYNAREC)
      r4300_execute();
   else
      free_blocks();
   if (engine == ENGINE_CACHED && !stop)
      free_blocks();
   alarm(0);
   if (fault_recovery)
      install_fault_handlers(0);
   return stopped;
}

int cpu_harness_run(enum cpu_engine engine, const uint32_t *words, size_t count,
                    uint32_t load_address)
{
   return run_machine(engine, words, count, load_address, NULL, 0, 0);
}

int cpu_harness_run_boot(enum cpu_engine engine, const uint32_t *words, size_t count)
{
   return run_machine(engine, NULL, 0, 0, words, count, 0);
}

int cpu_harness_run_boot_pif(enum cpu_engine engine, const uint32_t *words, size_t count)
{
   return run_machine(engine, NULL, 0, 0, words, count, 1);
}

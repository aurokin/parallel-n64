/* See cpu_harness.h. Links the core's CPU, memory and device sources; the
 * libretro frontend, plugins and input glue are replaced by inert stubs. */
#include "cpu_harness.h"
#include "ri/rdram_guard.h"

#include <setjmp.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#include <windows.h>
#else
#include <sys/mman.h>
#include <unistd.h>
#endif

#include "api/m64p_types.h"
#include "main/device.h"
#include "main/main.h"
#include "main/rom.h"
#include "memory/memory.h"
#include "r4300/bjit/bjit.h"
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

const char *const cpu_engine_names[5] = { "pure_interpreter", "cached_interpreter", NULL, NULL, "block_jit" };

/* ---- frontend and plugin stubs ---------------------------------------- */
/* The core's option lookups go through the frontend's environment callback;
 * "no such option" selects every default. */
static int no_environment(unsigned cmd, void *data) { (void)cmd; (void)data; return 0; }
int (*environ_cb)(unsigned, void *) = no_environment;
void *input_cb, *poll_cb;
int input_has_mouse(void) { return 0; }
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
STUB(parallelProcessRDPList) STUB(parallelProcessDList) STUB(parallelPluginGetVersion)
STUB(parallelMoveScreen) STUB(parallelFBWrite) STUB(parallelFBRead)
STUB(parallelFBGetFrameBufferInfo) STUB(parallelChangeWindow)
/* The RSP plugins' entry points are stubbed in cpu_harness_rsp_stubs_*.c,
 * archive members of their own: a test that links a real RSP defines them
 * first, and the linker then leaves that member out. */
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
 * of the cartridge window, so that a fetch or read the core does not bound
 * faults every time instead of using whatever host memory lies there. */
#define HARNESS_ROM_SIZE 0x2000
#define HARNESS_ROM_WINDOW 0x10000000
static uint8_t *harness_rom;
static void reserve_rom(void)
{
   void *window;
   if (harness_rom)
      return;
#ifdef _WIN32
   window = VirtualAlloc(NULL, HARNESS_ROM_WINDOW, MEM_RESERVE, PAGE_NOACCESS);
   if (!window || !VirtualAlloc(window, HARNESS_ROM_SIZE, MEM_COMMIT, PAGE_READWRITE))
#else
   window = mmap(NULL, HARNESS_ROM_WINDOW, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
   if (window == MAP_FAILED || mprotect(window, HARNESS_ROM_SIZE, PROT_READ | PROT_WRITE))
#endif
   {
      perror("cpu_harness: cartridge window");
      abort();
   }
   harness_rom = (uint8_t *)window;
}
/* Synthetic cartridge images end where an inaccessible page begins, so code
 * that reads past the end of one faults every time instead of reading
 * whatever host memory follows. */
#define HARNESS_CART_MAX 0x40000
uint8_t *cpu_harness_cartridge(size_t size)
{
   static uint8_t *window;
   uint8_t *image;
   if (size > HARNESS_CART_MAX || size % 4)
      abort();
   if (!window)
   {
#ifdef _WIN32
      window = VirtualAlloc(NULL, HARNESS_CART_MAX + 0x10000, MEM_RESERVE, PAGE_NOACCESS);
      if (!window || !VirtualAlloc(window, HARNESS_CART_MAX, MEM_COMMIT, PAGE_READWRITE))
#else
      void *mapping = mmap(NULL, HARNESS_CART_MAX + 0x10000, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
      window = mapping == MAP_FAILED ? NULL : (uint8_t *)mapping;
      if (!window || mprotect(window, HARNESS_CART_MAX, PROT_READ | PROT_WRITE))
#endif
      {
         perror("cpu_harness: cartridge image");
         abort();
      }
   }
   image = window + HARNESS_CART_MAX - size;
   memset(image, 0, size);
   g_dev.pi.cart_rom.rom = image;
   g_dev.pi.cart_rom.rom_size = size;
   return image;
}

void cpu_harness_goldeneye(unsigned country, uint32_t pc, const uint32_t *words, size_t count)
{
   uint8_t *cart = cpu_harness_cartridge(HARNESS_CART_MAX);
   const unsigned base = country == 0x50 ? 0x329f0 : country == 0x4a ? 0x34b70 : 0x34b30;
   const unsigned offset = base + (pc & 0xffffff);
   if (offset > HARNESS_CART_MAX || count > (HARNESS_CART_MAX - offset) / 4)
      abort();
   memcpy(cart + offset, words, count * 4);
   g_dev.r4300.special_rom = GOLDEN_EYE;
   ROM_HEADER.destination_code = country;
}

static uint8_t harness_eeprom[0x200], harness_sram[0x8000], harness_flash[0x20000];
/* The save memories last as long as the process: nothing to write back. */
static void keep_in_memory(void *unused) { (void)unused; }
static int64_t seeded_gpr[32];
static uint32_t seeded_cp0[32];
static uint32_t seeded_cp0_mask;
static int stopped;
static void (*harness_hook)(void);
static void (*frame_hook)(void);
static void (*prepare_hook)(void);
static int fault_recovery;
#ifdef _WIN32
static void *fault_jump[5];   /* __builtin_setjmp's buffer */
#else
static sigjmp_buf fault_jump;
#endif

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

static struct { uint32_t offset; uint32_t word; } queued_rom[64];
static size_t queued_rom_count;

void cpu_harness_load_rom(uint32_t offset, const uint32_t *words, size_t count)
{
   size_t i;
   for (i = 0; i < count && queued_rom_count < sizeof(queued_rom) / sizeof(queued_rom[0]); ++i) {
      queued_rom[queued_rom_count].offset = offset + 4 * (uint32_t)i;
      queued_rom[queued_rom_count++].word = words[i];
   }
}

static void stop_handler(void)
{
   stopped = 1;
   stop = 1;
}

volatile int cpu_harness_hung;

/* Seconds a run may take before it counts as a hang: 5, or
 * CPU_HARNESS_ALARM, for hosts that run the harness slowly (an emulator
 * such as qemu-user). */
static unsigned run_alarm_seconds(void)
{
   const char *text = getenv("CPU_HARNESS_ALARM");
   const unsigned long seconds = text ? strtoul(text, NULL, 10) : 0;
   return seconds ? (unsigned)seconds : 5;
}

#ifdef _WIN32
/* Windows has no signals for faults or alarm(): a vectored exception
 * handler and a watchdog thread do what fault_handler and hang_handler do,
 * by moving the faulting or hung thread to recover(), which jumps back to
 * the run's recovery point. __builtin_longjmp unwinds nothing, as
 * siglongjmp does not, so it can leave frames that have no unwind
 * information (generated code). */
static volatile LONG fault_armed;          /* recovery is on for this run */
static volatile LONGLONG run_deadline;     /* GetTickCount64(); 0: none */
static HANDLE harness_thread;

static void recover(void)
{
   __builtin_longjmp(fault_jump, 1);
}

/* Resumes `c` in recover(), with the stack aligned as after a call. */
static void redirect(CONTEXT *c)
{
   c->Rsp = (c->Rsp & ~(DWORD64)15) - 8;
   c->Rip = (DWORD64)(uintptr_t)recover;
}

static LONG CALLBACK fault_filter(EXCEPTION_POINTERS *e)
{
   switch (e->ExceptionRecord->ExceptionCode)
   {
   case EXCEPTION_ACCESS_VIOLATION: case EXCEPTION_ILLEGAL_INSTRUCTION:
   case EXCEPTION_PRIV_INSTRUCTION: case EXCEPTION_INT_DIVIDE_BY_ZERO:
   case EXCEPTION_INT_OVERFLOW: case EXCEPTION_IN_PAGE_ERROR:
   case EXCEPTION_DATATYPE_MISALIGNMENT:
      if (fault_armed && GetCurrentThreadId() == GetThreadId(harness_thread))
      {
         redirect(e->ContextRecord);
         return EXCEPTION_CONTINUE_EXECUTION;
      }
   }
   return EXCEPTION_CONTINUE_SEARCH;
}

static DWORD WINAPI watchdog(void *unused)
{
   (void)unused;
   for (;;)
   {
      const LONGLONG deadline = run_deadline;
      Sleep(50);
      if (!deadline || deadline != run_deadline || (LONGLONG)GetTickCount64() < deadline)
         continue;
      SuspendThread(harness_thread);
      if (run_deadline == deadline)   /* the same run, still going */
      {
         CONTEXT c;
         if (!fault_armed)
         {
            static const char msg[] = "cpu_harness: program did not stop (hang)\n";
            fwrite(msg, 1, sizeof(msg) - 1, stderr);
            ExitProcess(3);
         }
         memset(&c, 0, sizeof(c));
         c.ContextFlags = CONTEXT_CONTROL;
         run_deadline = 0;
         cpu_harness_hung = 1;
         if (GetThreadContext(harness_thread, &c))
         {
            redirect(&c);
            SetThreadContext(harness_thread, &c);
         }
      }
      ResumeThread(harness_thread);
   }
   return 0;
}

static void start_guards(void)
{
   static int started;
   if (started)
      return;
   started = 1;
   DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(),
         &harness_thread, 0, FALSE, DUPLICATE_SAME_ACCESS);
   AddVectoredExceptionHandler(1, fault_filter);
   CreateThread(NULL, 0, watchdog, NULL, 0, NULL);
}

static void install_fault_handlers(int enabled) { fault_armed = enabled; }
static void start_alarm(unsigned seconds)
{
   start_guards();
   run_deadline = seconds ? (LONGLONG)GetTickCount64() + 1000 * (LONGLONG)seconds : 0;
}
#define RECOVERY_POINT() __builtin_setjmp(fault_jump)
#else
static void hang_handler(int sig)
{
   (void)sig;
   static const char msg[] = "cpu_harness: program did not stop (hang)\n";
   cpu_harness_hung = 1;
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

static void start_alarm(unsigned seconds)
{
   signal(SIGALRM, hang_handler);
   alarm(seconds);
}
#define RECOVERY_POINT() sigsetjmp(fault_jump, 1)
#endif

/* checked_call(fn, arg) runs fn(arg) with every register the C calling
 * convention says a callee preserves set to a known value, and returns a
 * mask of those that came back changed: bit 0 rbx, 1 rbp, 2-5 r12-r15,
 * 6 rsi, 7 rdi (Win64 only). The block JIT's trampoline must preserve them
 * for its C caller; whether a clobber shows otherwise depends on what the
 * compiler kept in which register around the call, so every entry into
 * generated code is checked: the harness links with
 * --wrap=bjit_backend_enter (CMakeLists.txt), which sends the engine's
 * calls to __wrap_bjit_backend_enter below. */
#if defined(__x86_64__) && defined(__GNUC__)
unsigned checked_call(void (*fn)(void *), void *arg);
#ifdef _WIN32
#define CHECKED_CALL_SAVE "push %rsi\n push %rdi\n"
#define CHECKED_CALL_RESTORE "pop %rdi\n pop %rsi\n"
#define CHECKED_CALL_FRAME "40"   /* 8 pushes: the 32-byte home area and alignment */
#define CHECKED_CALL_ARGS " mov %rcx, %rax\n mov %rdx, %rcx\n"
#define CHECKED_CALL_WIDE \
   "movabs $0x5151515151515106, %rsi\n movabs $0x7171717171717107, %rdi\n"
#define CHECKED_CALL_WIDE_TEST \
   "movabs $0x5151515151515106, %rdx\n cmp %rdx, %rsi\n je 1f\n or $0x40, %eax\n 1:\n" \
   "movabs $0x7171717171717107, %rdx\n cmp %rdx, %rdi\n je 1f\n or $0x80, %eax\n 1:\n"
#define CHECKED_CALL_TYPE ""
#else
#define CHECKED_CALL_SAVE ""
#define CHECKED_CALL_RESTORE ""
#define CHECKED_CALL_FRAME "8"    /* 6 pushes: alignment */
#define CHECKED_CALL_ARGS " mov %rdi, %rax\n mov %rsi, %rdi\n"
#define CHECKED_CALL_WIDE ""
#define CHECKED_CALL_WIDE_TEST ""
#define CHECKED_CALL_TYPE ".type checked_call, @function\n"
#endif
__asm__(
   ".text\n"
   ".globl checked_call\n"
   CHECKED_CALL_TYPE
   "checked_call:\n"
   " push %rbx\n push %rbp\n push %r12\n push %r13\n push %r14\n push %r15\n"
   CHECKED_CALL_SAVE
   " sub $" CHECKED_CALL_FRAME ", %rsp\n"
   CHECKED_CALL_ARGS
   " movabs $0x1b1b1b1b1b1b1b00, %rbx\n movabs $0x2b2b2b2b2b2b2b01, %rbp\n"
   " movabs $0x3c3c3c3c3c3c3c02, %r12\n movabs $0x4d4d4d4d4d4d4d03, %r13\n"
   " movabs $0x5e5e5e5e5e5e5e04, %r14\n movabs $0x6f6f6f6f6f6f6f05, %r15\n"
   CHECKED_CALL_WIDE
   " call *%rax\n"
   " xor %eax, %eax\n"
   " movabs $0x1b1b1b1b1b1b1b00, %rdx\n cmp %rdx, %rbx\n je 1f\n or $0x01, %eax\n 1:\n"
   " movabs $0x2b2b2b2b2b2b2b01, %rdx\n cmp %rdx, %rbp\n je 1f\n or $0x02, %eax\n 1:\n"
   " movabs $0x3c3c3c3c3c3c3c02, %rdx\n cmp %rdx, %r12\n je 1f\n or $0x04, %eax\n 1:\n"
   " movabs $0x4d4d4d4d4d4d4d03, %rdx\n cmp %rdx, %r13\n je 1f\n or $0x08, %eax\n 1:\n"
   " movabs $0x5e5e5e5e5e5e5e04, %rdx\n cmp %rdx, %r14\n je 1f\n or $0x10, %eax\n 1:\n"
   " movabs $0x6f6f6f6f6f6f6f05, %rdx\n cmp %rdx, %r15\n je 1f\n or $0x20, %eax\n 1:\n"
   CHECKED_CALL_WIDE_TEST
   " add $" CHECKED_CALL_FRAME ", %rsp\n"
   CHECKED_CALL_RESTORE
   " pop %r15\n pop %r14\n pop %r13\n pop %r12\n pop %rbp\n pop %rbx\n"
   " ret\n");

void __real_bjit_backend_enter(void *code);
void __wrap_bjit_backend_enter(void *code)
{
   const unsigned clobbered = checked_call(__real_bjit_backend_enter, code);
   if (clobbered)
   {
      fprintf(stderr, "cpu_harness: block JIT code changed callee-saved registers (mask 0x%x)\n", clobbered);
      abort();
   }
}
#endif

void cpu_harness_set_gpr(unsigned index, uint64_t value) { seeded_gpr[index] = (int64_t)value; }
uint64_t cpu_harness_gpr(unsigned index) { return (uint64_t)reg[index]; }
uint32_t cpu_harness_cp0(unsigned index) { return g_cp0_regs[index]; }
void cpu_harness_set_cp0(unsigned index, uint32_t value) { seeded_cp0[index] = value; seeded_cp0_mask |= 1u << index; }
uint32_t cpu_harness_read_word(uint32_t physical_address) { return harness_rdram[(physical_address & 0x7FFFFF) / 4]; }
void cpu_harness_write_word(uint32_t physical_address, uint32_t value) { harness_rdram[(physical_address & 0x7FFFFF) / 4] = value; }

/* EMU_CPU_HARNESS_GUARD_ALL=1 runs every program with all RDRAM routed
 * through the RDRAM guard's slow paths (rdram_guard_route_all): the CTest
 * variants named *.all_guarded expect the same results as the plain run.
 * With 2 (*.guarded_clean) the banks are routed but no page has a mark, so
 * the block JIT's inline accesses go by the page (guard_check). */
int cpu_harness_all_guarded(void)
{
   const char *env = getenv("EMU_CPU_HARNESS_GUARD_ALL");
   return env && (*env == '1' || *env == '2') ? *env - '0' : 0;
}

static void route_all_if_requested(void)
{
   if (cpu_harness_all_guarded())
      rdram_guard_route_all(1);
   if (cpu_harness_all_guarded() == 2)
      memset(rdram_guard_page, 0, sizeof(rdram_guard_page));
}

void cpu_harness_install_handlers(void)
{
   route_all_if_requested();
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

/* -1 until read from CPU_HARNESS_PURE_AS_BLOCK_JIT; 0 once a test claims the
 * variant (cpu_harness_claim_block_jit_variant). */
static int pure_redirect = -1;

static int pure_as_block_jit(void)
{
   if (pure_redirect < 0)
      pure_redirect = getenv("CPU_HARNESS_PURE_AS_BLOCK_JIT") != NULL;
   return pure_redirect;
}

int cpu_harness_claim_block_jit_variant(void)
{
   int variant = pure_as_block_jit();
   pure_redirect = 0;
   return variant;
}

/* The image cpu_harness_run_rom boots instead of the harness's small one. */
static uint8_t *whole_rom;
static size_t whole_rom_size;

/* A test's program is short and mostly runs once. The block JIT compiles it
 * at once instead of interpreting it first (bjit_config.warm_up), unless the
 * test asks for that. */
__attribute__((constructor)) static void compile_at_once(void)
{
   bjit_config.warm_up = 0;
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
   for (i = 0; i < queued_rom_count; ++i)
      if (queued_rom[i].offset < HARNESS_ROM_SIZE)
         ((uint32_t *)harness_rom)[queued_rom[i].offset / 4] = queued_rom[i].word;
   queued_rom_count = 0;

   stub_plugin_table(&gfx, sizeof(gfx));
   stub_plugin_table(&rsp, sizeof(rsp));
   stub_plugin_table(&input, sizeof(input));
   rsp_state_power_on(&harness_rsp_registers);
   rsp.getState = harness_rsp_get_state;
   rsp.setState = harness_rsp_set_state;
   /* The block JIT must do everything the pure interpreter does, so every
    * test of the interpreter is also a test of it: with this variable set,
    * runs that ask for the interpreter get the block JIT. */
   if (engine == ENGINE_PURE && pure_as_block_jit())
      engine = ENGINE_BLOCK_JIT;
   init_device(&g_dev, engine, 2, 0,
         NULL, set_audio_format_via_libretro, push_audio_samples_via_libretro, 0,
         whole_rom ? whole_rom : harness_rom, whole_rom ? whole_rom_size : HARNESS_ROM_SIZE,
         NULL, keep_in_memory, harness_flash, NULL, keep_in_memory, harness_sram,
         harness_rdram, CPU_HARNESS_RDRAM_SIZE,
         NULL, keep_in_memory, harness_eeprom, sizeof(harness_eeprom), 0x8000,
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
   if (boot_words || whole_rom)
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
   if (fault_recovery)
   {
      install_fault_handlers(1);
      if (RECOVERY_POINT())
      {
         start_alarm(0);
         install_fault_handlers(0);
         stop = 1;
         return CPU_HARNESS_FAULT;
      }
   }
   cpu_harness_hung = 0;
   start_alarm(run_alarm_seconds());
   r4300_init();
   r4300_execute();
   if (engine == ENGINE_CACHED && !stop)
      free_blocks();
   start_alarm(0);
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

int cpu_harness_run_rom(enum cpu_engine engine, uint8_t *rom, size_t size)
{
   int ran;
   whole_rom = rom;
   whole_rom_size = size;
   ran = run_machine(engine, NULL, 0, 0, NULL, 0, 1);
   whole_rom = NULL;
   return ran;
}

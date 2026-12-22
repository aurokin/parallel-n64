/* See rdram_guard_trap.h. */
#ifdef RDRAM_GUARD_TRAP
#define _GNU_SOURCE
#include "rdram_guard_trap.h"
#include "rdram_guard.h"

#include <dlfcn.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <ucontext.h>
#include <unistd.h>

#define PAGE_BYTES (1u << RDRAM_GUARD_PAGE_SHIFT)
#define TRAP_FLAG 0x100
#define MAX_OPEN 8
#define MAX_SITES 64

static uint8_t *cpu_view, *renderer_view;
static FILE *out;
static int broken;
static uint32_t allowed = UINT32_MAX;
static unsigned open_pages[MAX_OPEN], open_count;
static uint64_t faults, violations;
static struct { uintptr_t pc; int store; uint64_t count; } sites[MAX_SITES];
static unsigned site_count;

static void protect(unsigned page)
{
   const uint8_t flags = rdram_guard_page[page];
   const int rights = (flags & RDRAM_GUARD_PAGE_OUTPUT) ? PROT_NONE :
      flags ? PROT_READ : PROT_READ | PROT_WRITE;
   mprotect(cpu_view + (size_t)page * PAGE_BYTES, PAGE_BYTES, rights);
}

static void note_violation(uintptr_t pc, uint32_t address, int store)
{
   Dl_info info;
   unsigned i;
   ++violations;
   for (i = 0; i < site_count; ++i)
      if (sites[i].pc == pc && sites[i].store == store)
      {
         ++sites[i].count;
         return;
      }
   if (site_count == MAX_SITES)
      return;
   sites[site_count].pc = pc;
   sites[site_count].store = store;
   sites[site_count++].count = 1;
   memset(&info, 0, sizeof(info));
   dladdr((void *)pc, &info);
   fprintf(out, "RDRAM TRAP: unguarded %s of %06x at %s+%#lx (%s)\n", store ? "store" : "load",
         address, info.dli_fname ? info.dli_fname : "generated code",
         (unsigned long)(info.dli_fbase ? pc - (uintptr_t)info.dli_fbase : pc),
         info.dli_sname ? info.dli_sname : "?");
   fflush(out);
}

static void on_fault(int sig, siginfo_t *si, void *context)
{
   ucontext_t *uc = context;
   const uintptr_t offset = (uintptr_t)si->si_addr - (uintptr_t)cpu_view;
   const int store = (uc->uc_mcontext.gregs[REG_ERR] & 2) != 0;
   unsigned page;

   if (offset >= RDRAM_GUARD_SIZE || open_count == MAX_OPEN)
   {
      signal(sig, SIG_DFL); /* a real fault: let it happen again */
      return;
   }
   ++faults;
   if (rdram_guard_trap_conflict((uint32_t)offset, store) && !(store && allowed == offset >> 3))
      note_violation((uintptr_t)uc->uc_mcontext.gregs[REG_RIP], (uint32_t)offset, store);
   page = (unsigned)(offset >> RDRAM_GUARD_PAGE_SHIFT);
   open_pages[open_count++] = page;
   mprotect(cpu_view + (size_t)page * PAGE_BYTES, PAGE_BYTES, PROT_READ | PROT_WRITE);
   uc->uc_mcontext.gregs[REG_EFL] |= TRAP_FLAG;
}

static void on_step(int sig, siginfo_t *si, void *context)
{
   ucontext_t *uc = context;
   (void)sig;
   (void)si;
   while (open_count)
      protect(open_pages[--open_count]);
   uc->uc_mcontext.gregs[REG_EFL] &= ~(greg_t)TRAP_FLAG;
}

void *rdram_guard_trap_install(void *rdram)
{
   static uint8_t stack_bytes[256 * 1024];
   stack_t stack = { .ss_sp = stack_bytes, .ss_size = sizeof(stack_bytes) };
   struct sigaction action;
   const char *path = getenv("PARALLEL_N64_RDRAM_TRAP_LOG");
   const char *skip = getenv("PARALLEL_N64_RDRAM_TRAP_BREAK");
   int fd;

   if (cpu_view)
      return renderer_view;
   out = path && *path ? fopen(path, "a") : NULL;
   if (!out)
      out = stderr;
   broken = skip && atoi(skip) > 0;
   fd = memfd_create("rdram", 0);
   if (fd < 0 || ftruncate(fd, RDRAM_GUARD_SIZE))
      abort();
   renderer_view = mmap(NULL, RDRAM_GUARD_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
   if (renderer_view == MAP_FAILED)
      abort();
   memcpy(renderer_view, rdram, RDRAM_GUARD_SIZE);
   if (mmap(rdram, RDRAM_GUARD_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED, fd, 0) != rdram)
      abort();
   close(fd);
   sigaltstack(&stack, NULL);
   memset(&action, 0, sizeof(action));
   action.sa_flags = SA_SIGINFO | SA_ONSTACK;
   action.sa_sigaction = on_fault;
   sigaction(SIGSEGV, &action, NULL);
   action.sa_sigaction = on_step;
   sigaction(SIGTRAP, &action, NULL);
   cpu_view = rdram;
   fprintf(out, "RDRAM TRAP: on%s\n", broken ? ", CPU stores and DMA writes skip the guard" : "");
   fflush(out);
   return renderer_view;
}

void rdram_guard_trap_page(unsigned page)
{
   if (cpu_view)
      protect(page);
}

void rdram_guard_trap_allow_store(uint32_t address)
{
   allowed = address >> 3;
}

int rdram_guard_trap_broken(void)
{
   return broken;
}

static int writes_mode = -1;
static uint8_t *before, *may_write;
static uint64_t ranges, changed, unmarked;

int rdram_guard_trap_checks_writes(void)
{
   if (writes_mode < 0)
   {
      const char *mode = getenv("PARALLEL_N64_RDRAM_TRAP_WRITES");
      writes_mode = mode ? atoi(mode) : 0;
      if (writes_mode)
      {
         before = malloc(RDRAM_GUARD_SIZE);
         may_write = malloc(RDRAM_GUARD_SIZE / 8);
         if (!before || !may_write)
            abort();
      }
   }
   return cpu_view && writes_mode;
}

void rdram_guard_trap_begin_writes(void)
{
   memcpy(before, renderer_view, RDRAM_GUARD_SIZE);
   memset(may_write, 0, RDRAM_GUARD_SIZE / 8);
}

void rdram_guard_trap_may_write(uint32_t address, uint32_t length)
{
   const uint32_t skip = writes_mode != 2 ? 0 : length < 2048 ? length : 2048;
   const uint32_t end = address + length - skip;
   for (address &= ~7u; address < end; address += 8)
      may_write[(address & (RDRAM_GUARD_SIZE - 1)) >> 3] = 1;
}

void rdram_guard_trap_end_writes(void)
{
   const uint64_t *was = (const uint64_t *)before, *is = (const uint64_t *)renderer_view;
   uint32_t dw;
   ++ranges;
   for (dw = 0; dw < RDRAM_GUARD_SIZE / 8; ++dw)
   {
      if (was[dw] == is[dw])
         continue;
      ++changed;
      if (!may_write[dw] && unmarked++ < 40)
      {
         fprintf(out, "RDRAM TRAP: the renderer changed unmarked %06x in range %llu\n", dw << 3,
               (unsigned long long)ranges);
         fflush(out);
      }
   }
}

void rdram_guard_trap_report(void)
{
   unsigned i;
   if (!cpu_view)
      return;
   for (i = 0; i < site_count; ++i)
      fprintf(out, "RDRAM TRAP: site %#lx %s x%llu\n", (unsigned long)sites[i].pc,
            sites[i].store ? "store" : "load", (unsigned long long)sites[i].count);
   fprintf(out, "RDRAM TRAP: %llu accesses to marked pages checked, %llu violations\n",
         (unsigned long long)faults, (unsigned long long)violations);
   if (ranges)
      fprintf(out, "RDRAM TRAP: %llu command ranges changed %llu doublewords, %llu of them unmarked\n",
            (unsigned long long)ranges, (unsigned long long)changed, (unsigned long long)unmarked);
   fflush(out);
}
#endif

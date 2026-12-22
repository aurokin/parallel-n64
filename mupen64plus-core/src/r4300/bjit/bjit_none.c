/* Block JIT: the backend of a host that has none. The engine then runs its
 * blocks through the interpreter (bjit.c, run_threaded). */
#include <stddef.h>

#include "bjit_emit.h"

int bjit_backend_init(const struct bjit_env *env)
{
   (void)env;
   return 0;
}

void bjit_backend_shutdown(void)
{
}

void *bjit_backend_compile(const struct bjit_insn *insns, unsigned count,
      const uint32_t *words, uint32_t mapping, unsigned flags)
{
   (void)flags;
   (void)insns;
   (void)count;
   (void)words;
   (void)mapping;
   return NULL;
}

void bjit_backend_release(void *code)
{
   (void)code;
}

void bjit_backend_enter(void *code)
{
   (void)code;
}

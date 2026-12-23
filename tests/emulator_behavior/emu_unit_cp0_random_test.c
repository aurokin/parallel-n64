/* Random's countdown against the steps n64-systemtest passes on a console
 * (cop0/mod.rs, "Random (decrement)"): one down an instruction, and from Wired
 * back to 31. */
#include "r4300/cp0.h"
#undef NDEBUG
#include <assert.h>

int main(void)
{
    unsigned wired, steps;
    for (wired = 0; wired < 64; ++wired)
    {
        uint32_t random = 31;
        for (steps = 0; steps < 200; ++steps)
        {
            assert(cp0_random_after(wired, steps) == random);
            assert(cp0_random_after(wired | 0xFFFFFFC0u, steps) == random);  /* any savestate's Wired */
            random = random == wired ? 31 : (random - 1) & 63;
        }
    }
    return 0;
}

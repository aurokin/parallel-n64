/* The VR4300 cost model with its switch off, for the tests that link single
 * files of the core (exception.c, interrupt.c) instead of the whole machine:
 * what those files see of r4300/cpu_time_model.c while Count takes the flat
 * CountPerOp charge. The tests that run the model link the real file through
 * the CPU harness. */
#include "../../../mupen64plus-core/src/r4300/cpu_time_model.h"

extern unsigned int count_per_op;

int cpu_time_driving;
int cpu_time_active;

void cpu_time_fold(void) {}
void cpu_time_exception(void) {}
unsigned int cpu_time_count_step(void) { return count_per_op; }

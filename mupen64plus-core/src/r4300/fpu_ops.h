/* COP1 arithmetic and conversions as the VR4300 performs them: the result
 * (or none), the cause and flag bits of FCR31, and whether a floating-point
 * exception is taken. One implementation for all three engines: the
 * interpreters call it for every operation, the recompiler for every case its
 * inline code cannot prove ordinary (hacktarux_dynarec.c gen_fpu_*).
 *
 * Every function clears FCR31's cause bits first, as every COP1 operation
 * does, and returns 1 when fd is to be written with *result, or 0 when the
 * operation takes a floating-point exception: the caller then raises FPE with
 * fd unchanged. Operands and results are raw register bits. */
#ifndef M64P_R4300_FPU_OPS_H
#define M64P_R4300_FPU_OPS_H

#include <stdint.h>

enum fpu_arith { FPU_ADD, FPU_SUB, FPU_MUL, FPU_DIV, FPU_SQRT, FPU_ABS, FPU_NEG };

/* Rounding of a conversion to an integer: FCR31's mode (CVT.W/L), or the
 * one ROUND, TRUNC, CEIL and FLOOR name. */
enum fpu_round { FPU_ROUND_CURRENT, FPU_ROUND_NEAREST, FPU_ROUND_ZERO, FPU_ROUND_UP, FPU_ROUND_DOWN };

int fpu_arith_s(enum fpu_arith op, uint32_t fs, uint32_t ft, uint32_t *result);
int fpu_arith_d(enum fpu_arith op, uint64_t fs, uint64_t ft, uint64_t *result);
int fpu_cvt_s_d(uint64_t fs, uint32_t *result);
int fpu_cvt_d_s(uint32_t fs, uint64_t *result);
/* CVT.S.W / CVT.S.L (is_long) and the D forms; `fs` holds the integer. */
int fpu_cvt_s_int(int64_t fs, int is_long, uint32_t *result);
int fpu_cvt_d_int(int64_t fs, int is_long, uint64_t *result);
/* CVT/ROUND/TRUNC/CEIL/FLOOR to W or L (is_long). */
int fpu_to_int_s(uint32_t fs, enum fpu_round mode, int is_long, int64_t *result);
int fpu_to_int_d(uint64_t fs, enum fpu_round mode, int is_long, int64_t *result);

/* Calls of the functions above, for measurements (the recompiler's slow-path
 * count in emu.unit.cpu_fpu_workload). */
extern uint64_t fpu_ops_calls;

#endif /* M64P_R4300_FPU_OPS_H */

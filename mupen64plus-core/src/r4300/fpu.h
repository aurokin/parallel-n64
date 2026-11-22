/* * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * *
 *   Mupen64plus - fpu.h                                                   *
 *   Mupen64Plus homepage: http://code.google.com/p/mupen64plus/           *
 *   Copyright (C) 2010 Ari64                                              *
 *                                                                         *
 *   This program is free software; you can redistribute it and/or modify  *
 *   it under the terms of the GNU General Public License as published by  *
 *   the Free Software Foundation; either version 2 of the License, or     *
 *   (at your option) any later version.                                   *
 *                                                                         *
 *   This program is distributed in the hope that it will be useful,       *
 *   but WITHOUT ANY WARRANTY; without even the implied warranty of        *
 *   MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the         *
 *   GNU General Public License for more details.                          *
 *                                                                         *
 *   You should have received a copy of the GNU General Public License     *
 *   along with this program; if not, write to the                         *
 *   Free Software Foundation, Inc.,                                       *
 *   51 Franklin Street, Fifth Floor, Boston, MA 02110-1301, USA.          *
 * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * */

#ifndef M64P_R4300_FPU_H
#define M64P_R4300_FPU_H

#include <math.h>
#include <string.h>
#include <stdint.h>

#include "cp1_private.h"
#include "r4300.h"

#ifdef _MSC_VER
  #define M64P_FPU_INLINE static __inline
  #include <float.h>

  typedef enum { FE_TONEAREST = 0, FE_TOWARDZERO, FE_UPWARD, FE_DOWNWARD } eRoundType;
  static void fesetround(eRoundType RoundType)
  {
    static const unsigned int msRound[4] = { _RC_NEAR, _RC_CHOP, _RC_UP, _RC_DOWN };
#if WINAPI_FAMILY_PARTITION(WINAPI_PARTITION_APP)
    _controlfp(msRound[RoundType], _MCW_RC);
#elif defined(__x86_64__) || defined(_M_X64)
    _controlfp(msRound[RoundType], _MCW_RC);
#else
    unsigned int oldX87, oldSSE2;
    __control87_2(msRound[RoundType], _MCW_RC, &oldX87, &oldSSE2);
#endif
  }
  static __inline double round(double x) { return floor(x + 0.5); }
  static __inline float roundf(float x) { return (float) floor(x + 0.5); }
  static __inline double trunc(double x) { return (double) (int) x; }
  static __inline float truncf(float x) { return (float) (int) x; }
  #define isnan _isnan
#else
  #define M64P_FPU_INLINE static inline
#ifndef VITA
  #include <fenv.h>
#endif
#endif

#define FCR31_CMP_BIT UINT32_C(0x800000)


M64P_FPU_INLINE void set_rounding(void)
{
   /* TODO skogaby: fix this for real */
#ifndef VITA
   switch(FCR31 & 3)
   {
      case 0: /* Round to nearest, or to even if equidistant */
         fesetround(FE_TONEAREST);
         break;
      case 1: /* Truncate (toward 0) */
         fesetround(FE_TOWARDZERO);
         break;
      case 2: /* Round up (toward +Inf) */
         fesetround(FE_UPWARD);
         break;
      case 3: /* Round down (toward -Inf) */
         fesetround(FE_DOWNWARD);
         break;
   }
#endif
}

M64P_FPU_INLINE void cvt_s_w(const int32_t *source,float *dest)
{
  set_rounding();
  *dest = (float) *source;
}
M64P_FPU_INLINE void cvt_d_w(const int32_t *source,double *dest)
{
  *dest = (double) *source;
}
M64P_FPU_INLINE void cvt_s_l(const int64_t *source,float *dest)
{
  set_rounding();
  *dest = (float) *source;
}
M64P_FPU_INLINE void cvt_d_l(const int64_t *source,double *dest)
{
  set_rounding();
  *dest = (double) *source;
}
M64P_FPU_INLINE void cvt_d_s(const float *source,double *dest)
{
  *dest = (double) *source;
}
M64P_FPU_INLINE void cvt_s_d(const double *source,float *dest)
{
  set_rounding();
  *dest = (float) *source;
}

M64P_FPU_INLINE void round_l_s(const float *source,int64_t *dest)
{
  float remainder = *source - floorf(*source);
  if (remainder == 0.5)
  {
    if (*source < 0)
      *dest = (int64_t)truncf(*source) % 2 != 0 ? (int64_t)floorf(*source) : (int64_t)ceilf(*source);
    else
      *dest = (int64_t)truncf(*source) % 2 != 0 ? (int64_t)ceilf(*source) : (int64_t)floorf(*source);
  }
  else
    *dest = (int64_t) roundf(*source);
}
M64P_FPU_INLINE void round_w_s(const float *source,int32_t *dest)
{
  float remainder = *source - floorf(*source);
  if (remainder == 0.5)
  {
    if (*source < 0)
      *dest = (int32_t)truncf(*source) % 2 != 0 ? (int32_t)floorf(*source) : (int32_t)ceilf(*source);
    else
      *dest = (int32_t)truncf(*source) % 2 != 0 ? (int32_t)ceilf(*source) : (int32_t)floorf(*source);
  }
  else
    *dest = (int32_t) roundf(*source);
}
M64P_FPU_INLINE void trunc_l_s(const float *source,int64_t *dest)
{
  *dest = (int64_t) truncf(*source);
}
M64P_FPU_INLINE void trunc_w_s(const float *source,int32_t *dest)
{
  *dest = (int32_t) truncf(*source);
}
M64P_FPU_INLINE void ceil_l_s(const float *source,int64_t *dest)
{
  *dest = (int64_t) ceilf(*source);
}
M64P_FPU_INLINE void ceil_w_s(const float *source,int32_t *dest)
{
  *dest = (int32_t) ceilf(*source);
}
M64P_FPU_INLINE void floor_l_s(const float *source,int64_t *dest)
{
  *dest = (int64_t) floorf(*source);
}
M64P_FPU_INLINE void floor_w_s(const float *source,int32_t *dest)
{
  *dest = (int32_t) floorf(*source);
}

M64P_FPU_INLINE void round_l_d(const double *source,int64_t *dest)
{
  double remainder = *source - floor(*source);
  if (remainder == 0.5)
  {
    if (*source < 0)
      *dest = (int64_t)trunc(*source) % 2 != 0 ? (int64_t)floor(*source) : (int64_t)ceil(*source);
    else
      *dest = (int64_t)trunc(*source) % 2 != 0 ? (int64_t)ceil(*source) : (int64_t)floor(*source);
  }
  else
    *dest = (int64_t) round(*source);
}
M64P_FPU_INLINE void round_w_d(const double *source,int32_t *dest)
{
  double remainder = *source - floor(*source);
  if (remainder == 0.5)
  {
    if (*source < 0)
      *dest = (int32_t)trunc(*source) % 2 != 0 ? (int32_t)floor(*source) : (int32_t)ceil(*source);
    else
      *dest = (int32_t)trunc(*source) % 2 != 0 ? (int32_t)ceil(*source) : (int32_t)floor(*source);
  }
  else
    *dest = (int32_t) round(*source);
}
M64P_FPU_INLINE void trunc_l_d(const double *source,int64_t *dest)
{
  *dest = (int64_t) trunc(*source);
}
M64P_FPU_INLINE void trunc_w_d(const double *source,int32_t *dest)
{
  *dest = (int32_t) trunc(*source);
}
M64P_FPU_INLINE void ceil_l_d(const double *source,int64_t *dest)
{
  *dest = (int64_t) ceil(*source);
}
M64P_FPU_INLINE void ceil_w_d(const double *source,int32_t *dest)
{
  *dest = (int32_t) ceil(*source);
}
M64P_FPU_INLINE void floor_l_d(const double *source,int64_t *dest)
{
  *dest = (int64_t) floor(*source);
}
M64P_FPU_INLINE void floor_w_d(const double *source,int32_t *dest)
{
  *dest = (int32_t) floor(*source);
}

M64P_FPU_INLINE void cvt_w_s(const float *source,int32_t *dest)
{
  switch(FCR31&3)
  {
    case 0: round_w_s(source,dest);return;
    case 1: trunc_w_s(source,dest);return;
    case 2: ceil_w_s(source,dest);return;
    case 3: floor_w_s(source,dest);return;
  }
}
M64P_FPU_INLINE void cvt_w_d(const double *source,int32_t *dest)
{
  switch(FCR31&3)
  {
    case 0: round_w_d(source,dest);return;
    case 1: trunc_w_d(source,dest);return;
    case 2: ceil_w_d(source,dest);return;
    case 3: floor_w_d(source,dest);return;
  }
}
M64P_FPU_INLINE void cvt_l_s(const float *source,int64_t *dest)
{
  switch(FCR31&3)
  {
    case 0: round_l_s(source,dest);return;
    case 1: trunc_l_s(source,dest);return;
    case 2: ceil_l_s(source,dest);return;
    case 3: floor_l_s(source,dest);return;
  }
}
M64P_FPU_INLINE void cvt_l_d(const double *source,int64_t *dest)
{
  switch(FCR31&3)
  {
    case 0: round_l_d(source,dest);return;
    case 1: trunc_l_d(source,dest);return;
    case 2: ceil_l_d(source,dest);return;
    case 3: floor_l_d(source,dest);return;
  }
}

/* Compare operands are unordered when either is a NaN. The core is built
 * with -Ofast, under which isnan() and the C comparison operators may
 * assume a NaN never occurs, so the test is made on the bit pattern before
 * any comparison is evaluated. The signalling predicates (sf..ngt) should
 * also raise Invalid Operation on a NaN; this FPU model has no exception
 * state, so they only set the condition. */
M64P_FPU_INLINE int fpu_isnan_s(const float *value)
{
  uint32_t bits;
  memcpy(&bits, value, sizeof(bits));
  return (bits & UINT32_C(0x7fffffff)) > UINT32_C(0x7f800000);
}
M64P_FPU_INLINE int fpu_isnan_d(const double *value)
{
  uint64_t bits;
  memcpy(&bits, value, sizeof(bits));
  return (bits & UINT64_C(0x7fffffffffffffff)) > UINT64_C(0x7ff0000000000000);
}
M64P_FPU_INLINE int fpu_unordered_s(const float *source, const float *target)
{
  return fpu_isnan_s(source) || fpu_isnan_s(target);
}
M64P_FPU_INLINE int fpu_unordered_d(const double *source, const double *target)
{
  return fpu_isnan_d(source) || fpu_isnan_d(target);
}

#define FCR31_CAUSE_MASK     UINT32_C(0x0003F000)
#define FCR31_CAUSE_INVALID  UINT32_C(0x00010000)
#define FCR31_ENABLE_INVALID UINT32_C(0x00000800)
#define FCR31_FLAG_INVALID   UINT32_C(0x00000040)

/* The VR4300 marks a signaling NaN with the top mantissa bit set (bit 22 of a
 * single, 51 of a double), the reverse of IEEE 754-2008 (ares
 * cpu/interpreter-fpu.cpp snan; n64-systemtest cop1 labels 0x7FC00000 "qNAN"
 * by the 2008 convention and expects it to signal). */
M64P_FPU_INLINE int fpu_signaling_nan_s(const float *value)
{
  uint32_t bits;
  memcpy(&bits, value, sizeof(bits));
  return (bits & UINT32_C(0x7fc00000)) == UINT32_C(0x7fc00000);
}
M64P_FPU_INLINE int fpu_signaling_nan_d(const double *value)
{
  uint64_t bits;
  memcpy(&bits, value, sizeof(bits));
  return (bits & UINT64_C(0x7ff8000000000000)) == UINT64_C(0x7ff8000000000000);
}

/* A compare with a NaN operand writes `condition` (true for the C.UN, C.UEQ,
 * C.ULT, C.ULE, C.NGLE, C.NGL, C.NGE, C.NGT forms) and raises Invalid
 * Operation when an operand is a signaling NaN, or for the signaling compares
 * (C.SF to C.NGT) any NaN: the cause bit is set and, with Invalid enabled,
 * the instruction takes a floating-point exception without writing the
 * condition (returns nonzero); otherwise the flag is set too (ares
 * cpu/interpreter-fpu.cpp XORDERED, fpeInvalidOperation; n64-systemtest
 * cop1/compares.rs). The other causes are cleared, as by every FPU
 * operation. Compares without a NaN leave the cause bits alone: this core
 * does not model the causes of the other FPU operations, so it has none to
 * clear. */
M64P_FPU_INLINE int fpu_compare_unordered(int invalid, int condition)
{
  FCR31 &= ~FCR31_CAUSE_MASK;
  if (invalid)
  {
    FCR31 |= FCR31_CAUSE_INVALID;
    if (FCR31 & FCR31_ENABLE_INVALID)
      return 1;
    FCR31 |= FCR31_FLAG_INVALID;
  }
  FCR31 = condition ? FCR31 | FCR31_CMP_BIT : FCR31 & ~FCR31_CMP_BIT;
  return 0;
}

#define FPU_COMPARE(name, type, fmt, signaling, unordered, ordered_result) \
M64P_FPU_INLINE int name(const type *source, const type *target) \
{ \
  if (fpu_unordered_##fmt(source, target)) \
    return fpu_compare_unordered((signaling) || fpu_signaling_nan_##fmt(source) \
                                 || fpu_signaling_nan_##fmt(target), (unordered)); \
  FCR31 = (ordered_result) ? FCR31 | FCR31_CMP_BIT : FCR31 & ~FCR31_CMP_BIT; \
  return 0; \
}

FPU_COMPARE(c_f_s, float, s, 0, 0, 0)
FPU_COMPARE(c_un_s, float, s, 0, 1, 0)
FPU_COMPARE(c_eq_s, float, s, 0, 0, *source == *target)
FPU_COMPARE(c_ueq_s, float, s, 0, 1, *source == *target)
FPU_COMPARE(c_olt_s, float, s, 0, 0, *source < *target)
FPU_COMPARE(c_ult_s, float, s, 0, 1, *source < *target)
FPU_COMPARE(c_ole_s, float, s, 0, 0, *source <= *target)
FPU_COMPARE(c_ule_s, float, s, 0, 1, *source <= *target)
FPU_COMPARE(c_sf_s, float, s, 1, 0, 0)
FPU_COMPARE(c_ngle_s, float, s, 1, 1, 0)
FPU_COMPARE(c_seq_s, float, s, 1, 0, *source == *target)
FPU_COMPARE(c_ngl_s, float, s, 1, 1, *source == *target)
FPU_COMPARE(c_lt_s, float, s, 1, 0, *source < *target)
FPU_COMPARE(c_nge_s, float, s, 1, 1, *source < *target)
FPU_COMPARE(c_le_s, float, s, 1, 0, *source <= *target)
FPU_COMPARE(c_ngt_s, float, s, 1, 1, *source <= *target)

FPU_COMPARE(c_f_d, double, d, 0, 0, 0)
FPU_COMPARE(c_un_d, double, d, 0, 1, 0)
FPU_COMPARE(c_eq_d, double, d, 0, 0, *source == *target)
FPU_COMPARE(c_ueq_d, double, d, 0, 1, *source == *target)
FPU_COMPARE(c_olt_d, double, d, 0, 0, *source < *target)
FPU_COMPARE(c_ult_d, double, d, 0, 1, *source < *target)
FPU_COMPARE(c_ole_d, double, d, 0, 0, *source <= *target)
FPU_COMPARE(c_ule_d, double, d, 0, 1, *source <= *target)
FPU_COMPARE(c_sf_d, double, d, 1, 0, 0)
FPU_COMPARE(c_ngle_d, double, d, 1, 1, 0)
FPU_COMPARE(c_seq_d, double, d, 1, 0, *source == *target)
FPU_COMPARE(c_ngl_d, double, d, 1, 1, *source == *target)
FPU_COMPARE(c_lt_d, double, d, 1, 0, *source < *target)
FPU_COMPARE(c_nge_d, double, d, 1, 1, *source < *target)
FPU_COMPARE(c_le_d, double, d, 1, 0, *source <= *target)
FPU_COMPARE(c_ngt_d, double, d, 1, 1, *source <= *target)



M64P_FPU_INLINE void add_s(const float *source1,const float *source2,float *target)
{
  set_rounding();
  *target=(*source1)+(*source2);
}
M64P_FPU_INLINE void sub_s(const float *source1,const float *source2,float *target)
{
  set_rounding();
  *target=(*source1)-(*source2);
}
M64P_FPU_INLINE void mul_s(const float *source1,const float *source2,float *target)
{
  set_rounding();
  *target=(*source1)*(*source2);
}
M64P_FPU_INLINE void div_s(const float *source1,const float *source2,float *target)
{
  set_rounding();
  *target=(*source1)/(*source2);
}
M64P_FPU_INLINE void sqrt_s(const float *source,float *target)
{
  set_rounding();
  *target=sqrtf(*source);
}
M64P_FPU_INLINE void abs_s(const float *source,float *target)
{
  *target=fabsf(*source);
}
M64P_FPU_INLINE void mov_s(const float *source,float *target)
{
  *target=*source;
}
M64P_FPU_INLINE void neg_s(const float *source,float *target)
{
  *target=-(*source);
}
M64P_FPU_INLINE void add_d(const double *source1,const double *source2,double *target)
{
  set_rounding();
  *target=(*source1)+(*source2);
}
M64P_FPU_INLINE void sub_d(const double *source1,const double *source2,double *target)
{
  set_rounding();
  *target=(*source1)-(*source2);
}
M64P_FPU_INLINE void mul_d(const double *source1,const double *source2,double *target)
{
  set_rounding();
  *target=(*source1)*(*source2);
}
M64P_FPU_INLINE void div_d(const double *source1,const double *source2,double *target)
{
  set_rounding();
  *target=(*source1)/(*source2);
}
M64P_FPU_INLINE void sqrt_d(const double *source,double *target)
{
  set_rounding();
  *target=sqrt(*source);
}
M64P_FPU_INLINE void abs_d(const double *source,double *target)
{
  *target=fabs(*source);
}
M64P_FPU_INLINE void mov_d(const double *source,double *target)
{
  *target=*source;
}
M64P_FPU_INLINE void neg_d(const double *source,double *target)
{
  *target = -(*source);
}

#endif /* M64P_R4300_FPU_H */

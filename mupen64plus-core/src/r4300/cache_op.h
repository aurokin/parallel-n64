#ifndef M64P_R4300_CACHE_OP_H
#define M64P_R4300_CACHE_OP_H

/* Whether a CACHE instruction (its rt field) takes data cache lines away
 * from the CPU: Index_Writeback_Invalidate_D, Hit_Invalidate_D and
 * Hit_Writeback_Invalidate_D. */
#define CACHE_OP_DROPS_DATA(rt) ((rt) == 0x01 || (rt) == 0x11 || (rt) == 0x15)

#endif

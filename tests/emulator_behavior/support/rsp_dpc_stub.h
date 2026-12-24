/* RSP_INFO.WriteDpc for tests that run an RSP without the core. The rules are
 * the core's (rdp_core.c, emu_unit_dpc_registers_test.c) cut down to what one
 * task can see: no second list behind a freeze. Include the plugin's header
 * first. Returns whether the RDP reads a list now. */
#ifndef RSP_DPC_STUB_H
#define RSP_DPC_STUB_H

static inline int rsp_dpc_stub_write(const RSP_INFO *info, unsigned reg, unsigned value)
{
    enum { START, END, STATUS = 3, FREEZE = 2, START_VALID = 0x400 };
    unsigned *status = (unsigned *)info->DPC_STATUS_REG;

    if (reg == START) {
        if (!(*status & START_VALID))
            *info->DPC_START_REG = value & 0xfffff8;
        *status |= START_VALID;
    } else if (reg == END) {
        *info->DPC_END_REG = value & 0xfffff8;
        if (*status & START_VALID)
            *info->DPC_CURRENT_REG = *info->DPC_START_REG;
        *status &= ~START_VALID;
        return !(*status & FREEZE);
    } else if (reg == STATUS) {
        const int frozen = (*status & FREEZE) != 0;
        unsigned bit;

        for (bit = 0; bit < 3; ++bit) { /* XBUS, FREEZE, FLUSH: a clear and a set bit each */
            if (value >> (2 * bit) & 1) *status &= ~(1u << bit);
            if (value >> (2 * bit) & 2) *status |= 1u << bit;
        }
        if (value & 0x040) *info->DPC_TMEM_REG = 0;
        if (value & 0x080) *info->DPC_PIPEBUSY_REG = 0;
        if (value & 0x100) *info->DPC_BUFBUSY_REG = 0;
        if (value & 0x200) *info->DPC_CLOCK_REG = 0;
        return frozen && (value & 4) && *info->DPC_CURRENT_REG < *info->DPC_END_REG;
    }
    return 0;
}

#endif

/* PI_STATUS bit 3 reports the PI interrupt latch: set by DMA completion and
 * cleared by a clear-interrupt write
 * (n64-systemtest cart_memory "DMA CART -> DMEM" expects exactly 0x08 after
 * a completed DMA). */
#include "main/device.h"
#include "memory/memory.h"
#undef NDEBUG
#include <assert.h>

struct device g_dev;
int g_rom_size;
void cp0_update_count(void) {}
static unsigned pending;
void add_interrupt_event(int type, unsigned int delay) { (void)type; (void)delay; ++pending; }
mclock_t master_clock_now(void) { return 0; }
/* A CPU write to the cartridge; DMAs use the one above without device time. */
void schedule_event(int type, mclock_t delay) { (void)type; (void)delay; ++pending; }
void remove_event(int type) { (void)type; assert(pending); --pending; }
int has_interrupt_event(int type) { (void)type; return pending != 0; }
void raise_rcp_interrupt(struct r4300_core* cpu, uint32_t intr) { cpu->mi.regs[MI_INTR_REG] |= intr; }
void clear_rcp_interrupt(struct r4300_core* cpu, uint32_t intr) { cpu->mi.regs[MI_INTR_REG] &= ~intr; }
void invalidate_r4300_cached_code(uint32_t addr, size_t size) { (void)addr; (void)size; }
void force_detected_rdram_size_hack(void) {}
void dd_pi_test(void) {}
void dd_update_bm(void* dd) { (void)dd; }
void DebugMessage(int level, const char* fmt, ...) { (void)level; (void)fmt; }
void dma_read_sram(struct pi_controller* pi) { (void)pi; }
void dma_write_sram(struct pi_controller* pi) { (void)pi; }
void init_sram(struct sram* s, void* u, void (*save)(void*), uint8_t* data)
{ (void)s; (void)u; (void)save; (void)data; }
void init_dd_rom(struct dd_rom* r, uint8_t* data, size_t size)
{ (void)r; (void)data; (void)size; }
void poweron_dd_rom(struct dd_rom* r) { (void)r; }

static uint32_t ram[64];
static uint32_t cartridge[8] = {0x01234567, 0x89abcdef};

static uint32_t status(struct pi_controller *pi)
{
    uint32_t value;
    read_pi_regs(pi, PI_STATUS_REG * 4, &value);
    return value;
}

static void start_dma(struct pi_controller *pi)
{
    pi->regs[PI_CART_ADDR_REG] = 0x10000000;
    pi->regs[PI_DRAM_ADDR_REG] = 0;
    write_pi_regs(pi, PI_WR_LEN_REG * 4, 15, ~0u);
}

static void complete_dma(struct pi_controller *pi)
{
    assert(pending);
    --pending;
    pi_end_of_dma_event(pi);
}

int main(void)
{
    struct pi_controller *pi = &g_dev.pi;
    pi->r4300 = &g_dev.r4300;
    pi->ri = &g_dev.ri;
    pi->ri->rdram.dram = ram;
    pi->ri->rdram.dram_size = sizeof(ram);
    init_cart_rom(&pi->cart_rom, (uint8_t*)cartridge, sizeof(cartridge));
    g_rom_size = sizeof(cartridge);

    write_pi_regs(pi, PI_STATUS_REG * 4, PI_STATUS_RESET | PI_STATUS_CLR_INTR, ~0u);
    assert(status(pi) == 0);

    start_dma(pi);
    assert((status(pi) & (PI_STATUS_DMA_BUSY | PI_STATUS_INTERRUPT)) == PI_STATUS_DMA_BUSY);
    complete_dma(pi);
    assert(status(pi) == PI_STATUS_INTERRUPT);
    /* The bit is derived on read; the stored register keeps no copy. */
    assert(pi->regs[PI_STATUS_REG] == 0);

    /* A new DMA can start while the previous interrupt is still pending. */
    start_dma(pi);
    assert((status(pi) & (PI_STATUS_DMA_BUSY | PI_STATUS_INTERRUPT)) ==
           (PI_STATUS_DMA_BUSY | PI_STATUS_INTERRUPT));
    complete_dma(pi);

    assert(status(pi) == PI_STATUS_INTERRUPT);
    write_pi_regs(pi, PI_STATUS_REG * 4, PI_STATUS_CLR_INTR, ~0u);
    assert(status(pi) == 0);

    /* Another source's MI interrupt does not leak into PI_STATUS. */
    raise_rcp_interrupt(pi->r4300, MI_INTR_SI | MI_INTR_SP);
    assert(status(pi) == 0);

    /* A cart IO write completes without raising the PI interrupt. */
    write_cart_rom(pi, 0x10000000, 0, ~0u);
    assert(status(pi) == PI_STATUS_IO_BUSY);
    complete_dma(pi);
    assert(status(pi) == 0);
    return 0;
}

/* Cartridge bus writes: the first write of a busy period owns the bus, the
 * next cartridge read returns its value and finishes it, and its expiry
 * raises no DMA completion interrupt (n64-systemtest cart-writing). */
#include "main/device.h"
#include "memory/memory.h"
#undef NDEBUG
#include <assert.h>
#include <string.h>

struct device g_dev;
int g_rom_size;
void cp0_update_count(void) {}
static unsigned events, interrupts, removals, clears, pending;
static int event_type;
static mclock_t event_delay;
void schedule_event(int type, mclock_t delay) { ++events; ++pending; event_type=type; event_delay=delay; }
mclock_t master_clock_now(void) { return 0; }
/* A DMA's delay is in Count without device time. */
void add_interrupt_event(int type, unsigned int delay) { schedule_event(type, mclock_from_count(delay)); }
void remove_event(int type) { assert(type == PI_INT && pending); --pending; ++removals; }
int has_interrupt_event(int type) { assert(type == PI_INT); return pending != 0; }
void raise_rcp_interrupt(struct r4300_core* cpu, uint32_t intr) { (void)cpu; assert(intr == MI_INTR_PI); ++interrupts; }
void clear_rcp_interrupt(struct r4300_core* cpu, uint32_t intr) { (void)cpu; assert(intr == MI_INTR_PI); ++clears; }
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
static uint32_t cartridge[4] = {0xfc000000, 0x11223344, 0x55667788, 0x99aabbcc};

static void start_dma(struct pi_controller *pi)
{
    pi->regs[PI_CART_ADDR_REG] = 0x10000000;
    pi->regs[PI_DRAM_ADDR_REG] = 0;
    write_pi_regs(pi, PI_WR_LEN_REG * 4, 1, ~0u);
}

static uint32_t read_word(struct pi_controller *pi)
{
    uint32_t word;
    read_cart_rom(pi, 0x10000000, &word);
    return word;
}

static void fire_pi(struct pi_controller *pi)
{
    assert(pending);
    --pending;
    pi_end_of_dma_event(pi);
}

/* n64-systemtest's "Temp value decay" stores, runs N iterations of a
 * 3-instruction loop and reads: the value must survive N = 10 and be gone at
 * N = 110. The write's duration holds that for every CountPerOp a ROM
 * setting can choose (1-3), at either speed: device_time is 0 in this test. */
static void check_decay_window(void)
{
    const mclock_t busy = mclock_from_rcp(PI_IO_WRITE_CYCLES);
    unsigned cpo;
    for (cpo = 1; cpo <= 3; ++cpo)
    {
        assert(busy > mclock_from_count((1 + 3 * 10) * cpo));
        assert(busy < mclock_from_count((1 + 3 * 110) * cpo));
    }
}

int main(void)
{
    struct pi_controller *pi = &g_dev.pi;
    unsigned old_events, old_interrupts, old_removals;
    uint32_t word;
    pi->r4300 = &g_dev.r4300;
    pi->ri = &g_dev.ri;
    pi->ri->rdram.dram = ram;
    pi->ri->rdram.dram_size = sizeof(ram);
    init_cart_rom(&pi->cart_rom, (uint8_t*)cartridge, sizeof(cartridge));
    poweron_cart_rom(&pi->cart_rom);
    g_rom_size = sizeof(cartridge);
    check_decay_window();

    /* The next read returns the written value and finishes the write. */
    write_cart_rom(pi, 0x10000000, 0, ~0u);
    assert(pi->regs[PI_STATUS_REG] == PI_STATUS_IO_BUSY);
    assert(events == 1 && event_type == PI_INT && event_delay == mclock_from_rcp(PI_IO_WRITE_CYCLES));
    assert(read_word(pi) == 0);
    assert(pi->regs[PI_STATUS_REG] == 0 && pending == 0 && removals == 1);
    assert(read_word(pi) == 0xfc000000);
    assert(interrupts == 0);

    /* Only the first write of a busy period reaches the bus; a narrow write
     * puts its own lane on it. */
    write_cart_rom(pi, 0x10000004, 0xaabbccdd, 0xffff0000);
    write_cart_rom(pi, 0x10000000, 0x11223344, ~0u);
    assert(events == 2 && pending == 1);
    assert(pi->regs[PI_STATUS_REG] == (PI_STATUS_IO_BUSY | PI_STATUS_ERROR));
    assert(read_word(pi) == 0xaabb0000);
    assert(read_word(pi) == 0xfc000000);
    assert(pi->regs[PI_STATUS_REG] == PI_STATUS_ERROR && pending == 0);

    /* A write that expires unread raises no interrupt and leaves ROM reads. */
    write_pi_regs(pi, PI_STATUS_REG * 4, PI_STATUS_RESET, ~0u);
    write_cart_rom(pi, 0x10000000, 0x55555555, ~0u);
    fire_pi(pi);
    assert(pi->regs[PI_STATUS_REG] == 0 && interrupts == 0);
    assert(read_word(pi) == 0xfc000000);

    /* A DMA cannot start while a write is pending. */
    memset(ram, 0x5a, sizeof(ram));
    write_cart_rom(pi, 0x10000000, 0, ~0u);
    old_events = events;
    start_dma(pi);
    assert(pi->regs[PI_STATUS_REG] == (PI_STATUS_IO_BUSY | PI_STATUS_ERROR));
    assert(events == old_events && ram[0] == 0x5a5a5a5a);
    write_pi_regs(pi, PI_RD_LEN_REG * 4, 1, ~0u);
    assert(events == old_events && cartridge[0] == 0xfc000000);
    fire_pi(pi);
    assert(interrupts == 0);

    /* During a DMA, reads see the ROM and a write cannot replace its event. */
    pi->regs[PI_STATUS_REG] = 0;
    start_dma(pi);
    assert(pi->regs[PI_STATUS_REG] & PI_STATUS_DMA_BUSY);
    old_events = events;
    assert(read_word(pi) == 0xfc000000 && pending == 1);
    write_cart_rom(pi, 0x10000000, 0x12340000, ~0u);
    assert(pi->regs[PI_STATUS_REG] & PI_STATUS_ERROR);
    assert(events == old_events);
    assert(read_word(pi) == 0xfc000000);
    fire_pi(pi);
    assert(interrupts == 1);
    assert(!(pi->regs[PI_STATUS_REG] & (PI_STATUS_DMA_BUSY | PI_STATUS_IO_BUSY)));
    assert(read_word(pi) == 0xfc000000);

    /* Reset aborts the active operation and clears sticky request errors. */
    old_removals = removals;
    write_cart_rom(pi, 0x10000000, 0, ~0u);
    start_dma(pi);
    assert(pi->regs[PI_STATUS_REG] & PI_STATUS_ERROR);
    write_pi_regs(pi, PI_STATUS_REG * 4, PI_STATUS_RESET, 0);
    assert(pi->regs[PI_STATUS_REG] & PI_STATUS_IO_BUSY);
    assert(removals == old_removals);
    write_pi_regs(pi, PI_STATUS_REG * 4, PI_STATUS_RESET | PI_STATUS_CLR_INTR, ~0u);
    assert(pi->regs[PI_STATUS_REG] == 0 && removals == old_removals + 1 && clears == 1);
    start_dma(pi);
    assert(pi->regs[PI_STATUS_REG] & PI_STATUS_DMA_BUSY);
    write_pi_regs(pi, PI_STATUS_REG * 4, PI_STATUS_RESET, ~0u);
    assert(pi->regs[PI_STATUS_REG] == 0 && removals == old_removals + 2 && pending == 0);

    /* Legacy overlapping DMAs keep both completion interrupts. */
    old_events = events; old_interrupts = interrupts;
    start_dma(pi);
    start_dma(pi);
    assert(events == old_events + 2);
    assert(!(pi->regs[PI_STATUS_REG] & PI_STATUS_ERROR));
    fire_pi(pi);
    fire_pi(pi);
    assert(interrupts == old_interrupts + 2);

    /* A stale DMA completion cannot take ownership of a new CPU IO event. */
    old_events = events; old_interrupts = interrupts;
    start_dma(pi);
    start_dma(pi);
    fire_pi(pi);
    write_cart_rom(pi, 0x10000000, 0x12345678, ~0u);
    assert(events == old_events + 2 && pending == 1);
    assert(pi->regs[PI_STATUS_REG] == PI_STATUS_ERROR);
    assert(read_word(pi) == 0xfc000000 && pending == 1);
    fire_pi(pi);
    assert(interrupts == old_interrupts + 2);
    write_cart_rom(pi, 0x10000000, 0xabcdef01, ~0u);
    assert(events == old_events + 3 && pending == 1);
    fire_pi(pi);
    assert(interrupts == old_interrupts + 2);

    /* Reset drains all legacy duplicate events, including the final one. */
    write_pi_regs(pi, PI_STATUS_REG * 4, PI_STATUS_RESET, ~0u);
    start_dma(pi);
    start_dma(pi);
    assert(pending == 2);
    old_removals = removals;
    write_pi_regs(pi, PI_STATUS_REG * 4, PI_STATUS_RESET, ~0u);
    assert(pending == 0 && removals == old_removals + 2);
    assert(pi->regs[PI_STATUS_REG] == 0);

    /* The memory map hands the whole 64 KiB region holding the ROM's last
     * byte to these reads, so a word past the end of the ROM reads 0, not
     * whatever follows the ROM buffer. */
    init_cart_rom(&pi->cart_rom, (uint8_t*)cartridge, 8);
    assert(read_word(pi) == 0xfc000000);
    read_cart_rom(pi, 0x10000004, &word);
    assert(word == 0x11223344);
    read_cart_rom(pi, 0x10000008, &word);
    assert(word == 0);
    read_cart_rom(pi, 0x1000fffc, &word);
    assert(word == 0);
    return 0;
}

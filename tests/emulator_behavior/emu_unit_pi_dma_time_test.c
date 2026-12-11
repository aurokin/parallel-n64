/* With device time a PI DMA keeps the bus for the time its domain's timing
 * registers give: a latch per page, a strobe and a release per 16-bit word,
 * and the RDRAM side's fixed cost per 128-byte block.
 *
 * The console figures are n64-systembench's "PI DMA" rows (RCP cycles from
 * the length write to DMA-busy clearing, cartridge timing LAT 0x40, PWD 0x12,
 * PGS 7, RLS 3). The model must stay within 2% of them from 128 bytes up; the
 * 8-byte row includes the benchmark's own polling and is held to 8%.
 * Durations are checked in RCP cycles, through the master clock's conversion;
 * the main line's are in Count. */
#include "main/device.h"
#include "main/device_time.h"
#include "memory/memory.h"
#undef NDEBUG
#include <assert.h>
#include <string.h>

struct device g_dev;
int g_rom_size;
void cp0_update_count(void) {}
static unsigned pending, sram_reads, sram_writes;
static mclock_t event_delay;
void add_interrupt_event(int type, unsigned int delay) { assert(type == PI_INT); ++pending; event_delay = mclock_from_count(delay); }
void schedule_event(int type, mclock_t delay) { assert(type == PI_INT); ++pending; event_delay = delay; }
void remove_event(int type) { (void)type; assert(pending); --pending; }
int has_interrupt_event(int type) { (void)type; return pending != 0; }
void raise_rcp_interrupt(struct r4300_core* cpu, uint32_t intr) { cpu->mi.regs[MI_INTR_REG] |= intr; }
void clear_rcp_interrupt(struct r4300_core* cpu, uint32_t intr) { cpu->mi.regs[MI_INTR_REG] &= ~intr; }
void invalidate_r4300_cached_code(uint32_t addr, size_t size) { (void)addr; (void)size; }
void force_detected_rdram_size_hack(void) {}
void dd_pi_test(void) {}
void dd_update_bm(void* dd) { (void)dd; }
void DebugMessage(int level, const char* fmt, ...) { (void)level; (void)fmt; }
void dma_read_sram(struct pi_controller* pi) { (void)pi; ++sram_reads; }
void dma_write_sram(struct pi_controller* pi) { (void)pi; ++sram_writes; }
void init_sram(struct sram* s, void* u, void (*save)(void*), uint8_t* data)
{ (void)s; (void)u; (void)save; (void)data; }
void init_dd_rom(struct dd_rom* r, uint8_t* data, size_t size)
{ (void)r; (void)data; (void)size; }
void poweron_dd_rom(struct dd_rom* r) { (void)r; }

static uint32_t ram[0x10000 / 4];
static uint32_t rom[0x2000 / 4];

static void set_domain(int domain, uint32_t lat, uint32_t pwd, uint32_t pgs, uint32_t rls)
{
    const uint32_t base = (domain == 2 ? PI_BSD_DOM2_LAT_REG : PI_BSD_DOM1_LAT_REG) * 4;
    write_pi_regs(&g_dev.pi, base, lat, ~0u);
    write_pi_regs(&g_dev.pi, base + 4, pwd, ~0u);
    write_pi_regs(&g_dev.pi, base + 8, pgs, ~0u);
    write_pi_regs(&g_dev.pi, base + 12, rls, ~0u);
}

/* Starts a DMA of `size` bytes and returns the time its completion event is
 * scheduled after, having delivered that event. */
static mclock_t dma(uint32_t length_reg, uint32_t cart, uint32_t size)
{
    struct pi_controller *pi = &g_dev.pi;
    write_pi_regs(pi, PI_CART_ADDR_REG * 4, cart, ~0u);
    write_pi_regs(pi, PI_DRAM_ADDR_REG * 4, 0x400, ~0u);
    write_pi_regs(pi, length_reg * 4, size - 1, ~0u);
    assert(pending == 1 && (pi->regs[PI_STATUS_REG] & PI_STATUS_DMA_BUSY));
    --pending;
    pi_end_of_dma_event(pi);
    assert(!(pi->regs[PI_STATUS_REG] & (PI_STATUS_DMA_BUSY | PI_STATUS_IO_BUSY | PI_STATUS_ERROR)));
    return event_delay;
}

static mclock_t from_cart(uint32_t cart, uint32_t size) { return dma(PI_WR_LEN_REG, cart, size); }

/* Count ticks until an engine takes an event scheduled `delay` ahead: at the
 * first tick at or after its time. */
static unsigned count_ticks(mclock_t delay) { return (unsigned)((delay + MCLOCK_PER_COUNT - 1) / MCLOCK_PER_COUNT); }

/* The model's cycles for a cartridge DMA of `size` bytes against a console's. */
static void within(uint32_t size, unsigned console_cycles, unsigned percent)
{
    const double model = (double)pi_dma_bus_cycles(&g_dev.pi, 0x10000000, size);
    assert(model >= console_cycles * (100.0 - percent) / 100 && model <= console_cycles * (100.0 + percent) / 100);
}

int main(void)
{
    struct pi_controller *pi = &g_dev.pi;
    pi->r4300 = &g_dev.r4300;
    pi->ri = &g_dev.ri;
    pi->ri->rdram.dram = ram;
    pi->ri->rdram.dram_size = sizeof(ram);
    init_cart_rom(&pi->cart_rom, (uint8_t*)rom, sizeof(rom));
    g_rom_size = sizeof(rom);
    g_dev.sp.regs[SP_STATUS_REG] = SP_STATUS_HALT;

    /* The development switch names devices; anything else leaves all four
     * on the main line's timing. */
    assert(device_time_members(NULL) == 0 && device_time_members("0") == 0);
    assert(device_time_members("1") == DEVICE_TIME_ALL && device_time_members("all") == DEVICE_TIME_ALL);
    assert(device_time_members("pi,vi") == (DEVICE_TIME_PI | DEVICE_TIME_VI));
    assert(device_time_members("si") == DEVICE_TIME_SI && device_time_members("ai,pix") == DEVICE_TIME_AI);

    /* The console's four rows, and the model's exact value for each. */
    pi->device_time = 1;
    set_domain(1, 0x40, 0x12, 0x07, 0x03);
    set_domain(2, 0xff, 0xff, 0x00, 0x03);
    assert(from_cart(0x10000000, 8) == mclock_from_rcp(179));
    within(8, 193, 8);
    assert(from_cart(0x10000000, 128) == mclock_from_rcp(1579));
    within(128, 1591, 2);
    assert(from_cart(0x10000000, 1024) == mclock_from_rcp(12158));
    within(1024, 12168, 2);
    assert(from_cart(0x10000000, 65536) == mclock_from_rcp(778112));
    within(65536, 777807, 2);

    /* The bus moves whole words: an odd length costs the even one above it.
     * A transfer that crosses a page latches a second address. */
    assert(from_cart(0x10000000, 7) == from_cart(0x10000000, 8));
    assert(from_cart(0x100001fc, 8) == mclock_from_rcp(179 + 79));

    /* The time is the registers', not the device's or the direction's: the
     * same request is quicker with a faster bus and the same from an address
     * the cartridge does not fill. */
    set_domain(1, 0, 0, 0, 0);
    assert(from_cart(0x10000000, 8) == mclock_from_rcp(2 * 15 + 4 * 2 + 8));
    set_domain(1, 0x40, 0x12, 0x07, 0x03);
    assert(from_cart(0x13000000, 1024) == mclock_from_rcp(12158));
    assert(from_cart(0x1fc00000, 1024) == mclock_from_rcp(12158));

    /* Save memory and the 64DD's buffers are on domain 2, in both
     * directions; the 64DD's IPL ROM is on domain 1. libultra's SRAM timing:
     * one 32 KiB page, 16 cycles a word. */
    set_domain(2, 0x05, 0x0c, 0x0d, 0x02);
    assert(from_cart(0x08000000, 0x8000) == mclock_from_rcp(20 + 0x4000 * 16 + 256 * 28));
    assert(dma(PI_RD_LEN_REG, 0x08000000, 0x8000) == mclock_from_rcp(20 + 0x4000 * 16 + 256 * 28));
    assert(sram_reads == 1 && sram_writes == 1);
    assert(from_cart(0x05000400, 0x100) == mclock_from_rcp(20 + 0x80 * 16 + 2 * 28));
    assert(from_cart(0x06000000, 1024) == mclock_from_rcp(12158));

    /* IPL3's 1 MiB boot segment load takes its bus time, 0.2 s, unless an
     * RSP program runs beside it (the CIC x105 boot code's, whose wait this
     * core cannot yet time): then it is taken at the main line's one Count
     * per 8 bytes (the duration is whole RCP cycles, a fraction of a tick
     * short of it). Only that load is exempt. */
    assert(from_cart(0x10001000, 0x100000) == mclock_from_rcp(12449792));
    g_dev.sp.regs[SP_STATUS_REG] = 0;
    assert(count_ticks(from_cart(0x10001000, 0x100000)) == 0x100000 / 8);
    assert(count_ticks(from_cart(0x06001000, 0x100000)) == 0x100000 / 8);
    assert(from_cart(0x10001000, 0x80000) == mclock_from_rcp(12449792 / 2));
    assert(from_cart(0x10002000, 0x100000) == mclock_from_rcp(12449792));

    /* One bus and no queue: a DMA asked for during another sets the error
     * bit and is dropped, leaving the first one's completion alone. */
    write_pi_regs(pi, PI_CART_ADDR_REG * 4, 0x10000000, ~0u);
    write_pi_regs(pi, PI_DRAM_ADDR_REG * 4, 0x400, ~0u);
    write_pi_regs(pi, PI_WR_LEN_REG * 4, 1023, ~0u);
    write_pi_regs(pi, PI_WR_LEN_REG * 4, 7, ~0u);
    assert(pending == 1 && event_delay == mclock_from_rcp(12158));
    assert(pi->regs[PI_STATUS_REG] & PI_STATUS_ERROR);
    --pending;
    pi_end_of_dma_event(pi);
    write_pi_regs(pi, PI_STATUS_REG * 4, 1, ~0u);

    /* Without device time the same request keeps the main line's duration,
     * so the switch isolates this device. */
    pi->device_time = 0;
    g_dev.sp.regs[SP_STATUS_REG] = SP_STATUS_HALT;
    assert(from_cart(0x10000000, 4096) == mclock_from_count(4096 / 8));
    return 0;
}

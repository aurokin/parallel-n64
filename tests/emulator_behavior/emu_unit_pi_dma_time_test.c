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
#include "main/rom.h"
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

static uint32_t ram[0x800000 / 4];
static uint32_t rom[0x102000 / 4];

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

/* The model's cycles for a cartridge DMA of `size` bytes against a console's. */
static void within(uint32_t size, unsigned console_cycles, unsigned percent)
{
    const double model = (double)from_cart(0x10000000, size) / MCLOCK_PER_RCP;
    assert(model >= console_cycles * (100.0 - percent) / 100 && model <= console_cycles * (100.0 + percent) / 100);
}

/* Model the CPU side of the original libdragon dma_wait at two Count
 * ticks per instruction. Events are taken at branch boundaries, after
 * the delay slot. An event during a poll affects the next load only. */
static void branch(unsigned count)
{
    if (pending && mclock_from_count(count) >= event_delay)
    {
        --pending;
        pi_end_of_dma_event(&g_dev.pi);
    }
}

static unsigned timed_read(unsigned dram, unsigned size)
{
    struct pi_controller *pi = &g_dev.pi;
    const unsigned busy = PI_STATUS_DMA_BUSY | PI_STATUS_IO_BUSY;
    uint32_t status;
    unsigned count = 0, start;
    write_pi_regs(pi, PI_STATUS_REG * 4, PI_STATUS_CLR_INTR, ~0u);
    write_pi_regs(pi, PI_DRAM_ADDR_REG * 4, dram, ~0u);
    write_pi_regs(pi, PI_CART_ADDR_REG * 4, 0x10000000, ~0u);
    write_pi_regs(pi, PI_WR_LEN_REG * 4, size - 1, ~0u);
    start = count;
    assert(pending == 1);
    read_pi_regs(pi, PI_STATUS_REG * 4, &status);
    assert(status == busy);
    count += 3 * 2; /* Count read, call, slot */
    branch(count);
    count += 2 * 2; /* address setup and alignment nop */
    do
    {
        read_pi_regs(pi, PI_STATUS_REG * 4, &status);
        assert(status == (pending ? busy : PI_STATUS_INTERRUPT));
        count += 4 * 2; /* load, mask, conditional branch, slot */
        branch(count);
        assert(count < 1000);
    } while (status & busy);
    count += 2 * 2; /* return and slot before the second Count read */
    write_pi_regs(pi, PI_STATUS_REG * 4, PI_STATUS_CLR_INTR, ~0u);
    read_pi_regs(pi, PI_STATUS_REG * 4, &status);
    assert(status == 0);
    return count - start;
}

static void check_poll_timing(void)
{
    /* Hardware envelopes from n64_pi_dma_test, RAM offset 0x780.
     * Compare with the suite's 10% allowance for polling granularity. */
    static const unsigned ranges[][2] = {
        {105, 120}, {105, 112}, {126, 172}, {127, 135}, {145, 151},
        {137, 146}, {158, 165}, {158, 165}, {181, 188}
    };
    unsigned i, split;
    for (i = 0; i < sizeof(ranges) / sizeof(ranges[0]); ++i)
    {
        unsigned ticks = timed_read(0x780, i + 1);
        assert(ticks * 10 >= ranges[i][0] * 9 && ticks * 10 <= ranges[i][1] * 11);
    }
    /* The same seven bytes at the row edge require two buffer transfers. */
    split = timed_read(0x7fe, 7);
    assert(split * 10 >= 186 * 9 && split * 10 <= 195 * 11);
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
    check_poll_timing();
    assert(from_cart(0x10000000, 8) == mclock_from_rcp(199));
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
    assert(from_cart(0x100001fc, 8) == mclock_from_rcp(199 + 79));

    /* The time is the registers', not the device's or the direction's: the
     * same request is quicker with a faster bus and the same from an address
     * the cartridge does not fill. */
    set_domain(1, 0, 0, 0, 0);
    assert(from_cart(0x10000000, 8) == mclock_from_rcp(2 * 15 + 4 * 2 + 28));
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

    /* Either timing switch puts IPL3's boot load on the bus, even
     * beside a running RSP. Stalls alone leave other requests alone. */
    assert(from_cart(0x10001000, 0x100000) == mclock_from_rcp(12449792));
    g_dev.sp.regs[SP_STATUS_REG] = 0;
    pi->dd_rom.rom = (uint8_t*)rom;
    pi->dd_rom.rom_size = sizeof(rom);
    for (unsigned flags = 0; flags < 4; ++flags)
    {
        pi->device_time = flags & 1;
        g_dev.sp.stalls = flags >> 1;
        const mclock_t boot = flags ? mclock_from_rcp(12449792) : mclock_from_count(0x100000 / 8);
        assert(from_cart(0x10001000, 0x100000) == boot);
        assert(from_cart(0x06001000, 0x100000) == boot);
        assert(from_cart(0x10001000, 0x80000) == (pi->device_time ?
                    mclock_from_rcp(12449792 / 2) : mclock_from_count(0x80000 / 8)));
        assert(from_cart(0x10002000, 0x100000) == (pi->device_time ?
                    mclock_from_rcp(12449792) : mclock_from_count(0x100000 / 8)));
    }
    g_dev.sp.stalls = 0;

    /* One bus and no queue: a DMA asked for during another sets the error
     * bit and is dropped, leaving the first one's completion alone. */
    write_pi_regs(pi, PI_CART_ADDR_REG * 4, 0x10000000, ~0u);
    write_pi_regs(pi, PI_DRAM_ADDR_REG * 4, 0x400, ~0u);
    write_pi_regs(pi, PI_WR_LEN_REG * 4, 1023, ~0u);
    write_pi_regs(pi, PI_WR_LEN_REG * 4, 7, ~0u);
    /* Dropped requests use up nothing of what a field may copy (ri/dma_work.h). */
    for (unsigned i = 0; i < 8; ++i)
        write_pi_regs(pi, PI_WR_LEN_REG * 4, 0xFFFFFF, ~0u);
    assert(pending == 1 && event_delay == mclock_from_rcp(12158));
    assert(pi->regs[PI_STATUS_REG] & PI_STATUS_ERROR);
    --pending;
    pi_end_of_dma_event(pi);
    write_pi_regs(pi, PI_STATUS_REG * 4, 1, ~0u);
    assert(from_cart(0x10000000, 1024) == mclock_from_rcp(12158));

    /* Without device time the same request keeps the main line's duration,
     * so the switch isolates this device. */
    pi->device_time = 0;
    g_dev.sp.regs[SP_STATUS_REG] = SP_STATUS_HALT;
    for (unsigned size = 1; size <= 9; ++size)
    {
        uint32_t value;
        assert(timed_read(0x780, size) == 22);
        read_pi_regs(pi, PI_DRAM_ADDR_REG * 4, &value);
        assert(value == 0x780 + ((size + 7) & ~7u));
        read_pi_regs(pi, PI_CART_ADDR_REG * 4, &value);
        assert(value == 0x10000000 + ((size + 1) & ~1u));
        read_pi_regs(pi, PI_WR_LEN_REG * 4, &value);
        assert(value == 0x7f);
        assert(event_delay == mclock_from_count(((size + 1) & ~1u) / 8));
    }
    assert(from_cart(0x10000000, 4096) == mclock_from_count(4096 / 8));

    /* It is clipped at the end of the ROM and of 8 MiB of RDRAM. A DMA that
     * starts at or past either end takes as long as it was asked for. */
    assert(from_cart(0x10000000 + sizeof(rom) - 1024, 4096) == mclock_from_count(1024 / 8));
    assert(from_cart(0x10000000 + sizeof(rom), 4096) == mclock_from_count(4096 / 8));
    assert(from_cart(0x10000000 + sizeof(rom) + 1024, 4096) == mclock_from_count(4096 / 8));
    write_pi_regs(pi, PI_CART_ADDR_REG * 4, 0x10000000, ~0u);
    write_pi_regs(pi, PI_DRAM_ADDR_REG * 4, 0x800400, ~0u);
    write_pi_regs(pi, PI_WR_LEN_REG * 4, 4095, ~0u);
    assert(pending == 1 && event_delay == mclock_from_count(4096 / 8));
    --pending;
    pi_end_of_dma_event(pi);

    /* Rat Attack's threads are ordered by how long its ROM loads take. */
    g_dev.r4300.special_rom = RAT_ATTACK;
    assert(from_cart(0x10000000, 1024) == mclock_from_rcp(12158));
    return 0;
}

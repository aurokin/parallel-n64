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
static mclock_t event_delay, clock_now;
mclock_t master_clock_now(void) { return clock_now; }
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

/* Starts a DMA of `size` bytes and returns the time until it is over, having
 * delivered its events (a ROM load with device time has one for each KiB). */
static mclock_t dma(uint32_t length_reg, uint32_t cart, uint32_t size)
{
    struct pi_controller *pi = &g_dev.pi;
    const mclock_t start = clock_now;
    write_pi_regs(pi, PI_CART_ADDR_REG * 4, cart, ~0u);
    write_pi_regs(pi, PI_DRAM_ADDR_REG * 4, 0x400, ~0u);
    write_pi_regs(pi, length_reg * 4, size - 1, ~0u);
    do
    {
        assert(pending == 1 && (pi->regs[PI_STATUS_REG] & PI_STATUS_DMA_BUSY));
        clock_now += event_delay;
        --pending;
        pi_end_of_dma_event(pi);
    } while (pending);
    assert(!(pi->regs[PI_STATUS_REG] & (PI_STATUS_DMA_BUSY | PI_STATUS_IO_BUSY | PI_STATUS_ERROR)));
    return clock_now - start;
}

static mclock_t from_cart(uint32_t cart, uint32_t size) { return dma(PI_WR_LEN_REG, cart, size); }

/* The bus time of the whole load at once: what its pieces have to add up to. */
static mclock_t from_cart_at(uint32_t dram, uint32_t cart, uint32_t size)
{
    const uint32_t len = (size + 1) & ~1u, pages = ((cart + len - 1) >> 9) - (cart >> 9) + 1;
    uint32_t at = dram, left = size, first = 1, max = 128, blocks = 0;
    while (left)
    {
        const uint32_t m = at & 7, row = 0x800 - (at & 0x7ff);
        const uint32_t block = max - m < row ? max - m : row, chunk = left < block ? left : block, read = (chunk + 1) & ~1u;
        const uint32_t written = chunk <= m ? 0 : first && chunk < 127 - m ? chunk - m : (chunk - m + 1) & ~1u;
        left = read < left ? left - read : 0;
        at = (at + written + 7) & ~7u;
        max = row < 8 ? 128 - m : 128;
        first = 0;
        ++blocks;
    }
    return mclock_from_rcp(pages * (0x40 + 15) + len / 2 * (0x12 + 3 + 2) + 28 * blocks);
}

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

static uint32_t reg(unsigned r) { uint32_t v; read_pi_regs(&g_dev.pi, r * 4, &v); return v; }
static uint8_t *byte_at(uint32_t *words, uint32_t address) { return (uint8_t*)words + (address ^ S8); }

static void request(uint32_t dram, uint32_t cart, uint32_t size)
{
    struct pi_controller *pi = &g_dev.pi;
    write_pi_regs(pi, PI_STATUS_REG * 4, PI_STATUS_CLR_INTR, ~0u);
    write_pi_regs(pi, PI_DRAM_ADDR_REG * 4, dram, ~0u);
    write_pi_regs(pi, PI_CART_ADDR_REG * 4, cart, ~0u);
    write_pi_regs(pi, PI_WR_LEN_REG * 4, size - 1, ~0u);
}

/* The time to the next event passes, and `late` more: an engine takes an
 * event at the end of a block of instructions. */
static void next_event(mclock_t late)
{
    assert(pending == 1);
    clock_now += event_delay + late;
    --pending;
    pi_end_of_dma_event(&g_dev.pi);
}

/* A load with device time brings the bytes a load without it does. They come
 * in order: at any moment every byte below PI_DRAM_ADDR has arrived and no
 * byte from there on, which is what libdragon's decompressors read the
 * register for. The PI stays busy, and raises nothing, until the last byte.
 * Late events do not make the load longer. */
static void check_load_progress(uint32_t dram, uint32_t cart, uint32_t size)
{
    static uint32_t want[sizeof(ram) / sizeof(ram[0])];
    struct pi_controller *pi = &g_dev.pi;
    const uint32_t end = dram + size + 16;
    const mclock_t start = clock_now;
    uint32_t end_dram, end_cart, before = dram, i;
    unsigned pieces = 0;

    memset(ram, 0xee, sizeof(ram));
    pi->device_time = 0;
    request(dram, cart, size);
    next_event(0);
    end_dram = reg(PI_DRAM_ADDR_REG);
    end_cart = reg(PI_CART_ADDR_REG);
    memcpy(want, ram, sizeof(ram));

    clock_now = start;
    memset(ram, 0xee, sizeof(ram));
    pi->device_time = 1;
    request(dram, cart, size);
    for (;;)
    {
        const uint32_t now = reg(PI_DRAM_ADDR_REG);
        const int busy = pending != 0;

        assert(reg(PI_STATUS_REG) == (busy ? PI_STATUS_DMA_BUSY | PI_STATUS_IO_BUSY : PI_STATUS_INTERRUPT));
        assert(now >= before && now - before <= 1024);
        for (i = dram & ~7u; i < end; ++i)
            assert(*byte_at(ram, i) == (i < now ? *byte_at(want, i) : 0xee));
        if (!busy)
            break;
        before = now;
        ++pieces;
        next_event(pieces % 3 * 40);
    }
    assert(reg(PI_DRAM_ADDR_REG) == end_dram && reg(PI_CART_ADDR_REG) == end_cart);
    assert(memcmp(ram, want, sizeof(ram)) == 0);
    assert(pieces >= size / 1024 && pieces <= size / 1024 + 2);
    clock_now -= (pieces % 3) * 40; /* the last event was this late */
    assert(clock_now - start == from_cart_at(dram, cart, size));
}

static void check_loads_in_pieces(void)
{
    struct pi_controller *pi = &g_dev.pi;
    unsigned i;

    for (i = 0; i < sizeof(rom); ++i)
        ((uint8_t*)rom)[i] = (uint8_t)(i * 7 + (i >> 8)) & 0x7f; /* never 0xee */
    check_load_progress(0x400, 0x10000000, 1024);
    check_load_progress(0x400, 0x10000000, 1025);
    check_load_progress(0x24e3a0, 0x10012340, 0x2000);
    check_load_progress(0x7fe, 0x10000102, 9001);
    check_load_progress(0x7fc, 0x10000102, 10);
    check_load_progress(0x12346, 0x100001fe, 5000);
    check_load_progress(0x12340, 0x10000000 + sizeof(rom) - 3000, 3000);

    /* A reset stops the load: what has not arrived never does, and the next
     * load is whole. */
    memset(ram, 0xee, sizeof(ram));
    request(0x1000, 0x10000000, 4096);
    next_event(0);
    write_pi_regs(pi, PI_STATUS_REG * 4, PI_STATUS_RESET, ~0u);
    assert(!pending && !(reg(PI_STATUS_REG) & PI_STATUS_DMA_BUSY));
    assert(*byte_at(ram, 0x13ff) != 0xee && *byte_at(ram, 0x1400) == 0xee);
    check_load_progress(0x400, 0x10000000, 4096);

    /* A state made with device time and loaded without it: the rest lands at
     * the next piece's event, and the load is over. */
    memset(ram, 0xee, sizeof(ram));
    request(0x1000, 0x10000000, 4096);
    next_event(0);
    pi->device_time = 0;
    next_event(0);
    assert(!pending && reg(PI_STATUS_REG) == PI_STATUS_INTERRUPT);
    assert(reg(PI_DRAM_ADDR_REG) == 0x2000 && reg(PI_CART_ADDR_REG) == 0x10001000);
    for (i = 0; i < 4096; ++i)
        assert(*byte_at(ram, 0x1000 + i) == *byte_at(rom, i));
    assert(*byte_at(ram, 0x2000) == 0xee);
    write_pi_regs(pi, PI_STATUS_REG * 4, PI_STATUS_CLR_INTR, ~0u);

    /* The same, and the program starts a second load into the same buffer
     * before that event: the second load's bytes stay. */
    pi->device_time = 1;
    request(0x1000, 0x10000000, 4096);
    next_event(0);
    pi->device_time = 0;
    request(0x1800, 0x10008000, 1024);
    assert(pending == 2);
    for (--pending; pending; --pending)
        pi_end_of_dma_event(pi);
    pi_end_of_dma_event(pi);
    for (i = 0; i < 4096; ++i)
        assert(*byte_at(ram, 0x1000 + i) == *byte_at(rom, i >= 0x800 && i < 0xc00 ? 0x8000 + i - 0x800 : i));
    write_pi_regs(pi, PI_STATUS_REG * 4, PI_STATUS_CLR_INTR, ~0u);
    pi->device_time = 1;

    /* A damaged state's time for the next piece does not keep the PI busy:
     * the rest takes its bus time from now on. */
    static const mclock_t damaged[] = { INT64_MAX, INT64_MAX / 2, INT64_MIN, INT64_MIN / 2 };
    for (i = 0; i < sizeof(damaged) / sizeof(damaged[0]); ++i)
    {
        request(0x1000, 0x10000000, 4096);
        pi->load.due = damaged[i];
        next_event(0);
        const mclock_t start = clock_now;
        while (pending)
            next_event(0);
        assert(clock_now - start == from_cart_at(0x1400, 0x10000400, 3072));
        write_pi_regs(pi, PI_STATUS_REG * 4, PI_STATUS_CLR_INTR, ~0u);
    }

    /* A 64DD IPL load that runs past the end of its range stays the IPL's, on
     * domain 1, to its last byte. */
    pi->dd_rom.rom = (uint8_t*)rom + 0x1000;
    pi->dd_rom.rom_size = 0x4000;
    check_load_progress(0x400, 0x07fffcc0, 0x3137);
    check_load_progress(0x400, 0x07fff000, 0x2000);
    pi->dd_rom.rom = NULL;
    pi->dd_rom.rom_size = 0;
}

/* Rocket: Robot on Wheels: the same load again, with nothing to drop the CPU's
 * copy of the buffer between. It keeps the bus as long as the first, in one
 * event, ends with the same registers and brings nothing to RDRAM
 * (cpu_has_buffer_cached). A reset during a load leaves no copy to keep. */
static void check_repeated_load(void)
{
    struct pi_controller *pi = &g_dev.pi;
    const mclock_t whole = from_cart_at(0x400, 0x10000000, 4096);
    unsigned i;

    g_dev.r4300.special_rom = ROCKET_ROBOT;
    assert(from_cart(0x10000000, 4096) == whole && *byte_at(ram, 0x13ff) == *byte_at(rom, 0xfff));
    memset(ram, 0xee, sizeof(ram));
    request(0x400, 0x10000000, 4096);
    assert(pending == 1 && event_delay == whole && !pi->load.left);
    assert((reg(PI_STATUS_REG) & (PI_STATUS_DMA_BUSY | PI_STATUS_IO_BUSY)) == (PI_STATUS_DMA_BUSY | PI_STATUS_IO_BUSY));
    next_event(0);
    assert(!pending && reg(PI_STATUS_REG) == PI_STATUS_INTERRUPT);
    assert(reg(PI_DRAM_ADDR_REG) == 0x1400 && reg(PI_CART_ADDR_REG) == 0x10001000);
    for (i = 0; i < sizeof(ram); ++i)
        assert(*byte_at(ram, i) == 0xee);

    request(0x2000, 0x10000000, 4096);
    next_event(0);
    write_pi_regs(pi, PI_STATUS_REG * 4, PI_STATUS_RESET, ~0u);
    request(0x2000, 0x10000000, 4096);
    while (pending)
        next_event(0);
    for (i = 0; i < 4096; ++i)
        assert(*byte_at(ram, 0x2000 + i) == *byte_at(rom, i));
    write_pi_regs(pi, PI_STATUS_REG * 4, PI_STATUS_CLR_INTR, ~0u);
    g_dev.r4300.special_rom = NORMAL_ROM;
    g_dev.r4300.cached_load = 0;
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
    check_loads_in_pieces();
    check_repeated_load();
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

    /* The threads of Rat Attack, J.League Tactics Soccer and Mahjong Hourouki
     * Classic are ordered by how long ROM loads take. */
    g_dev.r4300.special_rom = CARTRIDGE_BUS_TIME;
    assert(from_cart(0x10000000, 1024) == mclock_from_rcp(12158));
    return 0;
}

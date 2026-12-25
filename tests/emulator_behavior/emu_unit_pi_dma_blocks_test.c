/* Cartridge-to-RDRAM PI DMA splits into blocks like the hardware: short and
 * RDRAM-misaligned transfers write the bytes n64-systemtest measured, and
 * PI_CART_ADDR and PI_DRAM_ADDR advance past the transfer. The expected
 * values below restate the formulas of n64-systemtest's cart_memory DMA
 * tests ("small sizes", "misaligned", "misaligned, cross page" and
 * "misaligned, end of page"), which were checked on hardware. */
#include "main/device.h"
#include "memory/memory.h"
#undef NDEBUG
#include <assert.h>
#include <stdio.h>
#include <string.h>

struct device g_dev;
int g_rom_size;
void cp0_update_count(void) {}
static unsigned pending;
void add_interrupt_event(int type, unsigned int delay) { (void)type; (void)delay; ++pending; }
/* Device time's call; it is off here. */
mclock_t master_clock_now(void) { return 0; }
void schedule_event(int type, mclock_t delay) { (void)type; (void)delay; assert(!"device time is off"); }
void remove_event(int type) { (void)type; assert(pending); --pending; }
int has_interrupt_event(int type) { (void)type; return pending != 0; }
void raise_rcp_interrupt(struct r4300_core* cpu, uint32_t intr) { cpu->mi.regs[MI_INTR_REG] |= intr; }
void clear_rcp_interrupt(struct r4300_core* cpu, uint32_t intr) { cpu->mi.regs[MI_INTR_REG] &= ~intr; }
void invalidate_r4300_cached_code(uint32_t addr, size_t size) { (void)addr; (void)size; }
static unsigned size_hack_calls;
void force_detected_rdram_size_hack(void) { ++size_hack_calls; }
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

enum { RAM_SIZE = 0x10000, ROM_SIZE = 0x2000, CART_OFFSET = 0x400, TARGET = 0x4000 };
static uint32_t ram[RAM_SIZE / 4];
static uint32_t rom[ROM_SIZE / 4];

static uint8_t ram_byte(uint32_t address) { return ((uint8_t*)ram)[address ^ S8]; }

static void run_dma(uint32_t cart, uint32_t dram, uint32_t size)
{
    struct pi_controller *pi = &g_dev.pi;
    write_pi_regs(pi, PI_STATUS_REG * 4, PI_STATUS_RESET | PI_STATUS_CLR_INTR, ~0u);
    write_pi_regs(pi, PI_CART_ADDR_REG * 4, cart, ~0u);
    write_pi_regs(pi, PI_DRAM_ADDR_REG * 4, dram, ~0u);
    write_pi_regs(pi, PI_WR_LEN_REG * 4, size - 1, ~0u);
    assert(pending == 1);
    --pending;
    pi_end_of_dma_event(pi);
}

/* expected[x] < 0 marks an RDRAM byte the DMA must leave untouched. */
static void check(const char *name, uint32_t misalign, uint32_t page_offset,
        uint32_t size, const int *expected, int actual_size,
        int cart_transfer, int rdram_transfer)
{
    const uint32_t cart = 0x10000000 + CART_OFFSET;
    const uint32_t dram = TARGET + misalign + (page_offset < 16 ? 16 : page_offset);
    uint32_t value;
    int x;

    memset(ram, 0xaa, sizeof(ram));
    run_dma(cart, dram, size);
    for (x = -16; x < actual_size + 16; ++x)
    {
        int want = (x < 0 || x >= actual_size || expected[x] < 0) ? 0xaa : expected[x];
        if (ram_byte(dram + x) != want)
        {
            fprintf(stderr, "%s (%u, %u): byte %d is 0x%02x, expected 0x%02x\n",
                    name, misalign, size, x, ram_byte(dram + x), want);
            assert(0);
        }
    }
    read_pi_regs(&g_dev.pi, PI_CART_ADDR_REG * 4, &value);
    assert((int)(value - cart) == cart_transfer);
    read_pi_regs(&g_dev.pi, PI_DRAM_ADDR_REG * 4, &value);
    assert((int)(value - dram) == rdram_transfer);
    read_pi_regs(&g_dev.pi, PI_STATUS_REG * 4, &value);
    assert(value == PI_STATUS_INTERRUPT);
}

static int even(int n) { return (n + 1) & ~1; }
static int max0(int n) { return n < 0 ? 0 : n; }
static int expected[1024];

static void small_size(int size)
{
    int actual = size >= 126 ? even(size) : size, x;
    for (x = 0; x < actual; ++x)
        expected[x] = x & 255;
    check("small sizes", 0, 16, size, expected, actual, even(actual), (actual + 7) & ~7);
}

/* "misaligned" uses a 128-byte first block, "cross page" one cut to 64
 * bytes by the end of the RDRAM row. */
static void misaligned(int m, int size, int block, uint32_t page_offset)
{
    int rom_size = size >= block - 2 - m ? even(size) : size;
    int actual = max0(rom_size < block - m ? rom_size - m : rom_size), x;
    for (x = 0; x < actual; ++x)
        expected[x] = (x >= block - 2 * m && x < block - m) ? -1 : (x & 255);
    check(block == 128 ? "misaligned" : "misaligned, cross page", m, page_offset, size,
          expected, actual, even(rom_size), ((actual + m + 7) & ~7) - m);
}

static void end_of_page(int m, int size)
{
    int distance = 8 - m;
    int rom_size = size >= distance ? even(size) : size;
    int actual = max0(rom_size < distance ? rom_size - m : rom_size), x;
    int first_hole = max0(distance - m), second_hole = distance + 128 - m;
    if (actual > second_hole)
        actual += m;
    for (x = 0; x < actual; ++x)
    {
        if ((x >= first_hole && x < distance) || (x >= second_hole && x < second_hole + m))
            expected[x] = -1;
        else
            expected[x] = (x >= second_hole ? x - m : x) & 255;
    }
    check("misaligned, end of page", m, 2048 - 8, size, expected, actual,
          even(rom_size), ((actual + m + 7) & ~7) - m);
}

int main(void)
{
    static const int small[] = {1, 2, 3, 4, 5, 7, 124, 125, 126, 127, 128, 129, 131, 133};
    static const int mis[] = {1, 2, 6, 7, 8, 16, 119, 120, 121, 122, 128, 284};
    static const int cross[] = {1, 2, 6, 7, 8, 16, 50, 51, 52, 53, 66, 284};
    static const int end2[] = {1, 2, 4, 6, 7, 8, 16, 131, 132, 133, 224};
    static const int end4[] = {1, 2, 3, 4, 6, 7, 8, 16, 127, 128, 129, 130, 133, 224};
    static const int end6[] = {1, 2, 4, 6, 7, 8, 16, 123, 124, 125, 126, 224};
    struct pi_controller *pi = &g_dev.pi;
    unsigned i;

    pi->r4300 = &g_dev.r4300;
    pi->ri = &g_dev.ri;
    pi->ri->rdram.dram = ram;
    pi->ri->rdram.dram_size = sizeof(ram);
    for (i = 0; i < ROM_SIZE; ++i)
        ((uint8_t*)rom)[i ^ S8] = (uint8_t)((i - CART_OFFSET) & 255);
    init_cart_rom(&pi->cart_rom, (uint8_t*)rom, sizeof(rom));
    g_rom_size = sizeof(rom);

    for (i = 0; i < sizeof(small) / sizeof(small[0]); ++i)
        small_size(small[i]);
    for (i = 0; i < sizeof(mis) / sizeof(mis[0]); ++i)
        misaligned(6, mis[i], 128, 16);
    for (i = 0; i < sizeof(cross) / sizeof(cross[0]); ++i)
        misaligned(6, cross[i], 64, 2048 - 64);
    for (i = 0; i < sizeof(end2) / sizeof(end2[0]); ++i)
        end_of_page(2, end2[i]);
    for (i = 0; i < sizeof(end4) / sizeof(end4[0]); ++i)
        end_of_page(4, end4[i]);
    for (i = 0; i < sizeof(end6) / sizeof(end6[0]); ++i)
        end_of_page(6, end6[i]);

    /* A long aligned DMA copies everything and lands on the next address. */
    memset(ram, 0xaa, sizeof(ram));
    run_dma(0x10000000, 0x1000, 0x1000);
    for (i = 0; i < 0x1000; ++i)
        assert(ram_byte(0x1000 + i) == (uint8_t)((i - CART_OFFSET) & 255));
    assert(ram_byte(0x2000) == 0xaa);
    assert(pi->regs[PI_CART_ADDR_REG] == 0x10001000 && pi->regs[PI_DRAM_ADDR_REG] == 0x2000);

    /* Source bytes past the end of the ROM leave RDRAM untouched. */
    memset(ram, 0xaa, sizeof(ram));
    run_dma(0x10000000 + ROM_SIZE - 4, 0x1000, 8);
    assert(ram_byte(0x1003) == (uint8_t)((ROM_SIZE - 1 - CART_OFFSET) & 255));
    assert(ram_byte(0x1004) == 0xaa);
    assert(pi->regs[PI_CART_ADDR_REG] == 0x10000000 + ROM_SIZE + 4);

    /* The RDRAM-size detection hook still sees the boot DMA's start address. */
    size_hack_calls = 0;
    run_dma(0x10001000, 0x1000, 16);
    assert(size_hack_calls == 1);
    return 0;
}

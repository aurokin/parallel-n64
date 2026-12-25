/* FlashRAM status, SRAM and DD DMA stay inside their backing arrays, and a
 * banked SRAM's addresses reach its three chips. */
#include "main/device.h"
#include "memory/memory.h"
#include "ri/rdram_detection_hack.h"
#undef NDEBUG
#include <assert.h>
#include <string.h>

struct device g_dev;
int g_rom_size = 0x4000000; /* Cart size must not be used as a DD buffer bound. */
void cp0_update_count(void) {}
void add_interrupt_event(int type, unsigned int delay) { (void)type; (void)delay; }
/* Device time's call; it is off here. */
mclock_t master_clock_now(void) { return 0; }
void schedule_event(int type, mclock_t delay) { (void)type; (void)delay; assert(!"device time is off"); }
void remove_event(int type) { (void)type; }
int has_interrupt_event(int type) { (void)type; return 0; }
void raise_rcp_interrupt(struct r4300_core* cpu, uint32_t intr) { (void)cpu; (void)intr; }
void clear_rcp_interrupt(struct r4300_core* cpu, uint32_t intr) { (void)cpu; (void)intr; }
static unsigned notices;
static uint32_t notified[2];
static size_t notified_size[2];

void invalidate_r4300_cached_code(uint32_t addr, size_t size)
{
    if (notices < 2) {
        notified[notices] = addr;
        notified_size[notices] = size;
    }
    ++notices;
}
void dd_pi_test(void) {}
void dd_update_bm(void* dd) { (void)dd; }
void DebugMessage(int level, const char* fmt, ...) { (void)level; (void)fmt; }
void init_cart_rom(struct cart_rom* r, uint8_t* data, size_t size)
{ (void)r; (void)data; (void)size; }
void init_dd_rom(struct dd_rom* r, uint8_t* data, size_t size)
{ (void)r; (void)data; (void)size; }
void poweron_cart_rom(struct cart_rom* r) { (void)r; }
void poweron_dd_rom(struct dd_rom* r) { (void)r; }

static void expect_aliases(unsigned addr, unsigned bytes)
{
    assert(notices == 2);
    assert(notified[0] == 0x80000000u + addr && notified[1] == 0xa0000000u + addr);
    assert(notified_size[0] == bytes && notified_size[1] == bytes);
}

static uint32_t ram[(0x800000 + 16) / 4];
static void flash_status(struct pi_controller* pi, uint32_t address)
{
    pi->regs[PI_DRAM_ADDR_REG] = address;
    pi->flashram.mode = FLASHRAM_MODE_SILICON_ID;
    pi->flashram.status = UINT64_C(0x0123456789abcdef);
    notices = 0;
    dma_read_flashram(pi);
    uint32_t physical = address & 0x3fffffcu;
    size_t bytes = physical >= 0x800000 ? 0 : (physical == 0x7ffffc ? 4 : 8);
    assert(notices == (bytes ? 2 : 0));
    if (bytes) {
        assert(notified[0] == 0x80000000u + physical && notified[1] == 0xa0000000u + physical);
        assert(notified_size[0] == bytes && notified_size[1] == bytes);
    }
    for (unsigned int i = 0x800000 / 4; i < sizeof(ram) / 4; ++i)
        assert(ram[i] == 0x5a5a5a5a);
}

static void ignore_save(void* user) { (void)user; }

static void sram_dma(struct pi_controller* pi, uint32_t length_reg, uint32_t cart, uint32_t dram, uint32_t length)
{
    pi->regs[PI_STATUS_REG] = 0;
    pi->regs[PI_CART_ADDR_REG] = cart;
    pi->regs[PI_DRAM_ADDR_REG] = dram;
    assert(write_pi_regs(pi, 0x04600000 + 4 * length_reg, length - 1, UINT32_MAX) == 0);
}

/* Dezaemon 3D's 96 KiB: three 32 KiB banks, 256 KiB apart on the bus. */
static void banked_sram(void)
{
    static struct pi_controller pi;
    static struct ri_controller ri;
    static uint8_t chip[SRAM_BANKED_SIZE + 16];
    uint8_t* bytes = (uint8_t*)ram;
    unsigned bank, i;

    pi.r4300 = &g_dev.r4300;
    pi.ri = &ri;
    ri.rdram.dram = ram;
    ri.rdram.dram_size = 0x800000;
    init_sram(&pi.sram, NULL, ignore_save, NULL);
    attach_banked_sram(&pi.sram, chip);
    memset(chip, 0xee, sizeof(chip));

    for (bank = 0; bank < 3; ++bank) {
        memset(bytes + 0x1000, 0x10 + bank, 0x8000);
        sram_dma(&pi, PI_RD_LEN_REG, 0x08000000 + bank * 0x40000, 0x1000, 0x8000);
    }
    for (bank = 0; bank < 3; ++bank)
        for (i = 0; i < 0x8000; ++i)
            assert(chip[bank * 0x8000 + i] == 0x10 + bank);

    for (bank = 0; bank < 3; ++bank) {
        memset(bytes + 0x20000, 0, 0x100);
        sram_dma(&pi, PI_WR_LEN_REG, 0x08000000 + bank * 0x40000 + 0x7f00, 0x20000, 0x100);
        for (i = 0; i < 0x100; ++i)
            assert(bytes[0x20000 + i] == 0x10 + bank);
    }

    /* There is no fourth bank, and nothing between two banks. */
    sram_dma(&pi, PI_RD_LEN_REG, 0x080c0000, 0x1000, 0x8000);
    sram_dma(&pi, PI_RD_LEN_REG, 0x08048000, 0x1000, 0x100);
    assert(chip[0x10000] == 0x12);
    for (i = 0; i < 16; ++i)
        assert(chip[SRAM_BANKED_SIZE + i] == 0xee);
}

/* Homebrew's 128 KiB chip answers in one piece, and nothing answers past it. */
static void large_sram(void)
{
    static struct pi_controller pi;
    static struct ri_controller ri;
    static uint8_t chip[SRAM_LARGE_SIZE + 16];
    uint8_t* bytes = (uint8_t*)ram;
    unsigned i;

    pi.r4300 = &g_dev.r4300;
    pi.ri = &ri;
    ri.rdram.dram = ram;
    ri.rdram.dram_size = 0x800000;
    init_sram(&pi.sram, NULL, ignore_save, NULL);
    attach_large_sram(&pi.sram, chip);
    memset(chip, 0xee, sizeof(chip));

    memset(bytes + 0x1000, 0x21, 0x100);
    sram_dma(&pi, PI_RD_LEN_REG, 0x08000000 + SRAM_LARGE_SIZE - 0x80, 0x1000, 0x100);
    for (i = 0; i < 0x80; ++i)
        assert(chip[SRAM_LARGE_SIZE - 0x80 + i] == 0x21);
    for (i = 0; i < 16; ++i)
        assert(chip[SRAM_LARGE_SIZE + i] == 0xee);

    memset(bytes + 0x1000, 0, 0x100);
    sram_dma(&pi, PI_WR_LEN_REG, 0x08000000 + SRAM_LARGE_SIZE - 0x80, 0x1000, 0x80);
    for (i = 0; i < 0x80; ++i)
        assert(bytes[0x1000 + i] == 0x21);
}

/* The CPU reaches the chip a word at a time, in the DMA's byte order, and a
 * chip known to be SRAM stays one whatever the program does first. */
static void cpu_access(void)
{
    static struct pi_controller pi;
    static struct ri_controller ri;
    static uint8_t chip[SRAM_SIZE + 4];
    uint32_t value;

    pi.r4300 = &g_dev.r4300;
    pi.ri = &ri;
    ri.rdram.dram = ram;
    ri.rdram.dram_size = 0x800000;
    init_sram(&pi.sram, NULL, ignore_save, chip);
    pi.save_chip = SAVE_CHIP_SRAM;
    memset(chip, 0xee, sizeof(chip));

    ram[0x1000 / 4] = 0x12345678;
    sram_dma(&pi, PI_RD_LEN_REG, 0x08000010, 0x1000, 4);
    assert(read_sram(&pi, 0x88000010, &value) == 0 && value == 0x12345678);
    assert(write_sram(&pi, 0xa8000010, 0xaabbccdd, 0x00ff0000) == 0);
    sram_dma(&pi, PI_WR_LEN_REG, 0x08000010, 0x1000, 4);
    assert(ram[0x1000 / 4] == 0x12bb5678);

    /* Nothing answers past the chip. */
    assert(write_sram(&pi, 0xa8008000, 0, UINT32_MAX) == 0);
    assert(chip[SRAM_SIZE] == 0xee && chip[0] == 0xee);
    assert(read_sram(&pi, 0xa8008000, &value) == 0 && value == 0);

    /* A program that knows its chip is FlashRAM may start with a DMA. */
    pi.save_chip = SAVE_CHIP_FLASHRAM;
    pi.use_flashram = 0;
    pi.flashram.mode = FLASHRAM_MODE_STATUS;
    pi.flashram.data = chip;
    sram_dma(&pi, PI_WR_LEN_REG, 0x08000000, 0x1000, 0x80);
    assert(write_flashram_command(&pi, 0x08010000, 0xe1000000, UINT32_MAX) == 0);
    assert(pi.flashram.mode == FLASHRAM_MODE_SILICON_ID);
}

/* Waialae Country Club takes 0x2180 bytes whose sum is the word after them
 * for a save, so a chip of zeros is one. */
static void unused_sram(void)
{
    static uint8_t chip[SRAM_SIZE + 4], save[SRAM_SIZE];
    static const size_t places[] = { 0, 0x2180, SRAM_SIZE - 1 };
    size_t i;

    /* A new save file, and one from a version that left the zeros in it. */
    memset(chip, 0xee, sizeof(chip));
    format_sram(chip);
    for (i = 0; i < SRAM_SIZE; ++i)
        assert(chip[i] == 0);
    assert(blank_unused_sram(chip));
    for (i = 0; i < SRAM_SIZE; ++i)
        assert(chip[i] == 0xff);
    assert(chip[SRAM_SIZE] == 0xee);
    assert(!blank_unused_sram(chip));

    /* One byte is a save. */
    for (i = 0; i < sizeof(places) / sizeof(places[0]); ++i)
    {
        memset(save, 0, sizeof(save));
        save[places[i]] = 1;
        memcpy(chip, save, sizeof(save));
        assert(!blank_unused_sram(chip));
        assert(memcmp(chip, save, sizeof(save)) == 0);
    }
}

int main(void)
{
    struct pi_controller* pi = &g_dev.pi;
    pi->r4300 = &g_dev.r4300;
    pi->ri = &g_dev.ri;
    pi->ri->rdram.dram = ram;
    pi->ri->rdram.dram_size = 0x800000;
    memset(ram, 0x5a, sizeof(ram));
    force_detected_rdram_size_hack();
    expect_aliases(0x318,4);

    /* Both save media wrap on the 26-bit DMA bus. Only the four backed
     * bytes following the wrap can have been decoded by the CPU. */
    {
        uint8_t media[8] = {1,2,3,4,5,6,7,8};
        pi->flashram.mode = FLASHRAM_MODE_READ;
        pi->flashram.data = media;
        pi->sram.data = media;
        pi->regs[PI_WR_LEN_REG] = 7;
        pi->regs[PI_CART_ADDR_REG] = 0x08000000;
        pi->regs[PI_DRAM_ADDR_REG] = 0x03fffffc;
        notices = 0;
        dma_read_flashram(pi);
        expect_aliases(0,4);
        notices = 0;
        dma_read_sram(pi);
        expect_aliases(0,4);
    }
    flash_status(pi, 0);
    assert(ram[0] == 0x01234567 && ram[1] == 0x89abcdef);
    flash_status(pi, 0x7ffffc);
    assert(ram[0x7ffffc / 4] == 0x01234567);
    flash_status(pi, 0x800000);
    flash_status(pi, 0xfffffc);

    const uint32_t addresses[] = {0, 0x7ffffe, 0x800000, 0x900000, 0xfffffe, 0xffffffff};
    for (unsigned int a = 0; a < sizeof(addresses) / sizeof(addresses[0]); ++a)
    {
        pi->ri->dma_work = 0; /* a new field (ri/dma_work.h) */
        memset(ram, 0x5a, sizeof(ram));
        memset(&g_dev.dd, 0x77, sizeof(g_dev.dd));
        pi->regs[PI_CART_ADDR_REG] = 0x05000400;
        pi->regs[PI_DRAM_ADDR_REG] = addresses[a];
        /* A huge requested length must stop at the 256-byte sector buffer. */
        write_pi_regs(pi, PI_RD_LEN_REG * 4, 0xffffff, ~0u);
        pi_end_of_dma_event(pi);
        unsigned int copied = addresses[a] >= 0x800000 ? 0 :
            (addresses[a] == 0x7ffffe ? 2 : sizeof(g_dev.dd.sec_buf));
        for (unsigned int i = 0; i < sizeof(g_dev.dd.sec_buf); ++i)
            assert(g_dev.dd.sec_buf[i ^ S8] == (i < copied ? 0x5a : 0x77));
        /* No DD field adjacent to the buffer may be overwritten. */
        struct dd_controller expected;
        memset(&expected, 0x77, sizeof(expected));
        memcpy(expected.sec_buf, g_dev.dd.sec_buf, sizeof(expected.sec_buf));
        assert(memcmp(&expected, &g_dev.dd, sizeof(expected)) == 0);

        for (int c2 = 0; c2 <= 1; ++c2)
        {
            memset(ram, 0x5a, sizeof(ram));
            memset(&g_dev.dd, 0x77, sizeof(g_dev.dd));
            pi->regs[PI_CART_ADDR_REG] = c2 ? 0x05000000 : 0x05000400;
            notices = 0;
            write_pi_regs(pi, PI_WR_LEN_REG * 4, 0xffffff, ~0u);
            pi_end_of_dma_event(pi);
            unsigned int n = addresses[a] >= 0x800000 ? 0 :
                (addresses[a] == 0x7ffffe ? 2 : (c2 ? 0x400 : 0x100));
            if (n && addresses[a] == 0) expect_aliases(0,n);
            if (n)
                for (unsigned int i = 0; i < n; ++i)
                    assert(((uint8_t*)ram)[(addresses[a] + i) ^ S8] == 0x77);
            /* Check all RDRAM bytes outside the expected span, including guard. */
            for (unsigned int i = 0; i < sizeof(ram); ++i)
                if ((i ^ S8) < addresses[a] || (uint64_t)(i ^ S8) >= (uint64_t)addresses[a] + n)
                    assert(((uint8_t*)ram)[i] == 0x5a);
        }
    }
    /* Cartridge DMA starts on a halfword even when the guest writes bit 0. */
    uint32_t cartridge[] = {0x53656c65, 0x6374206c, 0x616e6775, 0x61676500};
    pi->cart_rom.rom = (uint8_t*)cartridge;
    pi->cart_rom.rom_size = sizeof(cartridge);
    g_rom_size = sizeof(cartridge);
    memset(ram, 0x5a, sizeof(ram));
    write_pi_regs(pi, PI_CART_ADDR_REG * 4, 0x10000001, ~0u);
    uint32_t observed;
    read_pi_regs(pi, PI_CART_ADDR_REG * 4, &observed);
    assert(observed == 0x10000000);
    write_pi_regs(pi, PI_DRAM_ADDR_REG * 4, 0, ~0u);
    notices = 0;
    write_pi_regs(pi, PI_WR_LEN_REG * 4, 1, ~0u);
    expect_aliases(0,4);
    assert(((uint8_t*)ram)[0 ^ S8] == 'S');
    assert(((uint8_t*)ram)[1 ^ S8] == 'e');
    assert(((uint8_t*)ram)[2 ^ S8] == 0x5a);
    banked_sram();
    large_sram();
    unused_sram();
    cpu_access();
    return 0;
}

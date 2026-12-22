/* The FlashRAM chip as libultra's osFlash functions drive it: an erase takes
 * a 16 KiB sector or the whole chip, and a page is programmed from the chip's
 * own buffer, which the DMA filled, by clearing bits. */
#include "main/device.h"
#include "memory/memory.h"
#undef NDEBUG
#include <assert.h>
#include <string.h>

void rdram_guard_before_dma(uint32_t address, uint32_t length) { (void)address; (void)length; }
void rdram_guard_before_dma_read(uint32_t address, uint32_t length) { (void)address; (void)length; }
void invalidate_r4300_cached_code(uint32_t address, size_t size) { (void)address; (void)size; }
void DebugMessage(int level, const char* format, ...) { (void)level; (void)format; }

enum { PAGE = 128, SECTOR = 128 * PAGE, BUFFER = 0x1000 };

static struct pi_controller pi;
static struct ri_controller ri;
static uint32_t ram[0x800000 / 4];
static uint8_t flash[FLASHRAM_SIZE];
static unsigned saves;
static void save(void* user) { (void)user; ++saves; }

static void command(uint32_t value)
{
    assert(write_flashram_command(&pi, 0x08010000, value, UINT32_MAX) == 0);
}

static uint32_t status(void)
{
    uint32_t value = 0;
    assert(read_flashram_status(&pi, 0x08000000, &value) == 0);
    return value;
}

/* osFlashClearStatus, which every erase and program ends with. */
static void clear_status(void) { command(0xd2000000); }

static void load_page(uint8_t value)
{
    memset((uint8_t*)ram + BUFFER, value, PAGE);
    command(0xb4000000);
    pi.regs[PI_DRAM_ADDR_REG] = BUFFER;
    pi.regs[PI_CART_ADDR_REG] = 0x08000000;
    pi.regs[PI_RD_LEN_REG] = PAGE - 1;
    dma_write_flashram(&pi);
}

static void program_page(unsigned page)
{
    command(0xa5000000 | page);
    assert((status() & 0xff) == 0x04);
    clear_status();
}

static int all(unsigned from, unsigned to, uint8_t value)
{
    for (; from < to; ++from)
        if (flash[from] != value)
            return 0;
    return 1;
}

int main(void)
{
    pi.ri = &ri;
    ri.rdram.dram = ram;
    ri.rdram.dram_size = sizeof(ram);
    init_flashram(&pi.flashram, NULL, save, flash);
    poweron_flashram(&pi.flashram);

    /* Any page of a sector names the sector. */
    memset(flash, 0, sizeof(flash));
    command(0x4b000000 | (128 + 5));
    assert(saves == 0);
    command(0x78000000);
    assert((status() & 0xff) == 0x08);
    clear_status();
    assert(all(0, SECTOR, 0) && all(SECTOR, 2 * SECTOR, 0xff) && all(2 * SECTOR, FLASHRAM_SIZE, 0));
    assert(saves == 1);

    /* The erase is spent: another execute without a setup erases nothing. */
    memset(flash, 0, sizeof(flash));
    command(0x78000000);
    clear_status();
    assert(all(0, FLASHRAM_SIZE, 0));

    command(0x3c000000);
    command(0x78000000);
    assert((status() & 0xff) == 0x08);
    clear_status();
    assert(all(0, FLASHRAM_SIZE, 0xff));

    /* The game may reuse its buffer as soon as the DMA is done. */
    load_page(0x5a);
    memset((uint8_t*)ram + BUFFER, 0, PAGE);
    program_page(1023);
    assert(all(0, FLASHRAM_SIZE - PAGE, 0xff) && all(FLASHRAM_SIZE - PAGE, FLASHRAM_SIZE, 0x5a));

    /* Programming only clears bits; setting them again takes an erase. */
    load_page(0x0f);
    program_page(1023);
    assert(all(FLASHRAM_SIZE - PAGE, FLASHRAM_SIZE, 0x5a & 0x0f));

    /* A state load between the DMA and the program command. */
    load_page(0x03);
    memset(pi.flashram.page_buf, 0, PAGE);
    flashram_after_load(&pi);
    program_page(1023);
    assert(all(FLASHRAM_SIZE - PAGE, FLASHRAM_SIZE, 0x5a & 0x03));
    return 0;
}

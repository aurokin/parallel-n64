/* PI_WR_LEN and PI_RD_LEN read back what the PI leaves in them after a DMA,
 * not the length written. The PI_WR_LEN cases restate values from
 * n64_pi_dma_test's hardware dumps (RDRAM offsets 0x780 to 0x7FE in a 2 KiB
 * row, lengths 1 to 383, cartridge ROM, domain 1 defaults). PI_RD_LEN's
 * fixed 0x7F is n64brew's report; no hardware test here checks it. */
#include "main/device.h"
#include "main/device_time.h"
#include "memory/memory.h"
#undef NDEBUG
#include <assert.h>
#include <stdio.h>

struct device g_dev;
int g_rom_size;
void cp0_update_count(void) {}
static unsigned pending;
void add_interrupt_event(int type, unsigned int delay) { (void)type; (void)delay; ++pending; }
mclock_t master_clock_now(void) { return 0; }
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

enum { RAM_SIZE = 0x10000, ROM_SIZE = 0x2000, ROW = 0x4000 };
enum { CART_ROM = 0x10000400, SRAM = 0x08000000 };
static uint32_t ram[RAM_SIZE / 4];
static uint32_t rom[ROM_SIZE / 4];

static uint32_t read_reg(unsigned reg)
{
    uint32_t value;
    read_pi_regs(&g_dev.pi, reg * 4, &value);
    return value;
}

/* Runs one DMA from an idle PI and returns the length register's readback.
 * The value is in place from the request on: ending the DMA leaves it. */
static uint32_t run_dma(unsigned len_reg, uint32_t cart, uint32_t dram, uint32_t size)
{
    struct pi_controller *pi = &g_dev.pi;
    uint32_t value;

    write_pi_regs(pi, PI_STATUS_REG * 4, PI_STATUS_RESET | PI_STATUS_CLR_INTR, ~0u);
    write_pi_regs(pi, PI_CART_ADDR_REG * 4, cart, ~0u);
    write_pi_regs(pi, PI_DRAM_ADDR_REG * 4, dram, ~0u);
    write_pi_regs(pi, len_reg * 4, size - 1, ~0u);
    assert(pending == 1);
    value = read_reg(len_reg);
    --pending;
    pi_end_of_dma_event(pi);
    assert(read_reg(len_reg) == value);
    return value;
}

struct wr_case { uint32_t row_offset, size, expected; };

/* (RDRAM offset in its row, length) -> PI_WR_LEN, from the hardware dumps. */
static const struct wr_case hardware_wr_len[] = {
    /* Aligned: always 0x7F, short or long. */
    {0x780, 1, 0x7F}, {0x780, 383, 0x7F},
    /* Misaligned, up to 8 bytes: 0x7F minus the misalignment, odd lengths
     * included; 9 bytes or more: 0x7F. */
    {0x782, 1, 0x7D}, {0x782, 7, 0x7D}, {0x782, 8, 0x7D}, {0x782, 9, 0x7F},
    {0x784, 3, 0x7B}, {0x784, 8, 0x7B}, {0x784, 9, 0x7F},
    {0x786, 8, 0x79}, {0x786, 9, 0x7F}, {0x786, 122, 0x7F}, {0x786, 383, 0x7F},
    /* Near the row end: a short transfer that crosses the row reads 0x7F. */
    {0x7F2, 8, 0x7D}, {0x7F2, 9, 0x7F},
    {0x7FA, 6, 0x7D}, {0x7FA, 7, 0x7F},
    {0x7FC, 4, 0x7B}, {0x7FC, 5, 0x7F},
    {0x7FE, 2, 0x79}, {0x7FE, 3, 0x7F},
};

static void wr_len_matches_hardware(void)
{
    unsigned i;
    for (i = 0; i < sizeof(hardware_wr_len) / sizeof(hardware_wr_len[0]); ++i)
    {
        const struct wr_case *c = &hardware_wr_len[i];
        const uint32_t got = run_dma(PI_WR_LEN_REG, CART_ROM, ROW + c->row_offset, c->size);
        if (got != c->expected)
        {
            fprintf(stderr, "PI_WR_LEN after %u bytes at row offset 0x%x: 0x%x, expected 0x%x\n",
                    c->size, c->row_offset, got, c->expected);
            assert(0);
        }
    }
}

/* The readback belongs to the PI's DMA engine, not to the cartridge path:
 * a save-memory DMA reads back the same way. (The dumps cover cartridge ROM
 * only; this is the same rule applied to domain 2.) */
static void other_devices_read_back_alike(void)
{
    assert(run_dma(PI_WR_LEN_REG, SRAM, ROW + 0x782, 4) == 0x7D);
    assert(run_dma(PI_WR_LEN_REG, SRAM, ROW + 0x780, 0x8000) == 0x7F);
}

static void rd_len_reads_0x7f(void)
{
    assert(run_dma(PI_RD_LEN_REG, SRAM, ROW + 0x780, 0x8000) == 0x7F);
    assert(run_dma(PI_RD_LEN_REG, SRAM, ROW + 0x782, 1) == 0x7F);
    assert(run_dma(PI_RD_LEN_REG, SRAM, ROW + 0x786, 8) == 0x7F);
}

/* A request the PI drops (here, during a CPU write to the bus) sets the error
 * bit and keeps the written length; the core does not know what hardware
 * leaves there. An earlier error survives a DMA that runs. */
static void dropped_request_keeps_written_length(void)
{
    struct pi_controller *pi = &g_dev.pi;

    write_pi_regs(pi, PI_STATUS_REG * 4, PI_STATUS_RESET | PI_STATUS_CLR_INTR, ~0u);
    write_pi_regs(pi, PI_CART_ADDR_REG * 4, CART_ROM, ~0u);
    write_pi_regs(pi, PI_DRAM_ADDR_REG * 4, ROW + 0x782, ~0u);
    pi->regs[PI_STATUS_REG] = PI_STATUS_IO_BUSY;
    pending = 1;
    write_pi_regs(pi, PI_WR_LEN_REG * 4, 3, ~0u);
    assert(read_reg(PI_WR_LEN_REG) == 3);
    assert(pi->regs[PI_STATUS_REG] & PI_STATUS_ERROR);

    /* The CPU write ends; the next request runs. */
    pi->regs[PI_STATUS_REG] &= ~PI_STATUS_IO_BUSY;
    pending = 0;
    write_pi_regs(pi, PI_WR_LEN_REG * 4, 3, ~0u);
    assert(pending == 1);
    assert(read_reg(PI_WR_LEN_REG) == 0x7D);
    assert(pi->regs[PI_STATUS_REG] & PI_STATUS_ERROR);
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
    init_cart_rom(&pi->cart_rom, (uint8_t*)rom, sizeof(rom));
    g_rom_size = sizeof(rom);

    wr_len_matches_hardware();
    other_devices_read_back_alike();
    rd_len_reads_0x7f();
    dropped_request_keeps_written_length();
    return 0;
}

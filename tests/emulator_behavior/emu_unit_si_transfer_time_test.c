/* With device time SI transfers take the time a console takes and deliver
 * when they finish.
 *
 * A DMA to the PIF is busy for 4065 RCP cycles and a CPU store to PIF RAM
 * for 2158; both raise the SI interrupt at the end. A DMA from the PIF
 * samples the controllers at the request, takes as long as the joybus frame
 * in PIF RAM takes the PIF to run, and RDRAM receives the 64 bytes only at
 * the end.
 *
 * The frames and the console figures are n64-systembench's "SI DMA W RAM",
 * "SI IO W" and twelve "JOY" rows (measured with one controller, in port 1).
 * Durations are checked in RCP cycles, through the master clock's conversion. */
#include "main/device.h"
#include "main/device_time.h"
#include "main/main.h"
#include "main/rom.h"
#include "memory/memory.h"
#include "plugin/plugin.h"
#include "ri/rdram_guard.h"
#undef NDEBUG
#include <assert.h>
#include <string.h>

struct device g_dev;
CONTROL Controls[4];
input_plugin_functions input;
save_memory_data saved_memory;
m64p_rom_settings ROM_SETTINGS;
int g_delay_si;

static unsigned pending, polls;
static mclock_t event_delay, now;
mclock_t master_clock_now(void) { return now; }
void cp0_update_count(void) {}
void add_interrupt_event(int type, unsigned int delay) { assert(type == SI_INT); ++pending; event_delay = mclock_from_count(delay); }
void schedule_event(int type, mclock_t delay) { assert(type == SI_INT); ++pending; event_delay = delay; }
void raise_rcp_interrupt(struct r4300_core* cpu, uint32_t intr) { cpu->mi.regs[MI_INTR_REG] |= intr; }
void signal_rcp_interrupt(struct r4300_core* cpu, uint32_t intr) { cpu->mi.regs[MI_INTR_REG] |= intr; }
void clear_rcp_interrupt(struct r4300_core* cpu, uint32_t intr) { cpu->mi.regs[MI_INTR_REG] &= ~intr; }
void invalidate_r4300_cached_code(uint32_t addr, size_t size) { (void)addr; (void)size; }
void main_check_inputs(void) { ++polls; }
void DebugMessage(int level, const char* fmt, ...) { (void)level; (void)fmt; }

/* One controller, in port 1; nothing in the cartridge but where a test says. */
static int eeprom_answers;
void process_controller_command(struct game_controller* cont, uint8_t* cmd)
{
    if (cont != &g_dev.si.pif.controllers[0])
        cmd[1] |= 0x80;
    else if (cmd[2] == PIF_CMD_CONTROLLER_READ)
        memcpy(cmd + 3, "\x12\x34\x56\x78", 4);
}
static void no_command(int channel, unsigned char* cmd) { (void)channel; (void)cmd; }
void init_game_controller(struct game_controller *cont, void *cont_user_data,
      int (*cont_is_connected)(void*, enum pak_type*), uint32_t (*cont_get_input)(void*),
      void* mpk_user_data, void (*mpk_save)(void*), uint8_t* mpk_data,
      void* rpk_user_data, void (*rpk_rumble)(void*, enum rumble_action))
{ (void)cont; (void)cont_user_data; (void)cont_is_connected; (void)cont_get_input; (void)mpk_user_data;
  (void)mpk_save; (void)mpk_data; (void)rpk_user_data; (void)rpk_rumble; }
void poweron_game_controller(struct game_controller* cont) { (void)cont; }
int egcvip_is_connected(void* opaque, enum pak_type* pak) { (void)opaque; (void)pak; return 0; }
uint32_t egcvip_get_input(void* opaque) { (void)opaque; return 0; }
void rvip_rumble(void* opaque, enum rumble_action action) { (void)opaque; (void)action; }
void init_eeprom(struct eeprom* eeprom, void* user_data, void (*save)(void*), uint8_t* data, size_t size, uint16_t id)
{ (void)eeprom; (void)user_data; (void)save; (void)data; (void)size; (void)id; }
void eeprom_status_command(struct eeprom* eeprom, uint8_t* cmd) { (void)eeprom; if (!eeprom_answers) cmd[1] |= 0x80; }
void eeprom_read_command(struct eeprom* eeprom, uint8_t* cmd) { (void)eeprom; cmd[1] |= 0x80; }
void eeprom_write_command(struct eeprom* eeprom, uint8_t* cmd) { (void)eeprom; cmd[1] |= 0x80; }
void init_af_rtc(struct af_rtc* rtc, void* user_data, const struct tm* (*get_time)(void*))
{ (void)rtc; (void)user_data; (void)get_time; }
void af_rtc_status_command(struct af_rtc* rtc, uint8_t* cmd) { (void)rtc; (void)cmd; }
void af_rtc_read_command(struct af_rtc* rtc, uint8_t* cmd) { (void)rtc; (void)cmd; }
void af_rtc_write_command(struct af_rtc* rtc, uint8_t* cmd) { (void)rtc; (void)cmd; }
void init_cic_using_ipl3(struct cic* cic, const void* ipl3) { (void)cic; (void)ipl3; }
void n64_cic_nus_6105(int8_t chl[], int8_t rsp[], int len) { (void)chl; (void)rsp; (void)len; }

enum { SI_BASE = 0x04800000, PIF_RAM_BASE = 0x1FC007C0, OUT = 0x100, IN = 0x200 };
enum { DMA_BUSY = 1, IO_BUSY = 2, DMA_ERROR = 8, INTERRUPT = 0x1000 };
static uint32_t ram[0x400 / 4];

static uint8_t *ram_byte(uint32_t address) { return (uint8_t*)ram + (address ^ S8); }
static void mark_input_buffer(void)
{
    unsigned i;
    for (i = 0; i < 64; ++i)
        *ram_byte(IN + i) = 0xA5;
}
static uint32_t status(void)
{
    uint32_t value;
    read_si_regs(&g_dev.si, SI_BASE + SI_STATUS_REG * 4, &value);
    return value;
}
static void write_reg(unsigned reg, uint32_t value) { write_si_regs(&g_dev.si, SI_BASE + reg * 4, value, ~0u); }
static void finish(void)
{
    assert(pending == 1);
    --pending;
    now += event_delay;
    si_end_of_dma_event(&g_dev.si);
}

/* Sends a frame of eight big-endian doublewords to the PIF and reads it back
 * `wait` after the write has finished; returns the time the read was busy
 * for. */
static mclock_t run_frame_after(const uint64_t frame[8], mclock_t wait)
{
    const unsigned polls_before = polls;
    mclock_t read_time;
    unsigned i;

    for (i = 0; i < 64; ++i)
        *ram_byte(OUT + i) = (uint8_t)(frame[i / 8] >> (56 - 8 * (i % 8)));
    write_reg(SI_DRAM_ADDR_REG, OUT);
    write_reg(SI_PIF_ADDR_WR64B_REG, PIF_RAM_BASE);
    assert(status() == DMA_BUSY && event_delay == mclock_from_rcp(4065));
    assert(polls == polls_before);
    finish();
    assert(status() == INTERRUPT);
    write_reg(SI_STATUS_REG, 0);
    assert(status() == 0);

    now += wait;

    /* The controllers are sampled at the request; RDRAM waits for the end. */
    mark_input_buffer();
    write_reg(SI_DRAM_ADDR_REG, IN);
    write_reg(SI_PIF_ADDR_RD64B_REG, PIF_RAM_BASE);
    assert(status() == DMA_BUSY && polls == polls_before + 1);
    for (i = 0; i < 64; ++i)
        assert(*ram_byte(IN + i) == 0xA5);
    read_time = event_delay;
    finish();
    assert(status() == INTERRUPT && polls == polls_before + 1);
    for (i = 0; i < 64; ++i)
        assert(*ram_byte(IN + i) == g_dev.si.pif.ram[i]);
    write_reg(SI_STATUS_REG, 0);
    return read_time;
}
static mclock_t run_frame(const uint64_t frame[8]) { return run_frame_after(frame, 0); }

/* RDP work in flight: it writes the frame a DMA sends, and reads what the
 * read's delivery overwrites. */
static unsigned drains;
static int rdp_reads_old;
static void rdp_finishes(void)
{
    unsigned i;
    ++drains;
    for (i = 0; i < 64; ++i)
        *ram_byte(OUT + i) = 0;
    *ram_byte(OUT + 1) = 0xFE;
    *ram_byte(OUT + 63) = 1;
    rdp_reads_old = *ram_byte(IN) == 0xA5;
}
static int rdp_not_reached(uint64_t timeline) { (void)timeline; return 0; }
static void rdp_wait(uint64_t timeline) { (void)timeline; rdp_finishes(); }
static const struct rdram_guard_renderer rdp = { rdp_finishes, rdp_not_reached, rdp_wait };

/* Both transfers order their RDRAM access against it, where it happens: the
 * write at the request, the read when it delivers. */
static void check_rdram_order(void)
{
    rdram_guard_set_renderer(&rdp);
    rdram_guard_set_enabled(1);

    memset(ram + OUT / 4, 0xFF, 64);
    rdram_guard_mark_output(OUT, 64);
    write_reg(SI_DRAM_ADDR_REG, OUT);
    write_reg(SI_PIF_ADDR_WR64B_REG, PIF_RAM_BASE);
    assert(drains == 1 && !rdram_guard_pending());
    assert(g_dev.si.pif.ram[0] == 0 && g_dev.si.pif.ram[1] == 0xFE && g_dev.si.pif.ram[2] == 0);
    finish();
    write_reg(SI_STATUS_REG, 0);

    mark_input_buffer();
    rdp_reads_old = 0;
    rdram_guard_mark(IN, 64);
    write_reg(SI_DRAM_ADDR_REG, IN);
    write_reg(SI_PIF_ADDR_RD64B_REG, PIF_RAM_BASE);
    assert(drains == 1 && rdram_guard_pending());
    finish();
    assert(drains == 2 && rdp_reads_old && !rdram_guard_pending());
    assert(*ram_byte(IN) == g_dev.si.pif.ram[0]);
    write_reg(SI_STATUS_REG, 0);

    rdram_guard_set_enabled(0);
    rdram_guard_set_renderer(NULL);
}

/* A state made at N64 speed with a transfer in flight, loaded at full speed:
 * the registers, the pending read and the SI event come back, device time does
 * not. The transfer still ends. */
static void check_full_speed_load(void)
{
    struct si_controller* si = &g_dev.si;
    unsigned i;

    /* A read: its 64 bytes reach RDRAM with the interrupt. */
    poweron_si(si);
    si->r4300->mi.regs[MI_INTR_REG] = 0;
    si->device_time = 1;
    for (i = 0; i < 63; ++i)
        si->pif.ram[i] = (uint8_t)(i + 1);
    mark_input_buffer();
    write_reg(SI_DRAM_ADDR_REG, IN);
    write_reg(SI_PIF_ADDR_RD64B_REG, PIF_RAM_BASE);
    si->device_time = 0;
    assert(si->read_pending && *ram_byte(IN) == 0xA5);
    finish();
    for (i = 0; i < 63; ++i)
        assert(*ram_byte(IN + i) == si->pif.ram[i] && *ram_byte(IN + i) != 0xA5);
    assert(!si->read_pending && status() == INTERRUPT && (si->r4300->mi.regs[MI_INTR_REG] & MI_INTR_SI));

    /* A CPU store to PIF RAM: neither busy bit stays. */
    poweron_si(si);
    si->r4300->mi.regs[MI_INTR_REG] = 0;
    si->device_time = 1;
    write_pif_ram(si, PIF_RAM_BASE + 0x3c, 0x00000008, ~0u);
    assert(status() == (DMA_BUSY | IO_BUSY));
    si->device_time = 0;
    finish();
    assert(status() == INTERRUPT);
    write_reg(SI_STATUS_REG, 0);
    assert(status() == 0);

    /* A reset takes the transfer with the event queue. */
    si->device_time = 1;
    write_reg(SI_PIF_ADDR_RD64B_REG, PIF_RAM_BASE);
    si->device_time = 0;
    pending = 0;
    si_drop_transfer(si);
    assert(!si->read_pending && status() == 0);
}

int main(void)
{
    static const struct { const char *name; uint64_t frame[8]; unsigned console_rcp_cycles; } rows[] = {
        { "Empty 0B",  { 0xfe00000000000000, 0, 0, 0, 0, 0, 0, 1 }, 15030 },
        { "Empty 1B",  { 0x00fe000000000000, 0, 0, 0, 0, 0, 0, 1 }, 16424 },
        { "Empty 4B",  { 0x00000000fe000000, 0, 0, 0, 0, 0, 0, 1 }, 20644 },
        { "Empty 8B",  { 0, 0xfe00000000000000, 0, 0, 0, 0, 0, 1 }, 21163 },
        { "Empty 32B", { 0, 0, 0, 0, 0xfe00000000000000, 0, 0, 1 }, 21163 },
        { "Empty 56B", { 0, 0, 0, 0, 0, 0, 0, 0xfe00000000000001 }, 21170 },
        { "Empty 63B", { 0, 0, 0, 0, 0, 0, 0, 0x000000000000fe01 }, 21178 },
        { "1J", { 0xff010401ffffffff, 0xfe00000000000000, 0, 0, 0, 0, 0, 1 }, 37987 },
        { "2J", { 0xff010401ffffffff, 0xff010401ffffffff, 0xfe00000000000000, 0, 0, 0, 0, 1 }, 57972 },
        { "3J", { 0xff010401ffffffff, 0xff010401ffffffff, 0xff010401ffffffff,
                  0xfe00000000000000, 0, 0, 0, 1 }, 77924 },
        { "4J", { 0xff010401ffffffff, 0xff010401ffffffff, 0xff010401ffffffff, 0xff010401ffffffff,
                  0xfe00000000000000, 0, 0, 1 }, 97890 },
        { "Accessory", { 0xff010300ffffffff, 0xfe00000000000000, 0, 0, 0, 0, 0, 1 }, 36834 },
    };
    static const uint64_t four_pads[8] = { 0xff010401ffffffff, 0xff010401ffffffff, 0xff010401ffffffff,
        0xff010401ffffffff, 0xfe00000000000000, 0, 0, 1 };
    struct si_controller *si = &g_dev.si;
    unsigned i;

    si->r4300 = &g_dev.r4300;
    si->ri = &g_dev.ri;
    si->device_time = 1;
    si->ri->rdram.dram = ram;
    si->ri->rdram.dram_size = sizeof(ram);
    input.controllerCommand = no_command;
    input.readController = no_command;

    /* Every console row within 0.1%. */
    for (i = 0; i < sizeof(rows) / sizeof(rows[0]); ++i)
    {
        const double console = (double)mclock_from_rcp(rows[i].console_rcp_cycles);
        const mclock_t busy = run_frame(rows[i].frame);
        assert(busy >= console * 0.999 && busy <= console * 1.001);
    }

    /* The PIF parses a frame from the end of the write, and a read finds that
     * much of it done. An EEPROM's status, as libultra asks for it: the PIF's
     * program run on this frame takes 277.5 us to parse it and 368.3 us to
     * run and send it, 23.0 thousand cycles. */
    {
        static const uint64_t eeprom_status[8] = { 0x00000000ff010300, 0xfffffffffe000000, 0, 0, 0, 0, 0, 1 };
        mclock_t at_once, later, done;
        eeprom_answers = 1;
        at_once = run_frame(eeprom_status);
        later = run_frame_after(eeprom_status, mclock_from_rcp(1200));
        done = run_frame_after(eeprom_status, mclock_from_rcp(50000));
        eeprom_answers = 0;
        assert(at_once > mclock_from_rcp(40363) * 0.99 && at_once < mclock_from_rcp(40363) * 1.01);
        assert(later == at_once - mclock_from_rcp(1200));
        assert(done > mclock_from_rcp(23019) * 0.98 && done < mclock_from_rcp(23019) * 1.02);
    }

    /* A Controller Pak read as libultra sends it. Its frame is 40 bytes with a
     * last one it never sets, so the 0xFE behind can stand where a command has
     * its receive length. That command would reach past PIF RAM: the PIF drops
     * it and sends nothing, and only its parse (72 to 80 instruction words of
     * 64 cycles) adds to the time of the pak read. */
    {
        static const uint64_t pak_read[8] = { 0xff032102019dffff, ~0ull, ~0ull, ~0ull, 0xfffffffffffffffe, 0, 0, 1 };
        static const uint64_t with_garbage[8] = { 0xff032102019dffff, ~0ull, ~0ull, ~0ull, 0xffffffffffffff21,
            0xfe00000000000000, 0, 1 };
        const mclock_t read = run_frame(pak_read), garbage = run_frame(with_garbage);
        assert(garbage >= read + mclock_from_rcp(72 * 64) && garbage <= read + mclock_from_rcp(80 * 64));
    }

    /* The four-controller read answered port 1 and no other. */
    run_frame(four_pads);
    assert(*ram_byte(IN + 2) == 0x04 && *ram_byte(IN + 4) == 0x12 && *ram_byte(IN + 7) == 0x78);
    assert(*ram_byte(IN + 10) == 0x84 && *ram_byte(IN + 18) == 0x84 && *ram_byte(IN + 26) == 0x84);

    /* A DMA requested during a DMA is dropped and leaves the error bit,
     * which a status write does not clear: one completion, the first's. */
    write_reg(SI_DRAM_ADDR_REG, OUT);
    write_reg(SI_PIF_ADDR_WR64B_REG, PIF_RAM_BASE);
    mark_input_buffer();
    write_reg(SI_PIF_ADDR_RD64B_REG, PIF_RAM_BASE);
    write_reg(SI_PIF_ADDR_WR64B_REG, PIF_RAM_BASE);
    assert(pending == 1 && status() == (DMA_BUSY | DMA_ERROR));
    finish();
    assert(*ram_byte(IN) == 0xA5 && status() == (DMA_ERROR | INTERRUPT));
    write_reg(SI_STATUS_REG, 0);
    assert(status() == DMA_ERROR);
    poweron_si(si);
    assert(status() == 0);

    /* A CPU store to PIF RAM: both busy bits, then the interrupt. A second
     * store during it reaches PIF RAM and adds no time. */
    write_pif_ram(si, PIF_RAM_BASE + 0x3c, 0x00000008, ~0u);
    assert(status() == (DMA_BUSY | IO_BUSY) && pending == 1 && event_delay == mclock_from_rcp(2158));
    write_pif_ram(si, PIF_RAM_BASE, 0x11223344, ~0u);
    assert(pending == 1 && memcmp(si->pif.ram, "\x11\x22\x33\x44", 4) == 0);
    write_pif_ram(si, PIF_RAM_BASE, 0x0000ab00, 0x0000ff00);
    assert(memcmp(si->pif.ram, "\x11\x22\xab\x44", 4) == 0);
    finish();
    assert(status() == INTERRUPT && si->pif.ram[0x3f] == 0);

    check_rdram_order();

    /* The RDRAM address register holds 24 bits. */
    write_reg(SI_DRAM_ADDR_REG, 0xff123456);
    assert(si->regs[SI_DRAM_ADDR_REG] == 0x00123456);

    /* Without device time a read keeps the main line's behaviour (RDRAM and
     * the interrupt at the request), so the switch isolates this device. */
    poweron_si(si);
    si->r4300->mi.regs[MI_INTR_REG] = 0;
    si->device_time = 0;
    mark_input_buffer();
    write_reg(SI_DRAM_ADDR_REG, IN);
    write_reg(SI_PIF_ADDR_RD64B_REG, PIF_RAM_BASE);
    assert(pending == 0 && *ram_byte(IN) != 0xA5 && (si->r4300->mi.regs[MI_INTR_REG] & MI_INTR_SI));

    /* There the frontend is polled once for each frame it was given, before the
     * first read: a pak check's further reads do not poll. */
    {
        const unsigned before = polls;
        write_reg(SI_PIF_ADDR_RD64B_REG, PIF_RAM_BASE);
        assert(polls == before);
        g_dev.vi.poll_due = 1;
        write_reg(SI_PIF_ADDR_RD64B_REG, PIF_RAM_BASE);
        write_reg(SI_PIF_ADDR_RD64B_REG, PIF_RAM_BASE);
        assert(polls == before + 1);
    }

    check_full_speed_load();
    return 0;
}

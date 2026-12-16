/* With device time the AI runs at the DAC's rate and interrupts when a DMA
 * starts.
 *
 * A buffer of N stereo samples lasts N x (DACRATE + 1) video clock cycles.
 * The interrupt comes at the length write that finds the AI idle and when a
 * waiting buffer takes over, never when the last one runs out. Expected
 * times are machine times computed from video clock cycles. */
#include "ai/ai_controller.h"
#include "main/device_time.h"
#include "ri/ri_controller.h"
#include "vi/vi_controller.h"
#include "r4300/interrupt.h"
#include "r4300/r4300_core.h"
#undef NDEBUG
#include <assert.h>
#include <string.h>

enum { CLOCK = 48681812, DACRATE = 1101, PERIOD = DACRATE + 1 };
enum { BUSY = 0x40000000, FULL = 0x80000000u, ONES = 0x01100000, ENABLED = 0x02000000 };

static uint32_t cp0_regs[CP0_REGS_COUNT];
static unsigned int event_count, events, interrupts;
static mclock_t now, event_time;
void cp0_update_count(void) {}
uint32_t* r4300_cp0_regs(void) { return cp0_regs; }
mclock_t master_clock_now(void) { return now; }
/* As the queue does: a time already passed is due now. */
void schedule_event_at(int type, mclock_t time) { assert(type == AI_INT); event_time = time > now ? time : now; ++events; }
int scheduled_event_time(int type, mclock_t* time) { assert(type == AI_INT); *time = event_time; return 1; }
/* The main line's calls, in Count. */
unsigned int get_event(int type) { (void)type; return event_count; }
void add_interrupt_event(int type, unsigned int delay)
{ (void)type; event_count = cp0_regs[CP0_COUNT_REG] + delay; ++events; }
void raise_rcp_interrupt(struct r4300_core* cpu, uint32_t intr) { (void)cpu; assert(intr == MI_INTR_AI); ++interrupts; }
void signal_rcp_interrupt(struct r4300_core* cpu, uint32_t intr) { (void)cpu; assert(intr == MI_INTR_AI); ++interrupts; }
void clear_rcp_interrupt(struct r4300_core* cpu, uint32_t intr) { (void)cpu; (void)intr; }

static uint32_t ram[0x10000 / 4];
static struct ai_controller ai;
static struct ri_controller ri;
static struct vi_controller vi;
static void format(void* opaque, unsigned int frequency, unsigned int bits) { (void)opaque; (void)frequency; (void)bits; }
static void push(void* opaque, const void* data, size_t size) { (void)opaque; (void)data; (void)size; }

static void write_reg(unsigned reg, uint32_t value) { write_ai_regs(&ai, reg * 4, value, ~0u); }
static uint32_t read_reg(unsigned reg)
{
    uint32_t value;
    read_ai_regs(&ai, reg * 4, &value);
    return value;
}
static void queue(uint32_t address, uint32_t length)
{
    write_reg(AI_DRAM_ADDR_REG, address);
    write_reg(AI_LEN_REG, length);
}
/* The machine time `samples` sample periods after `from`. */
static mclock_t after(mclock_t from, uint64_t samples)
{
    return from + (mclock_t)(samples * PERIOD * (uint64_t)MCLOCK_HZ / CLOCK);
}
/* Delivers the pending AI event `late` master units (Count ticks on the main
 * line) after it was due. */
static void finish(unsigned late)
{
    now = event_time + late;
    cp0_regs[CP0_COUNT_REG] = event_count + late;
    ai_end_of_dma_event(&ai);
}
static void power_on(unsigned device_time)
{
    memset(&ai, 0, sizeof(ai));
    memset(cp0_regs, 0, sizeof(cp0_regs));
    events = interrupts = 0;
    ri.rdram.dram = ram;
    ri.rdram.dram_size = sizeof(ram);
    vi.clock = CLOCK;
    vi.delay = 811125;
    vi.expected_refresh_rate = 60;
    init_ai(&ai, NULL, format, push, NULL, &ri, &vi, 0);
    poweron_ai(&ai);
    ai.device_time = device_time;
    write_reg(AI_DACRATE_REG, DACRATE);
    cp0_regs[CP0_COUNT_REG] = 5000;
    now = mclock_from_count(5000);
}

int main(void)
{
    power_on(1);

    /* A length write to the idle AI starts the DMA and raises the interrupt.
     * The write-only registers read as the length left. */
    assert(read_reg(AI_STATUS_REG) == ONES);
    queue(0x100, 0x400);
    assert(interrupts == 1 && events == 1 && event_time == after(mclock_from_count(5000), 0x100));
    assert(read_reg(AI_STATUS_REG) == (BUSY | ONES));
    assert(read_reg(AI_LEN_REG) == 0x400 && read_reg(AI_DRAM_ADDR_REG) == 0x400);

    /* A second buffer waits: full, repeated in bit 0, and no interrupt. A
     * third is dropped. AI_CONTROL's enable shows in bit 25. */
    queue(0x800, 0x1000);
    queue(0xc000, 0x2000);
    write_reg(AI_CONTROL_REG, 1);
    assert(interrupts == 1 && events == 1);
    assert(read_reg(AI_STATUS_REG) == (FULL | BUSY | ONES | ENABLED | 1));

    /* When the first ends the second takes over and raises the interrupt.
     * It is timed from the first one's end, with the fraction of a master
     * unit carried, however late the event was handled. */
    finish(37);
    assert(interrupts == 2 && events == 2 && event_time == after(mclock_from_count(5000), 0x100 + 0x400));
    assert(ai.fifo[0].address == 0x800 && read_reg(AI_STATUS_REG) == (BUSY | ONES | ENABLED));

    /* The last buffer runs out without an interrupt. */
    finish(0);
    assert(interrupts == 2 && events == 2 && read_reg(AI_STATUS_REG) == (ONES | ENABLED));

    /* A buffer that ends on an 8 KiB boundary pushes the next one 8 KiB on:
     * the address counter's carry arrives a sample late. One that ends
     * elsewhere does not. */
    queue(0x1c00, 0x400);
    queue(0x4000, 0x100);
    finish(0);
    assert(ai.fifo[0].address == 0x6000);
    queue(0x4000, 0x100);
    finish(0);
    assert(ai.fifo[0].address == 0x4000);
    finish(0);

    /* The length register holds 18 bits of whole stereo sample pairs. */
    write_reg(AI_LEN_REG, 0xffffffff);
    assert(ai.regs[AI_LEN_REG] == 0x3fff8 && ai.fifo[0].length == 0x3fff8);
    finish(0);

    /* A zero-length DMA raises its interrupt and ends a sample later. */
    interrupts = 0;
    queue(0x100, 0);
    assert(interrupts == 1 && event_time == after(now, 1));
    assert(read_reg(AI_STATUS_REG) & BUSY);
    finish(0);
    assert(interrupts == 1 && !(read_reg(AI_STATUS_REG) & BUSY));

    /* Without device time the interrupt stays at the end of each buffer, so
     * the switch isolates this device. */
    power_on(0);
    queue(0x100, 0x400);
    assert(interrupts == 0 && events == 1);
    finish(0);
    assert(interrupts == 1);
    return 0;
}

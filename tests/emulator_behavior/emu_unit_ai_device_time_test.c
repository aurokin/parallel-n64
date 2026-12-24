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
static uint32_t pushed_at, pushed_bytes, pushed_first, idle_bytes, order, order_of_idle;
static void push(void* opaque, const void* data, size_t size)
{
    (void)opaque;
    ++order;
    if (!data)
    {
        idle_bytes += (uint32_t)size;
        order_of_idle = order;
        return;
    }
    pushed_at = (uint32_t)((const unsigned char*)data - (const unsigned char*)ram);
    pushed_bytes += (uint32_t)size;
    memcpy(&pushed_first, data, 4);
}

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
    if (ai.device_time)
        now = event_time + late;
    else
    {
        cp0_regs[CP0_COUNT_REG] = event_count + late;
        now = mclock_from_count(event_count + late);
    }
    ai_end_of_dma_event(&ai);
}
/* Machine time passes, on the clock and in Count. */
static void advance(mclock_t time)
{
    now += time;
    cp0_regs[CP0_COUNT_REG] = 5000 + (uint32_t)((now - mclock_from_count(5000)) / MCLOCK_PER_COUNT);
}
enum { vi_second = 811125 * 60 };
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

/* A producer that does what libultra's osAiSetNextBuffer does: a buffer that
 * follows one ending on an 8 KiB boundary is programmed 8 KiB too low. The
 * samples it meant must play, across an idle AI and a zero-length buffer. */
static void check_carry(unsigned device_time)
{
    static const uint32_t meant[] = { 0x1000, 0x6000, 0x5000, 0xa000, 0x9000 };
    int low = 0;
    power_on(device_time);
    for (unsigned i = 0; i < 5; ++i)
    {
        queue(meant[i] - (low ? 0x2000 : 0), 0x1000);
        low = ((meant[i] + 0x1000) & 0x1fff) == 0;
        if (i == 2)
        {
            /* Nothing was sampled, so the carry still waits. */
            finish(0);
            assert(pushed_at == meant[i]);
            queue(0x40, 0);
            assert(ai.fifo[0].address == 0x40);
        }
        finish(0);
        assert(pushed_at == meant[i]);
    }
    /* Back to back, the waiting buffer gets it when it takes over. */
    power_on(device_time);
    queue(0x1c00, 0x400);
    queue(0x2000, 0x100);
    finish(0);
    assert(ai.fifo[0].address == 0x4000);
    finish(0);
    assert(pushed_at == 0x4000 && !ai.carry);
    /* A title with a fixed address plays from it whatever it programmed. */
    power_on(device_time);
    ai.fixed_audio_pos = !device_time;
    queue(0x1c00, 0x400);
    queue(device_time ? 0x2000 : 0x5000, 0x400);
    finish(0);
    assert(ai.fifo[0].address == (device_time ? 0x4000 : 0x1c00));
    finish(0);
}

/* At a frame end the backend gets what has played, no more and once. A game
 * may then write new samples over the part the DAC has passed. */
static void check_frame_ends(unsigned device_time)
{
    enum { LENGTH = 0x4000, PARTS = 8 };
    mclock_t start, whole;

    power_on(device_time);
    ai_hand_over_played(&ai);          /* idle: nothing */
    memset(ram, 0x11, sizeof(ram));
    queue(0, LENGTH);
    start = now;
    whole = device_time ? event_time - now : (mclock_t)(event_count - cp0_regs[CP0_COUNT_REG]);
    pushed_bytes = 0;
    for (unsigned i = 1; i < PARTS; ++i)
    {
        if (device_time)
            now = start + whole * i / PARTS;
        else
            cp0_regs[CP0_COUNT_REG] = 5000 + (uint32_t)(whole * i / PARTS);
        ai_hand_over_played(&ai);
        assert(pushed_bytes <= LENGTH / PARTS * i && pushed_bytes + 16 > LENGTH / PARTS * i);
        assert(pushed_first == 0x11111111);
        ai_hand_over_played(&ai);
        assert(pushed_bytes <= LENGTH / PARTS * i);
        memset(ram, 0x22, pushed_bytes);   /* refilled behind the DAC */
        (void)read_reg(AI_LEN_REG);        /* a poll changes nothing */
        assert(pushed_bytes <= LENGTH / PARTS * i);
    }
    finish(0);
    assert(pushed_bytes == LENGTH && pushed_first == 0x11111111);
    ai_hand_over_played(&ai);
    assert(pushed_bytes == LENGTH);
}

/* The time between two buffers goes to the backend between them, and sound
 * and idle time together are as long as machine time. */
static void check_gaps(unsigned device_time)
{
    const mclock_t second = device_time ? MCLOCK_HZ : (mclock_t)vi_second * MCLOCK_PER_COUNT;
    const uint32_t rate = CLOCK / PERIOD;
    mclock_t begin;
    unsigned i;

    power_on(device_time);
    ai_hand_over_played(&ai);          /* from here on the time is known */
    pushed_bytes = idle_bytes = order = 0;
    begin = now;
    for (i = 0; i < 200; ++i)
    {
        /* 5 ms without a buffer, a frame end in every third gap. */
        advance(second / 200);
        if (i % 3 == 0)
            ai_hand_over_played(&ai);
        advance(second / 1000);
        queue(0, 0x800);
        assert(order_of_idle == order);
        assert(idle_bytes + 8 > (i + 1) * (uint64_t)rate * 4 * 6 / 1000 && idle_bytes <= (i + 1) * (uint64_t)rate * 4 * 6 / 1000 + 4);
        ai_hand_over_played(&ai);
        assert(order_of_idle == order);
        finish(0);
        assert(order == order_of_idle + 1 && pushed_bytes == (i + 1) * 0x800);
    }
    {
        const double machine = (double)(now - begin) / second, heard = (pushed_bytes + idle_bytes) / 4.0 / rate;
        assert(heard > machine - 0.0005 && heard < machine + 0.0005);
    }

    /* After a load the clock is another: no time is made up. */
    idle_bytes = 0;
    advance(second);
    ai_format_after_load(&ai);
    ai_hand_over_played(&ai);
    assert(idle_bytes == 0);
}

int main(void)
{
    check_frame_ends(0);
    check_frame_ends(1);
    check_gaps(0);
    check_gaps(1);
    check_carry(0);
    check_carry(1);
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

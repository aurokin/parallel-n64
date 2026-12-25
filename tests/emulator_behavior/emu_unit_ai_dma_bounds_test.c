/* Exercise both sample handover paths, including malformed savestate FIFOs. */
#include "ai/ai_controller.h"
#include "ri/ri_controller.h"
#include "vi/vi_controller.h"
#include "r4300/r4300_core.h"
#include "ri/rdram_guard.h"
#undef NDEBUG
#include <assert.h>
#include <string.h>

static uint32_t cp0_regs[CP0_REGS_COUNT];
static unsigned int event_count;
void cp0_update_count(void) {}
uint32_t* r4300_cp0_regs(void) { return cp0_regs; }
unsigned int get_event(int type) { (void)type; return event_count; }
void add_interrupt_event(int type, unsigned int delay) { (void)type; event_count = delay; }
/* The clock stands still, so there is no idle time to hand over. */
mclock_t master_clock_now(void) { return 0; }
/* Device time's calls; it is off here. */
void schedule_event_at(int type, mclock_t time) { (void)type; (void)time; assert(!"device time is off"); }
int scheduled_event_time(int type, mclock_t* time) { (void)type; (void)time; assert(!"device time is off"); return 0; }
void raise_rcp_interrupt(struct r4300_core* cpu, uint32_t intr) { (void)cpu; (void)intr; }
void signal_rcp_interrupt(struct r4300_core* cpu, uint32_t intr) { (void)cpu; (void)intr; }
void clear_rcp_interrupt(struct r4300_core* cpu, uint32_t intr) { (void)cpu; (void)intr; }

static uint32_t ram[64];
static const unsigned char* handed;
static size_t handed_size;
static unsigned int calls;
static void push(void* opaque, const void* data, size_t size)
{
    (void)opaque;
    handed = data;
    handed_size = size;
    calls++;
    assert(handed >= (unsigned char*)ram);
    assert(handed + size <= (unsigned char*)(ram + 64));
    assert(size != 0 && size % 4 == 0);
}

/* Audio handed over from RDRAM the RDP is still writing waits for it: the
 * scripted drain writes the RDP's result, and the backend must receive it. */
static unsigned drains;
static void gpu_finishes(void) { drains++; ram[8] = 0x11223344u; }
static int reached(uint64_t t) { (void)t; return 0; }
static void wait_for(uint64_t t) { (void)t; gpu_finishes(); }
static const struct rdram_guard_renderer gpu = { gpu_finishes, reached, wait_for };
static uint32_t handed_first;
static void push_copy(void* opaque, const void* data, size_t size)
{
    (void)opaque; (void)size;
    memcpy(&handed_first, data, 4);
}

static unsigned int format_rate;
static void format(void* opaque, unsigned int frequency, unsigned int bits)
{ (void)opaque; (void)bits; format_rate = frequency; }

static void check_span(struct ai_controller* ai, uint32_t addr, uint32_t length,
        uint32_t unread, size_t expected, int poll)
{
    uint32_t remaining;
    ai->fifo[0].address = addr;
    ai->fifo[0].length = length;
    ai->fifo[0].duration = 0;
    ai->last_read = unread;
    calls = 0;
    if (poll)
        read_ai_regs(ai, AI_LEN_REG * 4, &remaining);
    else
        ai_end_of_dma_event(ai);
    assert(calls == (expected != 0));
    if (expected)
    {
        assert(handed_size == expected);
        assert(handed == (unsigned char*)ram + (addr & ~7u) + (uint32_t)(length - unread));
    }
}

int main(void)
{
    struct ai_controller ai = {0};
    struct ri_controller ri = {0};
    struct vi_controller vi = {0};
    ri.rdram.dram = ram;
    ri.rdram.dram_size = sizeof(ram);
    vi.clock = 48681812;
    vi.delay = 811125;
    vi.expected_refresh_rate = 60;
    init_ai(&ai, NULL, format, push, NULL, &ri, &vi, 0);
    for (int poll = 0; poll <= 1; ++poll)
    {
        check_span(&ai, 32, 32, 24, 24, poll);
        check_span(&ai, sizeof(ram) - 8, 32, 32, 8, poll);
        check_span(&ai, sizeof(ram), 32, 32, 0, poll);
        check_span(&ai, 0xfffffff8, 32, 32, 0, poll);
        check_span(&ai, 0, 0, 32, 0, poll); /* underflowed offset */
        check_span(&ai, 0, 32, 0xffffffff, 220, poll);
        check_span(&ai, sizeof(ram) - 8, 32, 24, 0, poll);
        check_span(&ai, sizeof(ram) - 8, 32, 23, 0, poll);
        check_span(&ai, sizeof(ram) - 8, 7, 7, 4, poll);
        check_span(&ai, sizeof(ram) - 8, 3, 3, 0, poll);
    }
    poweron_ai(&ai);
    write_ai_regs(&ai, AI_DRAM_ADDR_REG * 4, 0xa0000027, ~0u);
    write_ai_regs(&ai, AI_LEN_REG * 4, 0xfffc001f, ~0u);
    /* The length register holds 18 bits, the lower three always zero. */
    assert(ai.fifo[0].address == 0x20 && ai.fifo[0].length == 0x18u);
    assert(ai.regs[AI_LEN_REG] == 0x18u);
    write_ai_regs(&ai, AI_DRAM_ADDR_REG * 4, 0xa000003f, ~0u);
    write_ai_regs(&ai, AI_LEN_REG * 4, 0xffffffff, ~0u);
    assert(ai.fifo[1].address == 0x38 && ai.fifo[1].length == 0x3fff8u);

    /* AI_DACRATE holds 14 bits. What a game or a loaded state has above them
     * reaches no division: 0xffffffff made the period zero. */
    {
        static const uint32_t written[] = { 0xffffffffu, 0x7fffffffu, 0x3fffu, 0xffffc5f0u };
        static const unsigned int rate[] = { 48681812 / 16384, 48681812 / 16384, 48681812 / 16384, 48681812 / 1521 };
        for (unsigned i = 0; i < 4; ++i)
        {
            init_ai(&ai, NULL, format, push, NULL, &ri, &vi, 0);
            poweron_ai(&ai);
            write_ai_regs(&ai, AI_DACRATE_REG * 4, written[i], ~0u);
            write_ai_regs(&ai, AI_LEN_REG * 4, 32, ~0u);
            assert(format_rate == rate[i] && ai.fifo[0].duration != 0);
            format_rate = 0;
            ai.regs[AI_DACRATE_REG] = written[i];
            ai_format_after_load(&ai);
            assert(format_rate == rate[i]);
        }
        init_ai(&ai, NULL, NULL, push, NULL, &ri, &vi, 0);
    }

    {
        struct ai_controller guarded = {0};
        uint32_t remaining;
        init_ai(&guarded, NULL, NULL, push_copy, NULL, &ri, &vi, 0);
        memset(ram, 0, sizeof(ram));
        rdram_guard_set_renderer(&gpu);
        rdram_guard_set_enabled(1);
        rdram_guard_mark_output(32, 8);
        guarded.fifo[0].address = 32;
        guarded.fifo[0].length = 16;
        guarded.fifo[0].duration = 0;
        guarded.last_read = 16;
        read_ai_regs(&guarded, AI_LEN_REG * 4, &remaining);
        assert(drains == 1 && handed_first == 0x11223344u && !rdram_guard_pending());

        /* The backend also writes the samples, so RDP work that still reads them comes first. */
        rdram_guard_mark(32, 8);
        guarded.fifo[0].address = 32;
        guarded.fifo[0].length = 16;
        guarded.fifo[0].duration = 0;
        guarded.last_read = 16;
        read_ai_regs(&guarded, AI_LEN_REG * 4, &remaining);
        assert(drains == 2 && !rdram_guard_pending());
        rdram_guard_set_enabled(0);
    }
    return 0;
}

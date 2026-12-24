/* With device time the VI is a line counter clocked by the video clock.
 *
 * A line is H_TOTAL + 1 cycles, a field V_TOTAL + 1 half-lines, the field's
 * second line takes the leap length its pattern bit picks, and the interrupt
 * comes when the half-line counter reaches V_INTR under the progressive and
 * interlaced rules. Every expected time is a machine time computed from video
 * clock cycles, so none drifts. The engines take an event at the first Count
 * tick at or after its time; here each is delivered a few master units late,
 * and the raster's times must not move with that. */
#include <stdint.h>
#include <string.h>
#undef NDEBUG
#include <assert.h>

#include "main/device_time.h"
#include "plugin/plugin.h"
#include "r4300/cp0.h"
#include "r4300/interrupt.h"
#include "r4300/mi_controller.h"
#include "vi/vi_controller.h"

enum { NTSC_CLOCK = 48681812, PAL_CLOCK = 49656530, VI_BASE = 0x04400000, KEPT = 8, LATE = 3 };

int g_vi_refresh_rate;
unsigned alternate_vi_timing, g_vi_clock_timing;

static struct vi_controller vi;
static uint32_t cp0[32];
static mclock_t now, scheduled, start;
static unsigned pending, schedules, interrupts, frames;
static mclock_t irq_time[KEPT], frame_time[KEPT];
static uint32_t irq_half_line[KEPT];

static void CALL frame(void) { ++frames; }
static void CALL noop(void) {}
gfx_plugin_functions gfx = { .updateScreen = frame, .viStatusChanged = noop, .viWidthChanged = noop };
void new_vi(void) {}
void cp0_update_count(void) {}
uint32_t *r4300_cp0_regs(void) { return cp0; }
mclock_t master_clock_now(void) { return now; }
/* As the queue does: a time already passed is due now. */
void schedule_event_at(int type, mclock_t time)
{
    assert(type == VI_INT && !pending);
    pending = 1;
    ++schedules;
    scheduled = time > now ? time : now;
}
void schedule_event(int type, mclock_t delay) { schedule_event_at(type, now + delay); }
/* The main line's call. */
void add_interrupt_event_count(int type, unsigned int count) { (void)type; (void)count; assert(!"device time is on"); }
int has_interrupt_event(int type) { (void)type; return pending != 0; }
void remove_event(int type) { (void)type; pending = 0; }
int loaded_frame_end_is_near(void) { return 1; }
void restart_loaded_events(void) {}
void raise_rcp_interrupt(struct r4300_core *r4300, uint32_t bits) { (void)r4300; assert(bits == MI_INTR_VI); ++interrupts; }
void clear_rcp_interrupt(struct r4300_core *r4300, uint32_t bits) { (void)r4300; (void)bits; }

static unsigned frame_ends;
static int engine_can_end_frame = 1;
int frame_can_end_after_store(void) { return engine_can_end_frame; }
void end_frame_after_store(void) { ++frame_ends; }

static void write_reg(unsigned reg, uint32_t value) { write_vi_regs(&vi, VI_BASE + reg * 4, value, ~0u); }
static uint32_t v_current(void)
{
    uint32_t value;
    read_vi_regs(&vi, VI_BASE + VI_CURRENT_REG * 4, &value);
    return value;
}

/* The machine time `cycles` video clock cycles after the VI was switched on. */
static mclock_t at(uint64_t cycles) { return start + (mclock_t)(cycles * (uint64_t)MCLOCK_HZ / vi.clock); }

/* Delivers the VI's events due up to machine time `target`, each LATE units
 * after its time where `target` allows, noting when the first few interrupts
 * (with the half-line each came at) and field ends were due. */
static void run_to(mclock_t target)
{
    while (pending && scheduled <= target)
    {
        const unsigned before = interrupts;
        const mclock_t due = scheduled;
        now = due + LATE <= target ? due + LATE : target;
        pending = 0;
        if (vi_vertical_interrupt_event(&vi))
        {
            assert(frames > 0);
            if (frames <= KEPT)
                frame_time[frames - 1] = due;
        }
        if (interrupts != before && interrupts <= KEPT)
        {
            irq_time[interrupts - 1] = due;
            irq_half_line[interrupts - 1] = v_current();
        }
        assert(pending);
    }
    now = target;
}

/* Powers the VI on at time 0 and, when `type` is not 0, switches it on at
 * Count 1000 with the given raster. */
static void power_on(unsigned clock, unsigned refresh, uint32_t v_sync, uint32_t h_sync, uint32_t leap,
        uint32_t v_intr, uint32_t type)
{
    memset(&vi, 0, sizeof(vi));
    memset(cp0, 0, sizeof(cp0));
    now = 0;
    pending = schedules = interrupts = frames = 0;
    vi.device_time = 1;
    vi.present_at_field_end = 1; /* the raster's own times */
    init_vi(&vi, clock, refresh, NULL);
    poweron_vi(&vi);
    vi_restart(&vi);
    write_reg(VI_V_SYNC_REG, v_sync);
    write_reg(VI_H_SYNC_REG, h_sync);
    write_reg(VI_LEAP_REG, leap);
    write_reg(VI_V_INTR_REG, v_intr);
    start = mclock_from_count(1000);
    run_to(start);
    assert(interrupts == 0 && frames == 0);
    write_reg(VI_STATUS_REG, type);
}

static void ntsc(uint32_t v_sync, uint32_t v_intr) { power_on(NTSC_CLOCK, 60, v_sync, 3093, 0x0C150C15, v_intr, 2); }

/* What the VI's reads take of the bus while it reads lines. The bytes of each
 * mode are Accu64's (docs/vi-line-buffer.md): for a line of 320 pixels of 16
 * bits, 21 blocks of 3 times 32 bytes with full anti-aliasing, 11 of 64 with
 * resampling only and 6 of 128 without either; each read takes 3 cycles and 1.035 a
 * doubleword, of the 3,973 cycles of a line. */
static double share(uint32_t control, uint32_t h, uint32_t x_scale, uint32_t y_scale, uint64_t cycles)
{
    mclock_t until;
    write_reg(VI_STATUS_REG, control);
    write_reg(VI_H_START_REG, h);
    write_reg(VI_X_SCALE_REG, x_scale);
    write_reg(VI_Y_SCALE_REG, y_scale);
    return 100. * vi_bus_share(&vi, at(cycles), &until) / VI_BUS_ALL;
}
#define NEAR(got, wanted) assert((got) > (wanted) - 0.05 && (got) < (wanted) + 0.05)

static void bus_share(void)
{
    enum { LINE = 3094, FIELD = 263 * LINE };
    const uint32_t wide = 108u << 16 | 748;
    const uint64_t in_picture = 100 * LINE;
    mclock_t until;

    ntsc(525, 2);
    write_reg(VI_V_START_REG, 0x002501ff); /* lines 18 to 254 */
    NEAR(share(0x3002, wide, 0x200, 0x400, in_picture), 21 * 3 * 7.18 / 39.73);
    assert(vi_bus_share(&vi, at(in_picture), &until) == 7462 && until == at(255 * LINE));
    /* Every line between two rows: one row more. */
    NEAR(share(0x3002, wide, 0x200, 0x2000400, in_picture), 21 * 4 * 7.18 / 39.73);
    NEAR(share(0x3202, wide, 0x200, 0x400, in_picture), 11 * 11.32 / 39.73);
    /* Replication needs 128 pixels to the left of the picture for more than one block. */
    NEAR(share(0x3302, 128u << 16 | 768, 0x200, 0x400, in_picture), 6 * 19.6 / 39.73);
    NEAR(share(0x3302, wide, 0x200, 0x400, in_picture), 19.6 / 39.73);
    /* Conditional anti-aliasing: what it reads at least. */
    NEAR(share(0x3102, wide, 0x200, 0x400, in_picture), 21 * 9.25 / 39.73);
    /* Lines a row and a third apart: three in four lie between rows. */
    NEAR(share(0x3202, wide, 0x200, 0x500, in_picture), 11 * 1.75 * 11.32 / 39.73);
    /* 640 pixels wide, and 32 bits. */
    NEAR(share(0x3002, wide, 0x400, 0x2000800, in_picture), 41 * 4 * 7.18 / 39.73);
    NEAR(share(0x3003, wide, 0x200, 0x400, in_picture), 41 * 3 * 7.18 / 39.73);

    /* Nothing above and below the picture, without a width, or switched off. */
    assert(!share(0x3002, wide, 0x200, 0x400, 5 * LINE));
    assert(!vi_bus_share(&vi, at(5 * LINE), &until) && until == at(18 * LINE));
    assert(!vi_bus_share(&vi, at(256 * LINE), &until) && until == at(FIELD));
    assert(vi_bus_share(&vi, at(FIELD + in_picture), &until) && until == at(FIELD + 255 * LINE));
    assert(!share(0x3002, 0, 0x200, 0x400, in_picture));
    assert(!share(0x3000, wide, 0x200, 0x400, in_picture));

    /* Without a raster, the average over a field. */
    share(0x3002, wide, 0x200, 0x400, in_picture);
    vi.device_time = 0;
    assert(vi_bus_share(&vi, at(5 * LINE), &until) == 7462 * 237 / 263 && until > at(FIELD));
    vi.device_time = 1;
}

/* Switched off and on, the VI begins its field again. Done more often than once
 * a field, no field ends and the VI never interrupts, but the frontend must get
 * its frames. `reg` is what switches it off when it is 0. */
static void cut_fields_by(unsigned reg, uint32_t on, uint64_t every)
{
    enum { LINE = 3094, FIELD = 263 * LINE };
    const unsigned lines = 1 + (unsigned)(every / LINE);
    unsigned i, before;

    ntsc(525, 400);
    for (i = 1; frames < 20; ++i)
    {
        assert(i < 21 * 2001);
        run_to(at(i * every));
        write_reg(reg, 0);
        write_reg(reg, on);
        assert(vi.cut_lines <= 2000);
    }
    assert(interrupts == 0 && i > 20 * (2000 / (lines + 1)));

    /* Left alone it runs a field of full length, whatever was cut before. */
    before = frames;
    start = now;
    run_to(at(FIELD) - 1);
    assert(interrupts == 1 && frames == before);
    run_to(at(FIELD));
    assert(frames == before + 1 && vi.cut_lines == 0);
}

static void cut_fields(void)
{
    enum { LINE = 3094, FIELD = 263 * LINE };
    unsigned i;

    cut_fields_by(VI_STATUS_REG, 2, 200);
    cut_fields_by(VI_STATUS_REG, 2, 100 * LINE);
    cut_fields_by(VI_V_SYNC_REG, 525, 5 * LINE);
    cut_fields_by(VI_H_SYNC_REG, 3093, 5 * LINE);

    /* A game that switches it off and on once in each of its fields gets no
     * frame but those that end a field. */
    ntsc(525, 2);
    for (i = 0; i < 100; ++i)
    {
        run_to(now + (at(200 * LINE) - at(0)));
        write_reg(VI_STATUS_REG, 0);
        write_reg(VI_STATUS_REG, 2);
        assert(frames == i);
        run_to(now + (at(FIELD) - at(0)) + LATE);
        assert(frames == i + 1);
    }
}

/* vi_line_start() remembers a line; the answer has to be the one it works out
 * without that, after any mix of times, events and register writes. */
static void line_starts(uint32_t v_sync, uint32_t v_intr)
{
    static const uint32_t h_sync[] = { 3093, 3000, 0x150000 | 3093 }, v_syncs[] = { 525, 524, 300 };
    enum { LINE = 3094 };
    uint32_t r = 1;
    unsigned i;

    ntsc(v_sync, v_intr);
    run_to(at(100 * LINE) + 7);
    assert(vi_line_start(&vi, now) == at(100 * LINE) && vi_line_start(&vi, at(101 * LINE) - 1) == at(100 * LINE));
    assert(vi_line_start(&vi, at(101 * LINE)) == at(101 * LINE) && vi_line_start(&vi, now) == at(100 * LINE));
    for (i = 0; i < 200000; ++i)
    {
        struct vi_controller fresh;
        mclock_t when;
        r = r * 1664525 + 1013904223;
        run_to(now + (r >> 8) % 3000);
        if (i % 977 == 0)
            write_reg(VI_H_SYNC_REG, h_sync[(r >> 20) % 3]);
        if (i % 1361 == 0)
            write_reg(VI_V_SYNC_REG, v_syncs[(r >> 20) % 3]);
        if (i % 5003 == 0)
            write_reg(VI_STATUS_REG, (r >> 20) % 4);
        when = now + (r >> 24) * 8;
        fresh = vi;
        fresh.line_until = 0;
        assert(vi_line_start(&vi, when) == vi_line_start(&fresh, when));
        assert(vi_line_start(&vi, when) == vi_line_start(&fresh, when));
    }
}


/* The registers as libultra's retrace handler writes them. */
static void retrace_handler(uint32_t origin)
{
    write_reg(VI_ORIGIN_REG, origin);
    assert(!vi.frame_due || vi.origin_written);
    write_reg(VI_V_INTR_REG, 2);
    write_reg(VI_STATUS_REG, 2);
}

/* A frame is presented by the handler that says what the field shows, not at
 * the field's end before it, and there is one a field whatever the game does. */
static void presented_when_configured(void)
{
    enum { FIELD = 263 * 3094 };
    unsigned i;

    ntsc(525, 2);
    vi.present_at_field_end = 0;
    frame_ends = 0;
    for (i = 1; i <= 5; ++i)
    {
        run_to(at(i * (uint64_t)FIELD) + 100);
        assert(frames == i - 1 && vi.frame_due);
        write_reg(VI_STATUS_REG, 2);              /* no new picture yet */
        assert(frames == i - 1);
        retrace_handler(i * 0x10000);
        assert(frames == i && frame_ends == i && !vi.frame_due && vi.regs[VI_ORIGIN_REG] == i * 0x10000);
        retrace_handler(0x900000);                /* a second change waits for the next field */
        assert(frames == i && frame_ends == i);
    }

    /* A game that does not write the registers: at the next field's end. */
    run_to(at(6 * (uint64_t)FIELD) + 100);
    assert(frames == 5);
    run_to(at(8 * (uint64_t)FIELD) + 100);
    assert(frames == 7 && frame_ends == 5 && vi.frame_due);

    /* An origin written before the field's end does not count for the next. */
    write_reg(VI_ORIGIN_REG, 0x1000);
    run_to(at(9 * (uint64_t)FIELD) + 100);
    write_reg(VI_STATUS_REG, 2);
    assert(frames == 8 && vi.frame_due);

    /* An engine that cannot end a frame in a store presents at the field's end. */
    engine_can_end_frame = 0;
    retrace_handler(0x2000);
    assert(frames == 8);
    engine_can_end_frame = 1;
}

int main(void)
{
    enum { LINE = 3094, FIELD = 263 * LINE };
    unsigned i, before;

    /* NTSC progressive, as libultra programs it: 263 lines of 3094 cycles,
     * the interrupt at half-line 2. Ten seconds of fields land on the cycle,
     * so the fraction of a master unit is carried and nothing drifts. */
    ntsc(525, 2);
    run_to(at(600 * (uint64_t)FIELD));
    assert(interrupts == 600 && frames == 600);
    assert(irq_time[0] == at(LINE) && irq_half_line[0] == 2);
    assert(irq_time[7] == at(LINE + 7 * (uint64_t)FIELD) && irq_half_line[7] == 2);
    assert(frame_time[0] == at(FIELD) && frame_time[7] == at(8 * (uint64_t)FIELD));
    run_to(at(700 * (uint64_t)FIELD) - 1);
    assert(frames == 699);
    run_to(at(700 * (uint64_t)FIELD));
    assert(frames == 700);

    line_starts(525, 2);
    line_starts(524, 2);

    /* V_CURRENT is the half-line the raster is on, read without moving it. */
    ntsc(525, 2);
    run_to(at(100 * LINE) - 1);
    assert(v_current() == 99 * 2 && v_current() == 99 * 2);
    run_to(at(100 * LINE));
    assert(v_current() == 100 * 2);
    run_to(at(FIELD) - 1);
    assert(v_current() == 262 * 2);
    run_to(at(FIELD));
    assert(v_current() == 0);

    /* Rewriting a register with the value it holds, as libultra does every
     * retrace, leaves the schedule alone; a new V_INTR moves the interrupt,
     * here to later in the field already under way. */
    before = schedules;
    write_reg(VI_V_INTR_REG, 2);
    write_reg(VI_H_SYNC_REG, 3093);
    assert(schedules == before);
    run_to(at(FIELD + 100 * LINE) + 5);
    assert(interrupts == 2);
    write_reg(VI_V_INTR_REG, 400);
    run_to(at(2 * (uint64_t)FIELD));
    assert(interrupts == 3 && irq_time[2] == at(FIELD + 200 * LINE) && irq_half_line[2] == 400);

    /* Interlaced (V_TOTAL even): field 0 has 263 lines, field 1 262, and the
     * field bit alternates. With V_INTR even the interrupt comes at that
     * half-line in field 0 and one line earlier in field 1. */
    ntsc(524, 2);
    run_to(at(2 * 525 * LINE));
    assert(interrupts == 4 && frames == 4);
    assert(irq_time[0] == at(LINE) && irq_half_line[0] == 2);
    assert(irq_time[1] == at(263 * LINE) && irq_half_line[1] == 1);
    assert(irq_time[2] == at(526 * LINE) && irq_half_line[2] == 2);
    assert(irq_time[3] == at(788 * LINE) && irq_half_line[3] == 1);
    assert(frame_time[0] == at(263 * LINE) && frame_time[1] == at(525 * LINE));

    /* With V_INTR odd it comes on the same line of both fields. */
    ntsc(524, 3);
    run_to(at(2 * 525 * LINE));
    assert(interrupts == 4);
    for (i = 0; i < 4; ++i)
        assert(irq_half_line[i] == (2 | (i & 1)));
    assert(irq_time[1] == at(264 * LINE));

    /* With V_INTR 0 field 0 interrupts on its first and its last line and
     * field 1 not at all. */
    ntsc(524, 0);
    run_to(at(2 * 525 * LINE) - 1);
    assert(interrupts == 3);
    assert(irq_time[0] == at(262 * LINE) && irq_half_line[0] == 524);
    assert(irq_time[1] == at(525 * LINE) && irq_half_line[1] == 0);
    assert(irq_time[2] == at(787 * LINE) && irq_half_line[2] == 524);

    /* PAL, as libultra programs it: 313 lines of 3178 cycles, and the second
     * line of each field stretched by the leap length its pattern bit picks
     * (0x15: B, A, B, A, B; B is 5 cycles more and A 6). */
    {
        enum { PAL_LINE = 3178, PAL_FIELD = 313 * PAL_LINE };
        static const unsigned extra[5] = { 5, 6, 5, 6, 5 };
        uint64_t cycles = 0;

        power_on(PAL_CLOCK, 50, 625, 0x00150C69, 0x0C6F0C6E, 2, 2);
        run_to(at(2 * PAL_LINE + extra[0]) - 1);
        assert(v_current() == 2);
        run_to(at(2 * PAL_LINE + extra[0]));
        assert(v_current() == 4);
        for (i = 0; i < 7; ++i)
        {
            cycles += PAL_FIELD + extra[i % 5];
            run_to(at(cycles));
            assert(frames == i + 1 && frame_time[i] == at(cycles));
        }
    }

    /* Switched off, the counter does not run (line 0, no interrupt), and
     * frames still end at the TV standard's rate. */
    power_on(NTSC_CLOCK, 60, 525, 3093, 0x0C150C15, 2, 0);
    start = 0;
    run_to(at(3 * (uint64_t)FIELD));
    assert(frames == 3 && interrupts == 0 && v_current() == 0);
    assert(frame_time[0] == at(FIELD) && frame_time[2] == at(3 * (uint64_t)FIELD));

    /* The frontend is told the rate the video clock gives. */
    assert(vi_field_rate_from_tv_standard(SYSTEM_NTSC) > 59.82 && vi_field_rate_from_tv_standard(SYSTEM_NTSC) < 59.83);
    assert(vi_field_rate_from_tv_standard(SYSTEM_PAL) > 49.91 && vi_field_rate_from_tv_standard(SYSTEM_PAL) < 49.93);
    bus_share();
    cut_fields();
    presented_when_configured();
    return 0;
}

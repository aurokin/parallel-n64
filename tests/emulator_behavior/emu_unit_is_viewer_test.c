/* The IS-Viewer device turns libdragon-style buffer writes into log lines,
 * reads its buffer back (n64-systemtest probes it that way) and is only
 * requested through the environment. */
#undef NDEBUG
#include <assert.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "pi/is_viewer.h"
#include "pi/pi_controller.h"
#include "r4300/interrupt.h"

static char logged[8][256];
static unsigned log_count, io_events;

void DebugMessage(int level, const char *message, ...)
{
    va_list args;
    (void)level;
    assert(log_count < 8);
    va_start(args, message);
    vsnprintf(logged[log_count++], sizeof logged[0], message, args);
    va_end(args);
}

void cp0_update_count(void) {}
void add_interrupt_event(int type, unsigned int delay)
{
    assert(type == PI_INT && delay == PI_IO_WRITE_LEGACY_COUNT);
    ++io_events;
}
/* Device time's call; it is off here. */
void schedule_event(int type, mclock_t delay) { (void)type; (void)delay; assert(!"device time is off"); }
int validate_pi_request(struct pi_controller *pi)
{
    return !(pi->regs[PI_STATUS_REG] & (PI_STATUS_IO_BUSY | PI_STATUS_DMA_BUSY));
}
/* pi_controller.c's completion of a pending CPU write, without its queue. */
int pi_finish_io_write(struct pi_controller *pi, uint32_t *latch)
{
    if ((pi->regs[PI_STATUS_REG] & (PI_STATUS_IO_BUSY | PI_STATUS_DMA_BUSY)) != PI_STATUS_IO_BUSY)
        return 0;
    *latch = pi->cart_rom.last_write;
    pi->regs[PI_STATUS_REG] &= ~PI_STATUS_IO_BUSY;
    return 1;
}

static struct pi_controller pi;

/* One PI word write followed by the IO completion the CPU waits for. */
static void store(uint32_t address, uint32_t value)
{
    write_is_viewer(&pi, address, value, ~0u);
    pi.regs[PI_STATUS_REG] &= ~PI_STATUS_IO_BUSY;
}

/* Packs text big-endian into the buffer and writes its length, as
 * n64-systemtest's isviewer.rs and libdragon do. */
static void print(const char *text)
{
    size_t length = strlen(text), i;
    for (i = 0; i < length; i += 4)
    {
        uint32_t word = 0;
        size_t j;
        for (j = 0; j < 4 && i + j < length; ++j)
            word |= (uint32_t)(unsigned char)text[i + j] << (24 - 8 * j);
        store(IS_VIEWER_ADDR + IS_VIEWER_TEXT + i, word);
    }
    store(IS_VIEWER_ADDR + IS_VIEWER_LENGTH_REG, (uint32_t)length);
}

int main(void)
{
    uint32_t word;
    char longline[IS_VIEWER_LINE_MAX + 11];

    unsetenv("PARALLEL_N64_ISVIEWER");
    assert(!is_viewer_requested(0x1000));
    setenv("PARALLEL_N64_ISVIEWER", "0", 1);
    assert(!is_viewer_requested(0x1000));
    setenv("PARALLEL_N64_ISVIEWER", "1", 1);
    assert(is_viewer_requested(0x1000));
    assert(is_viewer_requested(0x3ff0000));
    assert(!is_viewer_requested(0x4000000)); /* a 64 MiB ROM covers the range */

    poweron_is_viewer(&pi.is_viewer);

    /* systemtest's detect(): the probe word reads back once IO is idle. */
    store(IS_VIEWER_ADDR + IS_VIEWER_TEXT, 0x12345678);
    read_is_viewer(&pi, IS_VIEWER_ADDR + IS_VIEWER_TEXT, &word);
    assert(word == 0x12345678);
    /* A read during the write returns its bus value and finishes it, as for
     * cartridge ROM; the next read sees the buffer. */
    write_is_viewer(&pi, IS_VIEWER_ADDR + IS_VIEWER_TEXT + 4, 0xcafef00d, ~0u);
    pi.cart_rom.last_write = 0x0badf00d;
    read_is_viewer(&pi, IS_VIEWER_ADDR + IS_VIEWER_TEXT + 4, &word);
    assert(word == 0x0badf00d);
    assert(pi.regs[PI_STATUS_REG] == 0);
    read_is_viewer(&pi, IS_VIEWER_ADDR + IS_VIEWER_TEXT + 4, &word);
    assert(word == 0xcafef00d);
    assert(log_count == 0);

    /* A line may arrive in several prints; it is logged at its newline. */
    print("Running ");
    print("RSP BREAK");
    assert(log_count == 0);
    print("...\nTest 'x' failed\n");
    assert(log_count == 2);
    assert(strcmp(logged[0], "isviewer: Running RSP BREAK...") == 0);
    assert(strcmp(logged[1], "isviewer: Test 'x' failed") == 0);
    /* The length register is not kept, so libultra's write pointer reads 0. */
    read_is_viewer(&pi, IS_VIEWER_ADDR + IS_VIEWER_LENGTH_REG, &word);
    assert(word == 0);

    /* Bytes outside printable ASCII, other than tab, are replaced. */
    log_count = 0;
    print("a\tb\x01" "c\x7f\x80\xff" "z\n");
    assert(log_count == 1);
    assert(strcmp(logged[0], "isviewer: a\tb?c???z") == 0);

    /* A long line is logged in pieces the decoder joins. */
    memset(longline, 'a', IS_VIEWER_LINE_MAX + 5);
    strcpy(longline + IS_VIEWER_LINE_MAX + 5, "bcde\n");
    log_count = 0;
    print(longline);
    assert(log_count == 2);
    assert(strncmp(logged[0], "isviewer+ aaaa", 14) == 0);
    assert(strlen(logged[0]) == strlen("isviewer+ ") + IS_VIEWER_LINE_MAX);
    assert(strcmp(logged[1], "isviewer: aaaaabcde") == 0);

    /* A write rejected because the PI is busy changes nothing. */
    log_count = 0;
    pi.regs[PI_STATUS_REG] = PI_STATUS_DMA_BUSY;
    io_events = 0;
    write_is_viewer(&pi, IS_VIEWER_ADDR + IS_VIEWER_LENGTH_REG, 4, ~0u);
    assert(log_count == 0 && io_events == 0);
    return 0;
}

/* Animal Forest's cartridge clock: the time a game sets is the time it reads
 * back, it runs on from there, and it survives in the save file. */
#include "si/af_rtc.h"
#undef NDEBUG
#include <assert.h>
#include <string.h>
#include <time.h>

void DebugMessage(int level, const char* format, ...) { (void)level; (void)format; }

static struct tm host;
static const struct tm* host_time(void* user) { (void)user; return &host; }

static void set_host(int year, int month, int day, int hour, int min, int sec)
{
    memset(&host, 0, sizeof(host));
    host.tm_year = year - 1900; host.tm_mon = month - 1; host.tm_mday = day;
    host.tm_hour = hour; host.tm_min = min; host.tm_sec = sec;
}

static uint8_t write_block(struct af_rtc* rtc, uint8_t block, const uint8_t data[8])
{
    uint8_t cmd[13] = { 10, 1, 8, block };
    memcpy(cmd + 4, data, 8);
    cmd[12] = 0xff;
    af_rtc_write_command(rtc, cmd);
    return cmd[12];
}

static void expect_time(struct af_rtc* rtc, const uint8_t time[8], uint8_t status)
{
    uint8_t cmd[13] = { 2, 9, 7, 2 };
    af_rtc_read_command(rtc, cmd);
    assert(memcmp(cmd + 4, time, 8) == 0);
    assert(cmd[12] == status);
}

int main(void)
{
    /* sec, min, hour, day, weekday, month, year, century from 1900 */
    static const uint8_t host_start[8] = { 0x30, 0x15, 0x92, 0x22, 0x02, 0x12, 0x26, 0x01 };
    static const uint8_t set[8]        = { 0x50, 0x59, 0xa3, 0x28, 0x01, 0x02, 0x00, 0x01 };
    static const uint8_t later[8]      = { 0x00, 0x00, 0x80, 0x29, 0x02, 0x02, 0x00, 0x01 };
    static const uint8_t stop[8] = { 0, 0x04 }, run[8] = { 0x03, 0x00 };
    uint8_t save[8] = { 0 };
    struct af_rtc rtc;

    init_af_rtc(&rtc, NULL, host_time);
    rtc.saved_offset = save;
    set_host(2026, 12, 22, 12, 15, 30);
    expect_time(&rtc, host_start, 0);

    /* Stopped, the clock holds what is written to it. */
    assert(write_block(&rtc, 0, stop) == 0x80);
    set_host(2026, 12, 22, 12, 15, 40);
    expect_time(&rtc, host_start, 0x80);
    assert(write_block(&rtc, 2, set) == 0x80);
    set_host(2026, 12, 22, 12, 16, 0);
    expect_time(&rtc, set, 0x80);

    /* Started, it runs: into a leap day here. */
    assert(write_block(&rtc, 0, run) == 0);
    set_host(2026, 12, 22, 12, 16, 10);
    expect_time(&rtc, later, 0);

    /* It is write-protected now. */
    write_block(&rtc, 2, set);
    expect_time(&rtc, later, 0);

    /* The next session, with the same save file. */
    init_af_rtc(&rtc, NULL, host_time);
    rtc.saved_offset = save;
    expect_time(&rtc, later, 0);
    return 0;
}

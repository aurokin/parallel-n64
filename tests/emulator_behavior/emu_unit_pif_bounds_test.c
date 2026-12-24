/* PIF RAM commands never reach past the 64 bytes of PIF RAM.
 *
 * The controller handlers use fixed offsets: a Controller Pak read stores 32
 * bytes and a CRC at cmd[5]..cmd[37]. A pak command that starts late in the
 * frame (here after 40 padding bytes) used to write past `ram` into the
 * controller records that follow it in struct pif. With port 1 empty, the CRC
 * of the zeroed data is 0xFF and landed in the top bytes of
 * controllers[0].user_data; the next poll of port 1 dereferenced a
 * non-canonical pointer (Armorines - Project S.W.A.R.M. crashed this way at
 * its Controller Pak screen). Such a command now ends the frame unanswered,
 * and commands that fit are answered as before. */
#include "main/device.h"
#include "main/device_time.h"
#include "main/main.h"
#include "main/rom.h"
#include "memory/memory.h"
#include "plugin/plugin.h"
#undef NDEBUG
#include <assert.h>
#include <string.h>

/* What si_controller.c needs to link; no SI transfer runs here. */
struct device g_dev;
CONTROL Controls[4];
input_plugin_functions input;
save_memory_data saved_memory;
m64p_rom_settings ROM_SETTINGS;
int g_delay_si;
void cp0_update_count(void) {}
void add_interrupt_event(int type, unsigned int delay) { (void)type; (void)delay; assert(0); }
void schedule_event(int type, mclock_t delay) { (void)type; (void)delay; assert(0); }
mclock_t master_clock_now(void) { return 0; }
void raise_rcp_interrupt(struct r4300_core* cpu, uint32_t intr) { (void)cpu; (void)intr; }
void signal_rcp_interrupt(struct r4300_core* cpu, uint32_t intr) { (void)cpu; (void)intr; }
void clear_rcp_interrupt(struct r4300_core* cpu, uint32_t intr) { (void)cpu; (void)intr; }
void invalidate_r4300_cached_code(uint32_t addr, size_t size) { (void)addr; (void)size; }
void main_check_inputs(void) {}

void DebugMessage(int level, const char* fmt, ...) { (void)level; (void)fmt; }

static int port_2;
static uint32_t buttons;
/* Port 1 holds a controller with no pak, as in the library sweep. */
int egcvip_is_connected(void* opaque, enum pak_type* pak)
{
    const int channel = *(const int*)opaque;
    *pak = PAK_NONE;
    return channel == 0 || (channel == 1 && port_2) ? CONT_JOYPAD : 0;
}
uint32_t egcvip_get_input(void* opaque) { (void)opaque; return buttons; }
void rvip_rumble(void* opaque, enum rumble_action action) { (void)opaque; (void)action; }
void poweron_transferpak(struct transferpak* pak) { (void)pak; }
void transferpak_read_command(struct transferpak* pak, uint16_t address, uint8_t* data, size_t size)
{ (void)pak; (void)address; (void)data; (void)size; assert(0); }
void transferpak_write_command(struct transferpak* pak, uint16_t address, const uint8_t* data, size_t size)
{ (void)pak; (void)address; (void)data; (void)size; assert(0); }
void init_eeprom(struct eeprom* eeprom, void* user_data, void (*save)(void*), uint8_t* data, size_t size, uint16_t id)
{ (void)eeprom; (void)user_data; (void)save; (void)data; (void)size; (void)id; }
void eeprom_status_command(struct eeprom* eeprom, uint8_t* cmd) { (void)eeprom; cmd[1] |= 0x80; }
void eeprom_read_command(struct eeprom* eeprom, uint8_t* cmd) { (void)eeprom; cmd[1] |= 0x80; }
void eeprom_write_command(struct eeprom* eeprom, uint8_t* cmd) { (void)eeprom; cmd[1] |= 0x80; }
void init_af_rtc(struct af_rtc* rtc, void* user_data, const struct tm* (*get_time)(void*))
{ (void)rtc; (void)user_data; (void)get_time; }
void af_rtc_status_command(struct af_rtc* rtc, uint8_t* cmd) { (void)rtc; (void)cmd; }
void af_rtc_read_command(struct af_rtc* rtc, uint8_t* cmd) { (void)rtc; (void)cmd; }
void af_rtc_write_command(struct af_rtc* rtc, uint8_t* cmd) { (void)rtc; (void)cmd; }
void init_cic_using_ipl3(struct cic* cic, const void* ipl3) { (void)cic; (void)ipl3; }
void n64_cic_nus_6105(int8_t chl[], int8_t rsp[], int len) { (void)chl; (void)rsp; (void)len; }
static void no_command(int channel, unsigned char* cmd) { (void)channel; (void)cmd; }

static struct si_controller* const si = &g_dev.si;

/* A pak command for port 1 after `pad` padding bytes (0xFF, which no channel
 * counts), with its data bytes set to 0xA5 so writes show. The last byte is
 * the PIF's control byte; 1 asks for a joybus frame. */
static void frame_with_pak_command(unsigned pad, uint8_t command)
{
    uint8_t* ram = si->pif.ram;
    assert(pad + 3 < PIF_RAM_SIZE);
    memset(ram, 0xFF, PIF_RAM_SIZE);
    ram[pad] = command == PIF_CMD_PAK_READ ? 3 : 35;
    ram[pad + 1] = command == PIF_CMD_PAK_READ ? 33 : 1;
    ram[pad + 2] = command;
    memset(ram + pad + 3, 0xA5, PIF_RAM_SIZE - (pad + 3));
    ram[PIF_RAM_SIZE - 1] = 1;
}

int main(void)
{
    static const uint8_t commands[] = { PIF_CMD_PAK_READ, PIF_CMD_PAK_WRITE };
    struct game_controller before[GAME_CONTROLLERS_COUNT];
    uint8_t ram_before[PIF_RAM_SIZE];
    unsigned c, pad;

    input.controllerCommand = no_command;
    input.readController = no_command;
    init_pif(&si->pif, NULL, NULL, NULL, 0, 0, NULL, NULL, NULL);
    memcpy(before, si->pif.controllers, sizeof(before));

    /* Every start from which the pak handlers would pass the end of PIF RAM:
     * the frame ends there, PIF RAM and the controller records are untouched. */
    for (c = 0; c < sizeof(commands); ++c)
        for (pad = PIF_RAM_SIZE - 37; pad + 3 < PIF_RAM_SIZE; ++pad)
        {
            frame_with_pak_command(pad, commands[c]);
            memcpy(ram_before, si->pif.ram, PIF_RAM_SIZE);
            update_pif_write(si);
            update_pif_read(si);
            assert(memcmp(si->pif.ram, ram_before, PIF_RAM_SIZE) == 0);
            assert(memcmp(si->pif.controllers, before, sizeof(before)) == 0);
        }

    /* The last start that fits is answered as an empty slot: zero data, ~CRC. */
    frame_with_pak_command(PIF_RAM_SIZE - 38, PIF_CMD_PAK_READ);
    update_pif_write(si);
    assert(si->pif.ram[PIF_RAM_SIZE - 2] == 0xA5);  /* the write runs nothing */
    update_pif_read(si);
    for (pad = 0; pad < 32; ++pad)
        assert(si->pif.ram[PIF_RAM_SIZE - 33 + pad] == 0);
    assert(si->pif.ram[PIF_RAM_SIZE - 1] == 0xFF);

    /* libultra's layout for port 4: three skipped channels, then the read. */
    memset(si->pif.ram, 0xFF, PIF_RAM_SIZE);
    memcpy(si->pif.ram, "\x00\x00\x00\x03\x21\x02\x80\x01", 8);
    si->pif.ram[PIF_RAM_SIZE - 1] = 1;
    update_pif_write(si);
    update_pif_read(si);
    assert(si->pif.ram[4] & 0x80);          /* nothing in port 4 */

    /* A four-controller read still answers port 1 and flags the others. */
    memset(si->pif.ram, 0, PIF_RAM_SIZE);
    for (c = 0; c < 4; ++c)
        memcpy(si->pif.ram + 8 * c, "\xff\x01\x04\x01\xff\xff\xff\xff", 8);
    si->pif.ram[32] = 0xFE;
    update_pif_write(si);
    update_pif_read(si);
    assert(si->pif.ram[2] == 0x04 && si->pif.ram[4] == 0 && si->pif.ram[7] == 0);
    assert(si->pif.ram[10] == 0x84 && si->pif.ram[18] == 0x84 && si->pif.ram[26] == 0x84);

    /* libultra writes this frame once and reads it for as long as the game
     * polls: each read shows the ports as they are now. */
    port_2 = 1;
    buttons = 0x01010101;
    update_pif_read(si);
    assert(si->pif.ram[4] == 1 && si->pif.ram[10] == 0x04 && si->pif.ram[12] == 1);
    port_2 = 0;
    buttons = 0x02020202;
    update_pif_read(si);
    assert(si->pif.ram[4] == 2 && si->pif.ram[10] == 0x84);

    /* 0xFD resets a channel, which gets no command; the next one is port 2's. */
    memset(si->pif.ram, 0, PIF_RAM_SIZE);
    memcpy(si->pif.ram, "\xfd\x01\x04\x01\xff\xff\xff\xff\xfe", 9);
    port_2 = 1;
    update_pif_write(si);
    update_pif_read(si);
    assert(si->pif.ram[2] == 0x04 && si->pif.ram[4] == 2);

    /* A cartridge without a clock answers no clock command. */
    memset(si->pif.ram, 0, PIF_RAM_SIZE);
    memcpy(si->pif.ram + 4, "\x01\x03\x06\xff\xff\xff\xfe", 7);
    update_pif_write(si);
    update_pif_read(si);
    assert(si->pif.ram[5] == 0x83);
    return 0;
}

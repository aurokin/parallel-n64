#undef NDEBUG
#include <assert.h>
#include <stdint.h>
#include <string.h>

#include "si/game_controller.h"
#include "si/pif.h"

static enum pak_type plugged_pak;
static int connected = CONT_JOYPAD;
static unsigned saves;

void DebugMessage(int level, const char *message, ...) { (void)level; (void)message; }

/* Transfer Pak storage is unrelated to these controller/mempak/rumble probes. */
void transferpak_read_command(struct transferpak *pak, uint16_t address, uint8_t *data, size_t size)
{ (void)pak; (void)address; (void)data; (void)size; assert(0); }
void transferpak_write_command(struct transferpak *pak, uint16_t address, const uint8_t *data, size_t size)
{ (void)pak; (void)address; (void)data; (void)size; assert(0); }

void poweron_transferpak(struct transferpak *pak) { (void)pak; }

static int is_connected(void *userdata, enum pak_type *pak)
{
    (void)userdata;
    *pak = plugged_pak;
    return connected;
}

static uint32_t get_input(void *userdata) { (void)userdata; return 0x5a5a5a5a; }

static void save(void *userdata) { (void)userdata; ++saves; }

/* The Pak filesystem's layout: 256-byte pages; page 0 holds the ID block and
 * its three copies, page 1 the page table, page 2 the table's copy, pages 3
 * and 4 the directory of sixteen 32-byte notes, and the other 123 are data. */
static void check_blank_pak(const uint8_t *pak)
{
    static const unsigned id_blocks[] = {0x20, 0x60, 0x80, 0xc0};
    unsigned i, j;
    uint8_t table_sum = 0;

    for (i = 0; i < 4; ++i)
    {
        const uint8_t *id = pak + id_blocks[i];
        uint16_t sum = 0;

        for (j = 0; j < 28; j += 2) sum += (uint16_t)(id[j] << 8 | id[j + 1]);
        assert((id[28] << 8 | id[29]) == sum);
        assert((id[30] << 8 | id[31]) == (uint16_t)(0xfff2 - sum));
        assert(id[25] & 1);
        assert(id[26] == 1);
    }
    for (i = 5; i < 128; ++i)
    {
        assert(pak[0x100 + 2 * i] == 0 && pak[0x101 + 2 * i] == 3);
        table_sum += 3;
    }
    assert(pak[0x101] == table_sum);
    assert(memcmp(pak + 0x100, pak + 0x200, 0x100) == 0);
    /* A note is in use when its game and company codes are not zero. */
    for (i = 0x300; i < 0x500; ++i) assert(pak[i] == 0);
}

/* Older versions filled the directory of a blank pak with the page table's
 * "free" mark, so games found sixteen notes and no room for another. */
static void check_full_directory_repair(void)
{
    static uint8_t pak[MEMPAK_SIZE];
    struct mempak mempak;
    uint8_t note[32];
    unsigned i;

    format_mempak(pak);
    assert(!mempak_has_notes(pak));
    for (i = 0x300; i < 0x500; ++i) pak[i] = i & 1 ? 3 : 0;
    assert(!mempak_has_notes(pak));
    for (i = 0; i < 32; ++i) note[i] = (uint8_t)(0x40 + i);
    memcpy(pak + 0x320, note, 32);
    /* The same bytes in a data page are a game's own. */
    for (i = 0x500; i < 0x520; ++i) pak[i] = i & 1 ? 3 : 0;

    init_mempak(&mempak, NULL, save, pak);
    assert(memcmp(pak + 0x320, note, 32) == 0);
    assert(pak[0x501] == 3);
    /* 0x4647 is no page of a pak; 5 is the first a note can start at. */
    assert(!mempak_has_notes(pak));
    pak[0x326] = 0;
    pak[0x327] = 5;
    assert(mempak_has_notes(pak));
    memset(pak + 0x320, 0, 32);
    check_blank_pak(pak);
}

static struct game_controller pad;
static uint8_t frame[38];

static uint8_t status(void)
{
    memcpy(frame, "\x01\x03\x00\xff\xff\xff", 6);
    process_controller_command(&pad, frame);
    assert(!(frame[1] & 0xc0) && frame[4] == 0);
    return frame[5];
}

/* Writes 32 bytes to address 0x0500; true if the pak took them. */
static int write_block(uint8_t value)
{
    memcpy(frame, "\x23\x01\x03\x05\x11", 5);
    memset(frame + 5, value, 32);
    process_controller_command(&pad, frame);
    assert(!(frame[1] & 0xc0));
    return frame[37] == (value == 0x11 ? 0xfc : 0x7d);
}

/* A pak that was swapped in answers as an empty slot until a status command
 * has told the game: a save meant for the old pak must not reach the new one,
 * nor look as if it had been written. */
static void check_pak_swap(void)
{
    static uint8_t storage[MEMPAK_SIZE];
    const unsigned saves_before = saves;

    init_game_controller(&pad, NULL, is_connected, get_input, NULL, save, storage, NULL, NULL);
    poweron_game_controller(&pad);

    plugged_pak = PAK_NONE;
    assert(status() == 2);
    plugged_pak = PAK_MEM;
    assert(!write_block(0x11) && storage[0x500] == 0 && saves == saves_before);
    assert(status() == 3);
    assert(status() == 1);
    assert(write_block(0x11) && storage[0x500] == 0x11 && saves == saves_before + 1);

    /* Straight from one pak to another. */
    plugged_pak = PAK_RUMBLE;
    assert(!write_block(0x22));
    plugged_pak = PAK_MEM;
    assert(!write_block(0x22) && storage[0x500] == 0x11);
    assert(status() == 3 && status() == 1);

    /* The pak comes back with its controller. */
    connected = CONT_NONE;
    memcpy(frame, "\x01\x03\x00\xff\xff\xff", 6);
    process_controller_command(&pad, frame);
    assert(frame[1] == 0x83);
    connected = CONT_JOYPAD;
    assert(status() == 3 && status() == 1);

    /* An address that arrives damaged reaches nothing. */
    memcpy(frame, "\x23\x01\x03\x05\x12", 5);
    memset(frame + 5, 0x22, 32);
    process_controller_command(&pad, frame);
    assert(storage[0x500] == 0x11);

    /* A pak that is there at power-on is no news, nor is it after a state was
     * saved before the first command. */
    poweron_game_controller(&pad);
    assert(status() == 1);
    poweron_game_controller(&pad);
    game_controller_look(&pad);
    assert(pad.slot == PAK_MEM && status() == 1);

    /* A pak changed after the last command is in a state saved now, as a new
     * one. */
    plugged_pak = PAK_RUMBLE;
    game_controller_look(&pad);
    assert(pad.slot == PAK_RUMBLE && status() == 3);
    plugged_pak = PAK_MEM;
    assert(status() == 3);

    /* What a state holds of a port without its controller. */
    connected = CONT_NONE;
    process_controller_command(&pad, frame);
    assert(pad.slot == PAK_MEM && pad.pak == PAK_NONE);
    connected = CONT_JOYPAD;
}

/* The answer to the status command, or to the reset command. */
static uint8_t slot_after(uint8_t command)
{
    memcpy(frame, "\x01\x03\x00\xff\xff\xff", 6);
    frame[2] = command;
    process_controller_command(&pad, frame);
    assert(frame[1] == 3 && frame[3] == 5 && frame[4] == 0);
    return frame[5];
}

/* 32 zeros and the complement of their CRC. */
static void check_empty_read(void)
{
    unsigned i;

    memcpy(frame, "\x03\x21\x02\x05\x11", 5);
    memset(frame + 5, 0xa5, 33);
    process_controller_command(&pad, frame);
    assert(frame[1] == 0x21);
    for (i = 0; i < 32; ++i) assert(frame[5 + i] == 0);
    assert(frame[37] == 0xff);
}

/* An empty slot is 2 whether or not a pak was ever in it, and a pak that comes
 * back is new once, also across an unplugged controller and a reset. */
static void check_empty_slot(void)
{
    static uint8_t storage[MEMPAK_SIZE];

    init_game_controller(&pad, NULL, is_connected, get_input, NULL, save, storage, NULL, NULL);
    connected = CONT_JOYPAD;

    /* Empty since power-on, however often the game asks. */
    plugged_pak = PAK_NONE;
    poweron_game_controller(&pad);
    assert(slot_after(PIF_CMD_STATUS) == 2 && slot_after(PIF_CMD_STATUS) == 2);
    assert(slot_after(PIF_CMD_RESET) == 2);
    check_empty_read();

    /* Pulled, whether or not the game had asked about the pak before. */
    plugged_pak = PAK_MEM;
    poweron_game_controller(&pad);
    game_controller_look(&pad);
    plugged_pak = PAK_NONE;
    assert(slot_after(PIF_CMD_STATUS) == 2 && slot_after(PIF_CMD_STATUS) == 2);
    check_empty_read();
    /* The reset command is the status command that also centres the stick. */
    assert(slot_after(PIF_CMD_RESET) == 2 && slot_after(PIF_CMD_STATUS) == 2);

    /* Back in: new once. Then out again. */
    plugged_pak = PAK_MEM;
    check_empty_read();
    assert(slot_after(PIF_CMD_STATUS) == 3 && slot_after(PIF_CMD_STATUS) == 1);
    plugged_pak = PAK_NONE;
    assert(slot_after(PIF_CMD_STATUS) == 2);

    /* The controller itself out and in again, with an empty slot. */
    connected = CONT_NONE;
    game_controller_look(&pad);
    connected = CONT_JOYPAD;
    assert(slot_after(PIF_CMD_STATUS) == 2);
    plugged_pak = PAK_MEM;
    assert(slot_after(PIF_CMD_STATUS) == 3);
    connected = CONT_NONE;
    plugged_pak = PAK_NONE;
    game_controller_look(&pad);
    connected = CONT_JOYPAD;
    assert(slot_after(PIF_CMD_STATUS) == 2);

    /* A reset. */
    plugged_pak = PAK_MEM;
    assert(slot_after(PIF_CMD_STATUS) == 3);
    plugged_pak = PAK_NONE;
    assert(slot_after(PIF_CMD_STATUS) == 2);
    poweron_game_controller(&pad);
    assert(slot_after(PIF_CMD_STATUS) == 2);
}

/* What a device does not know it does not answer. */
static void check_unknown_commands(void)
{
    connected = CONT_JOYPAD;
    memcpy(frame, "\x01\x04\x13\xff\xff\xff\xff", 7);
    process_controller_command(&pad, frame);
    assert(frame[1] == 0x44 && frame[3] == 0xff);

    connected = CONT_MOUSE;
    plugged_pak = PAK_MEM;
    memcpy(frame, "\x01\x03\x00\xff\xff\xff", 6);
    process_controller_command(&pad, frame);
    assert(frame[1] == 3 && frame[3] == 2 && frame[4] == 0 && frame[5] == 2);
    memcpy(frame, "\x03\x21\x02\x80\x01", 5);
    process_controller_command(&pad, frame);
    assert(frame[1] == 0x61);
    memcpy(frame, "\x01\x04\x01\xff\xff\xff\xff", 7);
    process_controller_command(&pad, frame);
    assert(frame[1] == 4 && frame[3] == 0x5a);
    connected = CONT_JOYPAD;
}

static unsigned motor_orders;
static enum rumble_action motor_order;

static void order_motor(void *userdata, enum rumble_action action)
{
    (void)userdata;
    ++motor_orders;
    motor_order = action;
}

/* The core knows whether the motor runs, for the savestate. Without its
 * controller, or without power, it does not. */
static void check_motor(void)
{
    static uint8_t storage[MEMPAK_SIZE];
    unsigned way;

    init_game_controller(&pad, NULL, is_connected, get_input, NULL, save, storage, NULL, order_motor);
    plugged_pak = PAK_RUMBLE;
    poweron_game_controller(&pad);
    assert(status() == 1 && !pad.rumblepak.motor && motor_orders == 0);
    for (way = 0; way < 4; ++way)
    {
        const uint8_t on = 1, off = 0;

        rumblepak_write_command(&pad.rumblepak, 0x8000, &on, 1);
        assert(!pad.rumblepak.motor);
        rumblepak_write_command(&pad.rumblepak, 0xc000, &on, 1);
        assert(pad.rumblepak.motor && motor_order == RUMBLE_START);
        switch (way)
        {
            case 0: rumblepak_write_command(&pad.rumblepak, 0xc000, &off, 1); break;
            case 1: plugged_pak = PAK_NONE; game_controller_look(&pad); plugged_pak = PAK_RUMBLE; break;
            case 2: connected = CONT_NONE; game_controller_look(&pad); connected = CONT_JOYPAD; break;
            case 3: poweron_game_controller(&pad); break;
        }
        assert(!pad.rumblepak.motor && motor_order == RUMBLE_STOP && motor_orders == 2 * (way + 1));
        game_controller_look(&pad);
        assert(!pad.rumblepak.motor && motor_orders == 2 * (way + 1));
    }
}

int main(void)
{
    static uint8_t blank[MEMPAK_SIZE];
    uint8_t storage[MEMPAK_SIZE] = {0};
    struct game_controller controller = {0};
    uint8_t cmd[38] = {3, 33, PIF_CMD_PAK_READ, 0, 0};
    unsigned i;

    memset(blank, 0xa5, sizeof(blank));
    format_mempak(blank);
    check_blank_pak(blank);
    check_full_directory_repair();
    check_pak_swap();
    check_unknown_commands();
    check_motor();
    check_empty_slot();
    saves = 0;

    init_game_controller(&controller, NULL, is_connected, NULL,
            NULL, save, storage, NULL, NULL);

    /* A connected controller with an empty slot returns zero data and ~CRC. */
    plugged_pak = PAK_NONE;
    memset(cmd + 5, 0xa5, 33);
    process_controller_command(&controller, cmd);
    for (i = 0; i < 32; ++i) assert(cmd[5 + i] == 0);
    assert(cmd[37] == 0xff);
    assert(!(cmd[1] & 0x80));

    cmd[0] = 35;
    cmd[1] = 1;
    cmd[2] = PIF_CMD_PAK_WRITE;
    process_controller_command(&controller, cmd);
    assert(cmd[37] == 0xff);
    for (i = 0; i < 32; ++i) cmd[5 + i] = (uint8_t)i;
    process_controller_command(&controller, cmd);
    /* CRC-8 polynomial 0x85 of bytes 00..1f is 0x33. */
    assert(cmd[37] == 0xcc);
    assert(saves == 0);

    plugged_pak = PAK_MEM;
    controller.pak = PAK_MEM;
    process_controller_command(&controller, cmd);
    assert(cmd[37] == 0x33);
    assert(saves == 1);
    assert(memcmp(storage, cmd + 5, 32) == 0);
    cmd[0] = 3;
    cmd[1] = 33;
    cmd[2] = PIF_CMD_PAK_READ;
    memset(cmd + 5, 0, 33);
    process_controller_command(&controller, cmd);
    for (i = 0; i < 32; ++i) assert(cmd[5 + i] == i);
    assert(cmd[37] == 0x33);

    plugged_pak = PAK_RUMBLE;
    controller.pak = PAK_RUMBLE;
    cmd[3] = 0x80;
    cmd[4] = 0x01;
    process_controller_command(&controller, cmd);
    for (i = 0; i < 32; ++i) assert(cmd[5 + i] == 0x80);
    assert(cmd[37] == 0xb8);

    connected = CONT_NONE;
    cmd[37] = 0x5a;
    process_controller_command(&controller, cmd);
    assert(cmd[1] & 0x80);
    assert(cmd[37] == 0x5a);
    return 0;
}

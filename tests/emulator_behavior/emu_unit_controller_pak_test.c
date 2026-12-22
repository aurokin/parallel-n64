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

static int is_connected(void *userdata, enum pak_type *pak)
{
    (void)userdata;
    *pak = plugged_pak;
    return connected;
}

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
    for (i = 0x300; i < 0x500; ++i) pak[i] = i & 1 ? 3 : 0;
    for (i = 0; i < 32; ++i) note[i] = (uint8_t)(0x40 + i);
    memcpy(pak + 0x320, note, 32);
    /* The same bytes in a data page are a game's own. */
    for (i = 0x500; i < 0x520; ++i) pak[i] = i & 1 ? 3 : 0;

    init_mempak(&mempak, NULL, save, pak);
    assert(memcmp(pak + 0x320, note, 32) == 0);
    assert(pak[0x501] == 3);
    memset(pak + 0x320, 0, 32);
    check_blank_pak(pak);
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
    cmd[3] = 0x80;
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

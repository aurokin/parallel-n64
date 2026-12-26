/* The 64DD's one-sector buffer and the disk image, driven by the registers a
 * program sets: whatever they hold, only the disk is read and written. In the
 * save the four Controller Paks lie right before the disk. */
#undef NDEBUG
#include <assert.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "dd/dd_controller.h"
#include "dd/dd_disk.h"
#include "dd/dd_rom.h"
#include "main/main.h"
#include "main/rom.h"
#include "main/savestates.h"
#include "main/util.h"
#include "pi/pi_controller.h"
#include "r4300/cp0_private.h"

enum { GUARD = 0x20000, WRITE_TRACK = 0, READ_TRACK = 1 };

uint32_t g_cp0_regs[CP0_REGS_COUNT];
void cp0_update_count(void) { }
void check_interrupt(void) { }
void DebugMessage(int level, const char *message, ...) { (void)level; (void)message; }

unsigned char *g_rom;
rom_params ROM_PARAMS;
m64p_rom_header ROM_HEADER;
int g_DDMemHasBeenBSwapped;
int dd_bm_reset_hold;
char *trim(char *str) { return str; }

static struct dd_controller dd;
static uint8_t *memory;

static void seek(uint32_t track, int mode)
{
   dd.regs[ASIC_CUR_TK] = track << 16;
   dd_bm_mode_read = mode;
   dd_set_zone_and_track_offset(&dd);
}

static void sector(unsigned number, unsigned length)
{
   dd.regs[ASIC_CUR_SECTOR]  = number << 16;
   dd.regs[ASIC_HOST_SECBYTE] = (length - 1) << 16;
}

static void check_round_trip(void)
{
   uint8_t written[232];
   unsigned i;

   CUR_BLOCK = 0;
   seek(3, WRITE_TRACK);
   for (i = 0; i < sizeof(written); ++i)
      dd.sec_buf[i ^ 3] = written[i] = (uint8_t)(i * 7 + 1);
   /* The buffer is written when the drive has reached the next sector. */
   sector(5, sizeof(written));
   dd_write_sector(&dd);
   assert(memcmp(g_dd_disk + (3 * 2 * 85 + 4) * 232, written, sizeof(written)) == 0);

   memset(dd.sec_buf, 0, sizeof(dd.sec_buf));
   seek(3, READ_TRACK);
   sector(4, sizeof(written));
   dd_read_sector(&dd);
   for (i = 0; i < sizeof(written); ++i)
      assert(dd.sec_buf[i ^ 3] == written[i]);
}

/* Another session: the drive is off its track, in the other mode and block. */
static void save_and_load(void)
{
   uint8_t payload[SAVESTATE_DD_PAYLOAD + 1];
   const struct dd_controller saved = dd;

   dd_bm_reset_hold = 1;
   payload[SAVESTATE_DD_PAYLOAD] = 0xa5;
   dd_save_state(&dd, payload);
   assert(payload[SAVESTATE_DD_PAYLOAD] == 0xa5);
   memset(&dd, 0, sizeof(dd));
   CUR_BLOCK = !CUR_BLOCK;
   seek(0x500, READ_TRACK);
   dd_bm_reset_hold = 0;
   dd_load_state(&dd, payload);
   assert(memcmp(dd.regs, saved.regs, sizeof(dd.regs)) == 0 && dd_bm_reset_hold == 1);
}

/* Two blocks in one transfer: the program fills the buffer, the drive takes it
 * at the next step, and every sector lands in its own block, the last too, also
 * when a state is saved and loaded on the way. */
static void check_two_blocks(unsigned saved_at)
{
   enum { START = 0x80000000, NEXT_BLOCK = 0x01000000, SECTORS = 2 * 85 };
   const uint8_t *disk = g_dd_disk + 5 * SECTORS * 232;
   unsigned i;

   seek(5, WRITE_TRACK);
   sector(0, 232);
   dd.regs[ASIC_BM_STATUS_CTL] = START | NEXT_BLOCK;
   dd_update_bm(&dd);
   for (i = 0; i < SECTORS; ++i)
   {
      memset(dd.sec_buf, (int)i + 1, sizeof(dd.sec_buf));
      if (i == saved_at)
         save_and_load();
      dd_update_bm(&dd);
   }
   assert(!(dd.regs[ASIC_BM_STATUS_CTL] & (START | NEXT_BLOCK)));
   for (i = 0; i < SECTORS * 232; ++i)
      assert(disk[i] == i / 232 + 1);
}

static void check_bounds(void)
{
   static const uint32_t tracks[] = { 0, 0x425 + 113, 0xfff, 0x1000, 0x1000 | (0x425 + 113), 0x1fff };
   static const unsigned sectors[] = { 0, 1, 85, 0x59, 0x5a, 0x5a + 85, 0xff };
   struct { uint8_t before[64]; struct dd_controller dd; uint8_t after[0x10000]; } box;
   size_t i, t, s;

   memset(&box, 0xa5, sizeof(box));
   memset(memory, 0xa5, GUARD);
   memset(memory + GUARD + MAME_FORMAT_DUMP_SIZE, 0xa5, GUARD);
   for (t = 0; t < sizeof(tracks) / sizeof(tracks[0]); ++t)
      for (s = 0; s < sizeof(sectors) / sizeof(sectors[0]); ++s)
         for (CUR_BLOCK = 0; CUR_BLOCK < 2; ++CUR_BLOCK)
         {
            memset(&box.dd, 0, sizeof(box.dd));
            box.dd.regs[ASIC_CUR_TK] = tracks[t] << 16;
            box.dd.regs[ASIC_CUR_SECTOR] = sectors[s] << 16;
            box.dd.regs[ASIC_HOST_SECBYTE] = 0xffff0000;
            dd_set_zone_and_track_offset(&box.dd);
            dd_write_sector(&box.dd);
            dd_read_sector(&box.dd);
         }
   for (i = 0; i < GUARD; ++i)
      assert(memory[i] == 0xa5 && memory[GUARD + MAME_FORMAT_DUMP_SIZE + i] == 0xa5);
   for (i = 0; i < sizeof(box.after); ++i)
      assert(box.after[i] == 0xa5);
}

static void check_damaged_image(void)
{
   uint8_t *image = calloc(1, SDK_FORMAT_DUMP_SIZE);

   assert(image);
   /* Its system data names no bad track: the last zone runs past the image. */
   image[5] = 0x10;
   assert(open_dd_disk(image, SDK_FORMAT_DUMP_SIZE) == M64ERR_SUCCESS);
   image[5] = 0x1f;
   assert(open_dd_disk(image, SDK_FORMAT_DUMP_SIZE) != M64ERR_SUCCESS);
   free(image);
}

/* A drive ROM shorter than its 4 MiB window, and not a whole number of words. */
static void check_short_drive_rom(void)
{
   static struct pi_controller pi;
   static uint8_t image[4099] = { 0x27, 0x80, 0x40, 0x07 };
   uint32_t value = 0;

   image[4094] = 0x12;
   assert(open_ddrom(image, sizeof(image)) == M64ERR_SUCCESS);
   assert(g_ddrom_size == 4096 && g_ddrom[0] == 0x80 && g_ddrom[4095] == 0x12);
   init_dd_rom(&pi.dd_rom, g_ddrom, g_ddrom_size);
   assert(read_dd_ipl(&pi, 0x06000ffc, &value) == 0 && value != 0);
   assert(read_dd_ipl(&pi, 0x06001000, &value) == 0 && value == 0);
   assert(close_ddrom() == M64ERR_SUCCESS);
}

/* Automatic paks and the clock follow the cartridge, if there is one. */
static void check_disk_after_a_cartridge(void)
{
   static const uint8_t image[4096] = { 0x80, 0x27, 0x07, 0x40 };
   static unsigned char cartridge[1];

   ROM_PARAMS.title_pak = TITLE_PAK_MEMORY;
   ROM_PARAMS.has_clock = 1;
   g_rom = cartridge;
   assert(open_ddrom(image, sizeof(image)) == M64ERR_SUCCESS && close_ddrom() == M64ERR_SUCCESS);
   assert(ROM_PARAMS.title_pak == TITLE_PAK_MEMORY && ROM_PARAMS.has_clock);
   g_rom = NULL;
   assert(open_ddrom(image, sizeof(image)) == M64ERR_SUCCESS && close_ddrom() == M64ERR_SUCCESS);
   assert(ROM_PARAMS.title_pak == TITLE_PAK_NONE && !ROM_PARAMS.has_clock);
}

int main(void)
{
   check_short_drive_rom();
   check_disk_after_a_cartridge();
   memory = calloc(1, MAME_FORMAT_DUMP_SIZE + 2 * GUARD);
   assert(memory);
   g_dd_disk      = memory + GUARD;
   g_dd_disk_size = MAME_FORMAT_DUMP_SIZE;
   check_round_trip();
   check_two_blocks(~0u);
   memset(g_dd_disk, 0, MAME_FORMAT_DUMP_SIZE);
   check_two_blocks(130);
   check_bounds();
   check_damaged_image();
   free(memory);
   return 0;
}

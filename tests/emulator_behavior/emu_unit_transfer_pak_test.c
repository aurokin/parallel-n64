/* The Transfer Pak as a game drives it: 32-byte blocks at 0x8000 (pak power),
 * 0xA000 (which 16 KiB of the cartridge the window shows), 0xB000 (cartridge
 * power and status) and 0xC000 (the window), with the cartridge's mapper
 * behind it. */
#undef NDEBUG
#include <assert.h>
#include <stdint.h>
#include <string.h>

#include "si/transferpak.h"

enum { BLOCK = 32, ROM_SIZE = 0x200000 };

static uint8_t rom[ROM_SIZE], ram[GB_CART_MAX_SAVE];
static struct transferpak pak;

void DebugMessage(int level, const char *message, ...) { (void)level; (void)message; }

static void set(uint16_t address, uint8_t value)
{
   uint8_t block[BLOCK];
   memset(block, value, sizeof(block));
   transferpak_write_command(&pak, address, block, sizeof(block));
}

static uint8_t get(uint16_t address)
{
   uint8_t block[BLOCK];
   memset(block, 0x5a, sizeof(block));
   transferpak_read_command(&pak, address, block, sizeof(block));
   return block[0];
}

/* The cartridge's own addresses, through the window. */
static uint16_t window(uint16_t address)
{
   set(0xa000, address >> 14);
   return 0xc000 | (address & 0x3fff);
}
static void gb_set(uint16_t address, uint8_t value) { set(window(address), value); }
static uint8_t gb_get(uint16_t address) { return get(window(address)); }

/* Every ROM bank holds its number at offset 0x1000. */
static void insert(uint8_t type, uint8_t ram_code)
{
   size_t bank;

   memset(rom, 0, sizeof(rom));
   memset(ram, 0xff, sizeof(ram));
   for (bank = 0; bank < ROM_SIZE / 0x4000; ++bank)
      memset(rom + bank * 0x4000 + 0x1000, (int)bank, BLOCK);
   rom[0x147] = type;
   rom[0x149] = ram_code;
   assert(init_gb_cart(&pak.gb_cart, rom, sizeof(rom), ram) == 0);
   poweron_transferpak(&pak);
   set(0x8000, 0x84);
   set(0xb000, 1);
}

static void check_power(void)
{
   insert(0x13, 3);
   poweron_transferpak(&pak);
   assert(get(0x8000) == 0x00);
   assert(gb_get(0x5000) == 0x00);

   set(0x8000, 0x84);
   assert(get(0x8000) == 0x84);
   assert(get(0xb000) == 0x80);
   assert(gb_get(0x5000) == 0x00);

   /* On: the status shows the reset once, then a cartridge that is ready. */
   set(0xb000, 1);
   assert(get(0xb000) == 0x8d);
   assert(get(0xb000) == 0x89);
   assert(get(0xb000) == 0x89);
   gb_set(0x2000, 9);
   assert(gb_get(0x5000) == 9);

   /* Off, and on again with the mapper back at its first bank. */
   set(0xb000, 0);
   assert(!(get(0xb000) & 1));
   assert(gb_get(0x5000) == 0x00);
   set(0xb000, 1);
   assert(gb_get(0x5000) == 1);

   set(0x8000, 0xfe);
   assert(get(0x8000) == 0x00);
}

static void check_ram(unsigned banks)
{
   unsigned bank;

   gb_set(0x0000, 0x0a);
   for (bank = 0; bank < banks; ++bank)
   {
      gb_set(0x4000, bank);
      gb_set(0xa020, 0x40 + bank);
   }
   for (bank = 0; bank < banks; ++bank)
   {
      gb_set(0x4000, bank);
      assert(gb_get(0xa020) == 0x40 + bank);
      assert(ram[bank * 0x2000 + 0x20] == 0x40 + bank);
   }
   /* Locked RAM neither answers nor takes a write. */
   gb_set(0x0000, 0);
   assert(gb_get(0xa020) == 0xff);
   gb_set(0xa020, 0x77);
   assert(ram[(banks - 1) * 0x2000 + 0x20] == 0x40 + banks - 1);
}

static void check_mappers(void)
{
   /* MBC3, Gold and Silver's: seven bits of ROM bank, and 0 means 1. */
   insert(0x10, 3);
   assert(pak.gb_cart.ram_size == 0x8000);
   gb_set(0x2000, 0x7f);
   assert(gb_get(0x5000) == 0x7f);
   gb_set(0x2000, 0);
   assert(gb_get(0x5000) == 1);
   assert(gb_get(0x1000) == 0);
   check_ram(4);

   /* MBC5, Yellow's: nine bits, and bank 0 is bank 0. */
   insert(0x1b, 4);
   gb_set(0x2000, 0x45);
   assert(gb_get(0x5000) == 0x45);
   gb_set(0x2000, 0);
   assert(gb_get(0x5000) == 0);
   check_ram(16);

   /* MBC1: five bits, two more shared with the RAM bank. */
   insert(0x03, 3);
   gb_set(0x2000, 0x12);
   gb_set(0x4000, 1);
   assert(gb_get(0x5000) == 0x32);
   gb_set(0x2000, 0);
   assert(gb_get(0x5000) == 0x21);
   gb_set(0x6000, 1);
   check_ram(4);

   /* No mapper: writes to ROM change nothing. */
   insert(0x00, 0);
   gb_set(0x2000, 9);
   assert(gb_get(0x5000) == 1);
   assert(gb_get(0xa020) == 0xff);
}

static void check_small_mappers(void)
{
   /* MBC3's larger board: eight banks. */
   insert(0x10, 5);
   check_ram(8);

   /* MBC2: address bit 8 tells its registers apart; 512 half bytes. */
   insert(0x06, 0);
   assert(gb_cart_save_size(&pak.gb_cart) == 0x200);
   gb_set(0x2100, 0x1f);
   assert(gb_get(0x5000) == 0x0f);
   gb_set(0x2100, 0);
   assert(gb_get(0x5000) == 1);
   gb_set(0xa020, 0x05);
   assert(gb_get(0xa020) == 0xff);
   gb_set(0x0000, 0x0a);
   gb_set(0xa020, 0x35);
   assert(gb_get(0xa020) == 0xf5 && gb_get(0xa220) == 0xf5);

   /* HuC1: RAM is always on, unless the infrared port is selected. */
   insert(0xff, 3);
   gb_set(0x2000, 0x3f);
   assert(gb_get(0x5000) == 0x3f);
   gb_set(0x4000, 2);
   gb_set(0xa020, 0x61);
   assert(ram[0x4020] == 0x61);
   gb_set(0x0000, 0x0e);
   assert(gb_get(0xa020) == 0xc0);
   gb_set(0xa020, 1);
   gb_set(0x0000, 0);
   assert(gb_get(0xa020) == 0x61);

   /* HuC3: 10 opens RAM, 0 write-protects it. */
   insert(0xfe, 3);
   gb_set(0x0000, 0x0a);
   gb_set(0x4000, 3);
   gb_set(0xa020, 0x62);
   gb_set(0x0000, 0);
   gb_set(0xa020, 0x63);
   assert(gb_get(0xa020) == 0x62 && ram[0x6020] == 0x62);
   gb_set(0x0000, 0x0b);
   gb_set(0xa020, 0x64);
   assert(gb_get(0xa020) == 0xff && ram[0x6020] == 0x62);
}

static uint64_t now;
static uint64_t host_time(void) { return now; }

static uint8_t clock_reg(uint8_t reg)
{
   gb_set(0x4000, reg);
   return gb_get(0xa000);
}

static void latch(void)
{
   gb_set(0x6000, 0);
   gb_set(0x6000, 1);
}

static void set_clock_reg(uint8_t reg, uint8_t value)
{
   gb_set(0x4000, reg);
   gb_set(0xa000, value);
}

static void check_clock(void)
{
   uint8_t saved[GB_CLOCK_SIZE];

   insert(0x10, 3);
   pak.gb_cart.host_time = host_time;
   assert(gb_cart_save_size(&pak.gb_cart) == 0x8000 + GB_CLOCK_SIZE);
   now = 1000000;
   assert(clock_reg(0x08) == 0xff);      /* locked, as the RAM is */
   gb_set(0x0000, 0x0a);

   /* A save without a clock starts one at 0. The program sees latched time. */
   latch();
   now += 86400 + 2 * 3600 + 3 * 60 + 4;
   assert(clock_reg(0x08) == 0);
   latch();
   assert(clock_reg(0x08) == 4 && clock_reg(0x09) == 3 && clock_reg(0x0a) == 2);
   assert(clock_reg(0x0b) == 1 && clock_reg(0x0c) == 0);

   /* Stopped, it takes the time it is given and keeps it. */
   set_clock_reg(0x0c, 0x41);
   set_clock_reg(0x0b, 0xff);
   set_clock_reg(0x0a, 23);
   set_clock_reg(0x09, 59);
   set_clock_reg(0x08, 58);
   now += 500;
   latch();
   assert(clock_reg(0x08) == 58 && clock_reg(0x0c) == 0x41);

   /* It runs on while the emulator is closed; day 511 is followed by day 0
    * with the carry set, which stays until the program clears it. */
   set_clock_reg(0x0c, 0x01);
   memcpy(saved, ram + 0x8000, sizeof(saved));
   insert(0x10, 3);
   memcpy(ram + 0x8000, saved, sizeof(saved));
   pak.gb_cart.host_time = host_time;
   gb_set(0x0000, 0x0a);
   now += 3;
   latch();
   assert(clock_reg(0x08) == 1 && clock_reg(0x0a) == 0 && clock_reg(0x0b) == 0);
   assert(clock_reg(0x0c) == 0x80);

   /* The host's clock set back does not turn it back. */
   now -= 5000;
   latch();
   assert(clock_reg(0x08) == 1);
   now += 2;
   latch();
   assert(clock_reg(0x08) == 3);

   /* A save from an older emulator has only 32 bits of the host's time. */
   memset(ram + 0x8000 + GB_CLOCK_SIZE - 4, 0xff, 4);
   now += 10;
   latch();
   assert(clock_reg(0x08) == 13);

   /* The RAM is untouched by all of it. */
   assert(ram[0] == 0xff);
}

static void check_unsupported(void)
{
   rom[0x147] = 0xfc;
   assert(init_gb_cart(&pak.gb_cart, rom, sizeof(rom), ram) != 0);
   assert(pak.gb_cart.rom == NULL);
   rom[0x147] = 0x10;
   assert(init_gb_cart(&pak.gb_cart, rom, 0x100, ram) != 0);
}

int main(void)
{
   check_power();
   check_mappers();
   check_small_mappers();
   check_clock();
   check_unsupported();
   return 0;
}

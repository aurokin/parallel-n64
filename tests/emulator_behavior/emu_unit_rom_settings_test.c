/* Synthetic headers exercise the real loader without copyrighted ROM data. */
#undef NDEBUG
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "../../mupen64plus-core/src/main/rom.c"
#include "si/eeprom.h"

unsigned int count_per_op;
int g_MemHasBeenBSwapped, g_delay_si;
void DebugMessage(int level, const char *message, ...) { (void)level; (void)message; }

static void put_be32(unsigned char *out, uint32_t value)
{
   out[0] = value >> 24; out[1] = value >> 16; out[2] = value >> 8; out[3] = value;
}

static void expect_header(const char *code, unsigned revision, uint64_t crc,
      unsigned save, unsigned cpop, unsigned disableextramem, unsigned order)
{
   unsigned char rom[4096] = {0x80, 0x37, 0x12, 0x40};
   unsigned i;
   put_be32(rom + 0x10, crc >> 32);
   put_be32(rom + 0x14, crc);
   memcpy(rom + 0x20, "SYNTHETIC SETTINGS  ", 20);
   memcpy(rom + 0x3b, code, 4);
   rom[0x3f] = revision;
   if (order)
      for (i = 0; i < sizeof(rom); i += order)
      {
         unsigned j;
         for (j = 0; j < order / 2; ++j)
         {
            unsigned char byte = rom[i + j];
            rom[i + j] = rom[i + order - 1 - j];
            rom[i + order - 1 - j] = byte;
         }
      }
   assert(open_rom(rom, sizeof(rom)) == M64ERR_SUCCESS);
   assert(ROM_SETTINGS.savetype == save);
   assert(count_per_op == cpop);
   assert(ROM_PARAMS.disableextramem == disableextramem);
   assert(strlen(ROM_SETTINGS.MD5) == 32);
   assert(close_rom() == M64ERR_SUCCESS);
}

/* An image that ends inside a word: the core keeps whole words, so the last
 * one is completed with zeroes. Swapping the other byte orders used to run
 * past the copy. */
static void expect_odd_size(unsigned size, unsigned order)
{
   static const unsigned char magic[3][4] = {
      { 0x80, 0x37, 0x12, 0x40 }, { 0x37, 0x80, 0x40, 0x12 }, { 0x40, 0x12, 0x37, 0x80 } };
   unsigned char rom[4096 + 4];
   unsigned i;
   memset(rom, 0xee, sizeof(rom));
   memcpy(rom, magic[order / 2], 4);
   for (i = 4096; i < size; ++i)
      rom[i] = (unsigned char)(i - 4095);
   assert(open_rom(rom, size) == M64ERR_SUCCESS);
   assert(g_rom_size == 4100);
   for (i = 0; i < 4; ++i)
   {
      const unsigned from = order ? i ^ (order - 1) : i;
      assert(g_rom[4096 + i] == (from < size - 4096 ? from + 1 : 0));
   }
   assert(close_rom() == M64ERR_SUCCESS);
}

/* Opens a synthetic ROM with this cartridge ID; what the title tables gave it
 * stays in ROM_PARAMS. */
static void open_header(const char *code)
{
   unsigned char rom[4096] = {0x80, 0x37, 0x12, 0x40};
   put_be32(rom + 0x10, 0x12345678);
   put_be32(rom + 0x14, 0x9ABCDEF0);
   memcpy(rom + 0x3b, code, 4);
   assert(open_rom(rom, sizeof(rom)) == M64ERR_SUCCESS);
   assert(close_rom() == M64ERR_SUCCESS);
}

static void expect_md5(const char *md5, unsigned save, unsigned cpop, unsigned disableextramem)
{
   md5_byte_t digest[16];
   struct romdatabase_settings result;
   assert(parse_hex(md5, digest, sizeof(digest)));
   /* MD5 wins even when a conflicting known CRC is supplied (Robopon). */
   assert(romdatabase_lookup(digest, 0x272B690FAD0A7A77ULL, &result));
   assert(result.settings.savetype == save);
   assert(result.countperop == cpop);
   assert(result.disableextramem == disableextramem);
   assert(result.settings.goodname[0]);
}

static unsigned eeprom_saves;
static void count_save(void *user_data) { (void)user_data; ++eeprom_saves; }

static void expect_eeprom(void)
{
   uint8_t storage[0x800] = {0}, cmd[13] = {0};
   struct eeprom eeprom;
   init_eeprom(&eeprom, NULL, NULL, storage, 0, 0);
   eeprom_status_command(&eeprom, cmd); assert(cmd[1] == 0x80);
   cmd[1] = 8; eeprom_read_command(&eeprom, cmd); assert(cmd[1] == 0x88);
   cmd[1] = 1; eeprom_write_command(&eeprom, cmd); assert(cmd[1] == 0x81);
   init_eeprom(&eeprom, NULL, NULL, storage, 0x800, 0xc000);
   cmd[1] = 3; eeprom_status_command(&eeprom, cmd);
   assert(cmd[1] == 3 && cmd[3] == 0 && cmd[4] == 0xc0);
   init_eeprom(&eeprom, NULL, NULL, storage, 0x200, 0x8000);
   cmd[1] = 3; eeprom_status_command(&eeprom, cmd);
   assert(cmd[1] == 3 && cmd[4] == 0x80);
   /* The small chip knows 64 blocks: 65 is 1 again. A write is answered. */
   eeprom.save = count_save;
   memcpy(cmd, "\x0a\x01\x05\x41SAVEDATA\xff", 13);
   eeprom_write_command(&eeprom, cmd);
   assert(cmd[1] == 1 && cmd[12] == 0 && eeprom_saves == 1);
   assert(memcmp(storage + 8, "SAVEDATA", 8) == 0);
   memcpy(cmd, "\x02\x08\x04\x01\0\0\0\0\0\0\0\0", 12);
   eeprom_read_command(&eeprom, cmd);
   assert(memcmp(cmd + 4, "SAVEDATA", 8) == 0);
}

static void expect_legacy_eeprom(void)
{
   uint8_t storage[0x800];
   memset(storage, 0xff, sizeof(storage));
   assert(eeprom_size_with_legacy_save(0, storage) == 0);
   assert(eeprom_size_with_legacy_save(0x200, storage) == 0x200);
   assert(eeprom_size_with_legacy_save(0x800, storage) == 0x800);
   storage[0x1ff] = 0;
   assert(eeprom_size_with_legacy_save(0, storage) == 0x200);
   storage[0x200] = 0;
   assert(eeprom_size_with_legacy_save(0, storage) == 0x800);
   assert(eeprom_size_with_legacy_save(0x200, storage) == 0x200);
   memset(storage, 0xff, sizeof(storage));
   storage[0x7ff] = 0;
   assert(eeprom_size_with_legacy_save(0, storage) == 0x800);
}

int main(void)
{
   unsigned size, order;
   for (size = 4097; size < 4100; ++size)
      for (order = 0; order <= 4; order += 2)
         expect_odd_size(size, order);

   struct romdatabase_settings result;
   /* Known catalog MD5s, including missing CRC revisions and RefMD5 inheritance. */
   expect_md5("21954E4E404D9E87DBDB87DD309F3E94", EEPROM_16KB, 1, 0); /* Excitebike Rev1 */
   expect_md5("B42F62483F7CA2AAC5AF911175463DB8", EEPROM_4KB, 1, 0); /* Kiwame Rev1 */
   expect_md5("444F70A655AC89CA900F6FAFAF926B16", EEPROM_16KB, 2, 0); /* Robopon */
   expect_md5("115118DD5E0F02D82BA1BF070A7B78F1", EEPROM_16KB, 2, 0); /* Custom Robo V2 */
   expect_md5("464211ABB602EE1005974D2D835A3BCF", NONE, 2, 1); /* Iggy's */
   expect_md5("FB19AFD5E8C49978E6E6AE3622E0498A", NONE, 1, 0); /* Bottom of the 9th */
   expect_md5("8595BA0A0D2EA73944228BDED4A969AD", FLASH_RAM, 1, 0); /* PM translation RefMD5 */
   {
      md5_byte_t digest[16];
      assert(parse_hex("8D3D9F294B6E174BC7B1D2FD1C727530", digest, 16));
      assert(romdatabase_lookup(digest, 0, &result));
      assert(!strcmp(result.settings.goodname, "64DD IPL (JPN)"));
   }

   /* Real CRC fallback and cartridge fallback both survive byte order conversion. */
   expect_header("NMXE", 1, 0xF9D411E37CB29BC0ULL, EEPROM_16KB, 1, 0, 0);
   expect_header("NKMJ", 1, 0x0AE2B37CFBC174F0ULL, EEPROM_4KB, 1, 0, 2);
   expect_header("NR7J", 0, 0x272B690FAD0A7A77ULL, EEPROM_16KB, 2, 0, 4);
   expect_header("NCZJ", 0, 0x079501B9AB0232ABULL, EEPROM_16KB, 2, 0, 0);
   expect_header("NMXE", 3, 0x123456789ABCDEF0ULL, EEPROM_16KB, 1, 0, 2);
   expect_header("NKMJ", 2, 0x123456789ABCDEF0ULL, EEPROM_4KB, 1, 0, 4);
   expect_header("NBOE", 0, 0x123456789ABCDEF0ULL, EEPROM_4KB, 1, 0, 0);
   expect_header("NK4J", 1, 0x123456789ABCDEF0ULL, SRAM, 2, 0, 0);
   expect_header("NK4J", 2, 0x123456789ABCDEF0ULL, EEPROM_16KB, 2, 0, 0);
   expect_header("CDZJ", 0, 0x123456789ABCDEF0ULL, SRAM_96KB, 2, 0, 0);
   expect_header("NWRJ", 1, 0x123456789ABCDEF0ULL, EEPROM_4KB, 2, 0, 0);
   expect_header("NWRJ", 2, 0x123456789ABCDEF0ULL, EEPROM_4KB, 3, 0, 0);
   /* Donkey Kong 64, every retail region, has the field floor for graphics
    * tasks; Dinosaur Planet and a title opened later do not. */
   expect_header("NDOE", 0, 0xEC58EABFAD7C7169ULL, EEPROM_16KB, 1, 0, 0);
   assert(ROM_PARAMS.rdp_field_floor);
   expect_header("NDOP", 0, 0x11936D8C6F2C4B43ULL, EEPROM_16KB, 1, 0, 0);
   assert(ROM_PARAMS.rdp_field_floor);
   expect_header("NDOJ", 0, 0x053C89A7A5064302ULL, EEPROM_16KB, 1, 0, 0);
   assert(ROM_PARAMS.rdp_field_floor);
   expect_header("NDPE", 0, 0x123456789ABCDEF0ULL, FLASH_RAM, 2, 0, 0);
   assert(!ROM_PARAMS.rdp_field_floor);
   /* The ID of Majora's Mask on an image no table knows may be a hack that
    * saves to SRAM; a game itself is known. */
   expect_header("NZSE", 0, 0x123456789ABCDEF0ULL, FLASH_RAM, 2, 0, 0);
   assert(!ROM_PARAMS.save_chip_known);
   expect_header("NMQE", 0, 0x65EEE53AED7D733CULL, FLASH_RAM, 1, 0, 0); /* Paper Mario */
   assert(ROM_PARAMS.save_chip_known);
   /* Images that share a cartridge ID with a title that has another chip. */
   expect_header("NDPE", 0, 0x0DD4ABABB5A2A91EULL, EEPROM_16KB, 2, 0, 0);
   expect_header("NGEE", 0, 0xBE0052C32CA8CFB2ULL, EEPROM_16KB, 2, 0, 0);
   assert(ROM_PARAMS.save_chip_known);
   expect_header("NAFJ", 0, 0x123456789ABCDEF0ULL, FLASH_RAM, 2, 0, 0);
   assert(ROM_PARAMS.has_clock);
   /* The pak plugged in when the player does not say: a save comes before a
    * shake, and a game whose cartridge saves needs no Controller Pak. */
   expect_header("NFSJ", 0, 0x123456789ABCDEF1ULL, EEPROM_4KB, 2, 0, 0); /* Famista 64: saves only to a pak */
   assert(ROM_PARAMS.title_pak == TITLE_PAK_MEMORY);
   expect_header("NRGE", 0, 0x0C02B3C59E2511B8ULL, NONE, 2, 0, 0); /* Rugrats - Scavenger Hunt: so says its manual */
   assert(ROM_PARAMS.title_pak == TITLE_PAK_MEMORY);
   expect_header("NMXE", 1, 0xF9D411E37CB29BC0ULL, EEPROM_16KB, 1, 0, 0); /* Excitebike 64 */
   assert(ROM_PARAMS.title_pak == TITLE_PAK_RUMBLE);
   expect_header("NZZE", 0, 0x123456789ABCDEF0ULL, EEPROM_4KB, 2, 0, 0);
   assert(ROM_PARAMS.title_pak == TITLE_PAK_MEMORY);
   expect_header("NKMJ", 1, 0x0AE2B37CFBC174F0ULL, EEPROM_4KB, 1, 0, 2); /* Pro Mahjong Kiwame 64: saves only to a pak */
   assert(ROM_PARAMS.title_pak == TITLE_PAK_MEMORY);
   expect_header("NMGE", 0, 0x28768D6DB379976CULL, EEPROM_4KB, 2, 0, 0); /* Monaco Grand Prix saves its games to the pak */
   assert(ROM_PARAMS.title_pak == TITLE_PAK_MEMORY);
   expect_header("NEDE", 0x31, 0x123456789ABCDEF0ULL, SRAM, 2, 0, 0);
   assert(ROM_PARAMS.title_pak == TITLE_PAK_NONE);
   /* A title with its own charge at full speed keeps today's for N64 speed; a
    * title opened later does not inherit it. */
   expect_header("NPDJ", 0, 0x123456789ABCDEF0ULL, EEPROM_16KB, 2, 0, 0);
   assert(ROM_PARAMS.full_speed_half_counts == 2);
   expect_header("NSUP", 0, 0x123456789ABCDEF0ULL, EEPROM_4KB, 2, 0, 0);
   assert(ROM_PARAMS.special_rom == ROCKET_ROBOT);
   open_header("NSJJ"); /* J.League Tactics Soccer */
   assert(ROM_PARAMS.special_rom == CARTRIDGE_BUS_TIME);
   open_header("NMHJ"); /* Mahjong Hourouki Classic */
   assert(ROM_PARAMS.special_rom == CARTRIDGE_BUS_TIME);
   /* Penny Racers, in every region it was measured in. */
   expect_header("NCRE", 0, 0x123456789ABCDEF0ULL, EEPROM_4KB, 2, 0, 0);
   assert(ROM_PARAMS.full_speed_half_counts == 2);
   expect_header("NCRP", 0, 0x123456789ABCDEF0ULL, EEPROM_4KB, 2, 0, 0);
   assert(ROM_PARAMS.full_speed_half_counts == 2);
   expect_header("NCRJ", 0, 0x123456789ABCDEF0ULL, EEPROM_4KB, 2, 0, 0);
   assert(ROM_PARAMS.full_speed_half_counts == 2);
   /* Both releases of Pro Mahjong Kiwame 64 race a display list at one tick. */
   expect_header("NKMJ", 0, 0x123456789ABCDEF0ULL, EEPROM_4KB, 1, 0, 0);
   assert(ROM_PARAMS.full_speed_half_counts == 1);
   /* A title without an entry gets the default, known by its save chip row or only by
    * the database; one charged less already keeps that. */
   open_header("NPWE"); /* Pilotwings 64: three ticks at N64 speed */
   assert(ROM_PARAMS.full_speed_half_counts == 2);
   expect_header("NROE", 0, 0xF050746C247B820BULL, NONE, 3, 0, 0); /* Road Rash 64 */
   assert(ROM_PARAMS.full_speed_half_counts == 2);
   /* Homebrew and unknown images are not charged less. */
   open_header("ZZZE");
   assert(ROM_PARAMS.full_speed_half_counts == 0);
   open_header("NMAE");
   assert(ROM_PARAMS.full_speed_half_counts == 0);
   /* Nor is what the database lists beside the games. */
   {
      static const uint64_t other[] = {
         0xE87D098B4C70341CULL, /* Neon64 V1.0 (PD) */
         0x549EA1B0F666F794ULL, /* CD64 BIOS Direct-Upgrade V1.08 */
      };
      for (size_t i = 0; i < sizeof(other) / sizeof(other[0]); i++)
      {
         assert(romdatabase_lookup(NULL, other[i], &result));
         expect_header("\0\0\0\0", 0, other[i], result.settings.savetype, 2, 0, 0);
         assert(ROM_PARAMS.full_speed_half_counts == 0);
      }
   }
   /* A title that stops or runs too fast with the default keeps its own charge. */
   open_header("NXFE");
   assert(ROM_PARAMS.full_speed_half_counts == 6);
   open_header("N7IE");
   assert(ROM_PARAMS.full_speed_half_counts == 4);
   open_header("N9CP");
   assert(ROM_PARAMS.full_speed_half_counts == 4);
   expect_header("NBOE", 0, 0x123456789ABCDEF0ULL, EEPROM_4KB, 1, 0, 0);
   assert(ROM_PARAMS.full_speed_half_counts == 0);
   assert(ROM_PARAMS.special_rom == NORMAL_ROM);
   /* Drawing takes time at full speed for the releases that need it, and for no
    * other region of them; a title opened later does not inherit it. */
   {
      static const char timed[][5] = { "NJQE", "NJQP", "NKEE", "NKEJ", "NKEP", "NMAJ" };
      /* NGE and NPD: smooth play is right for these, and must stay. NTJ has a
       * change of its own program instead (title_code.c). */
      static const char plain[][5] = { "NMAE", "NGEE", "NPDE", "NTJE", "NTJP" };
      for (size_t i = 0; i < sizeof(timed) / sizeof(timed[0]); i++)
      {
         open_header(timed[i]);
         assert(ROM_PARAMS.full_speed_rdp_time);
         assert(ROM_PARAMS.full_speed_half_counts == (strncmp(timed[i], "NKE", 3) ? 0 : 4));
         assert(!ROM_PARAMS.rdp_field_floor);
      }
      for (size_t i = 0; i < sizeof(plain) / sizeof(plain[0]); i++)
      {
         open_header(plain[i]);
         assert(!ROM_PARAMS.full_speed_rdp_time);
      }
   }
   /* Conflicting catalog entries must not replace cartridge save/timing rows. */
   assert(romdatabase_lookup(NULL, 0x34AEB154A4253B86ULL, &result));
   assert(result.countperop == 2); /* Conker translation inherits the catalog default. */
   /* Conker has no timing row on purpose: charged more, it falls behind a console. */
   expect_header("NFUE", 0, 0x34AEB154A4253B86ULL, EEPROM_16KB, 2, 0, 0);
   expect_header("NKIE", 1, 0x9E8FCDFA49F5652BULL, EEPROM_4KB, 1, 0, 0);
   expect_header("NIJE", 0, 0xAF9DCC151A723D88ULL, EEPROM_4KB, 1, 0, 0);
   assert(romdatabase_lookup(NULL, 0x0A1667C7293346A6ULL, &result));
   assert(result.countperop == 4);
   expect_header("NXFP", 0, 0x0A1667C7293346A6ULL, NONE, 3, 0, 0);
   /* Deliberately conflicting Robopon CRC: catalog fallback timing loses. */
   expect_header("NNCE", 0, 0x272B690FAD0A7A77ULL, EEPROM_16KB, 1, 0, 0);
   expect_header("NDQE", 0, 0xC16C421BA21580F7ULL, EEPROM_4KB, 3, 0, 0);
   expect_header("NDQP", 0, 0x3DF17480193DED5AULL, EEPROM_4KB, 3, 0, 0);
   expect_header("NMGD", 0, 0x2877AC2DC3DC139AULL, EEPROM_4KB, 2, 0, 0);
   /* Top Gear Rally uses NTR in Japan/Europe, but NGR in the US. */
   expect_header("NTRE", 0, 0x62269B3DFE11B1E8ULL, EEPROM_4KB, 2, 0, 0);
   /* The US CRC is ambiguous: an unmatched synthetic ROM gets the default. */
   expect_header("NGRE", 0, 0x62269B3DFE11B1E8ULL, EEPROM_4KB, 2, 0, 0);
   /* A unique catalog None entry (Donald's CRC) proves NGR has no save row. */
   expect_header("NGRE", 0, 0xC16C421BA21580F7ULL, NONE, 3, 0, 0);
   /* No timing row: RE2 and Smash use catalog CountPerOp=1. */
   expect_header("NREE", 1, 0xAA18B1A507DB6AEBULL, SRAM, 1, 0, 0);
   expect_header("NALE", 0, 0x8CF1CECBC8902FF4ULL, SRAM, 1, 0, 0);
   /* CRC-specific timing still wins over an ID row. */
   expect_header("NFUE", 0, 0xD52FE29D8EA6A759ULL, EEPROM_16KB, 1, 0, 0);
   /* Loading an unknown ROM after patched titles must reset timing and memory. */
   expect_header("NZZE", 0, 0x123456789ABCDEF0ULL, EEPROM_4KB, 2, 0, 0);
   assert(!romdatabase_lookup(NULL, 0x123456789ABCDEF0ULL, &result));
   /* Homebrew says in its header what it saves to; the low half of the byte
    * has other flags, and values it does not define change nothing. */
   expect_header("NEDE", 0x13, 0x123456789ABCDEF0ULL, EEPROM_4KB, 2, 0, 0);
   expect_header("NEDE", 0x20, 0x123456789ABCDEF0ULL, EEPROM_16KB, 2, 0, 2);
   expect_header("NEDE", 0x32, 0x123456789ABCDEF0ULL, SRAM, 2, 0, 0);
   expect_header("NEDE", 0x40, 0x123456789ABCDEF0ULL, SRAM_96KB, 2, 0, 0);
   assert(!ROM_PARAMS.has_clock);
   expect_header("NEDE", 0x51, 0x123456789ABCDEF0ULL, FLASH_RAM, 2, 0, 4);
   assert(ROM_PARAMS.save_chip_known);
   assert(ROM_PARAMS.has_clock);
   expect_header("NEDE", 0x60, 0x123456789ABCDEF0ULL, SRAM_128KB, 2, 0, 0);
   expect_header("NEDE", 0x01, 0x123456789ABCDEF0ULL, NONE, 2, 0, 0);
   expect_header("NEDE", 0x70, 0x123456789ABCDEF0ULL, EEPROM_4KB, 2, 0, 0);
   /* Iggy's CRC is duplicated in the catalog, so it cannot resolve alone. */
   assert(!romdatabase_lookup(NULL, 0xE616B5BCC9658B88ULL, &result));
   expect_eeprom();
   expect_legacy_eeprom();
   return 0;
}

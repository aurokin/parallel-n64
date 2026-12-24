/* A cheat code can name any address in 16 MB, twice what RDRAM has, and a
 * player can type any number of codes. Codes past the end of RDRAM read 0 and
 * write nothing; they used to write over the core's own memory. */
#undef NDEBUG
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "main/cheat.h"
#include "main/device.h"
#include "main/main.h"
#include "main/rom.h"

#define RDRAM 0x800000u

/* RDRAM, and the 8 MB a code can reach after it. */
static uint32_t memory[2 * RDRAM / 4];

static int past_the_end_is_untouched(void)
{
   size_t i;
   for (i = RDRAM / 4; i < 2 * RDRAM / 4; ++i)
      if (memory[i] != 0x55555555)
         return 0;
   return 1;
}

static void apply(const char *codes)
{
   memset(memory, 0, RDRAM);
   memset(memory + RDRAM / 4, 0x55, RDRAM);
   assert(cheat_add_text("test", codes));
   cheat_apply_cheats(ENTRY_VI);
}

int main(void)
{
   char *many;
   unsigned i;
   const unsigned count = 1000;

   g_dev.ri.rdram.dram = memory;
   g_dev.ri.rdram.dram_size = RDRAM;

   apply("80000101 00AB+81000200 1234, 81000300:0007");
   assert(memory[0x100 / 4] == 0x00ab0000 && memory[0x200 / 4] == 0x12340000);
   assert(memory[0x300 / 4] == 0x00070000);

   /* The last bytes of RDRAM, and an odd 16-bit address. */
   apply("807FFFFF 0012 817FFFFC 3456 81000401 789A");
   assert(memory[RDRAM / 4 - 1] == 0x34560012);
   assert(past_the_end_is_untouched());

   apply("80800000 00AB 81800000 1234 80FFFFFF 00CD 81FFFFFE 5678 81FFFFFF 5678");
   assert(past_the_end_is_untouched());

   /* A condition on memory that is not there compares with 0. */
   apply("D0900000 0055 80000000 0011 D1900000 0000 80000004 0022");
   assert(memory[0] == 0 && memory[1] == 0x22000000);

   many = malloc(count * 16 + 1);
   for (i = 0; i < count; ++i)
      sprintf(many + i * 14, "%08X %04X ", 0x81010000u + 4 * i, i + 1);
   apply(many);
   for (i = 0; i < count; ++i)
      assert(memory[0x10000 / 4 + i] == (i + 1) << 16);
   free(many);

   cheat_delete_all();
   printf("ok   cheat codes stay in RDRAM\n");
   return 0;
}

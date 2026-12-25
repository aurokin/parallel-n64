/* The CPU's waits for the RDRAM bus. See rdram_bus.h. */
#include "rdram_bus.h"

#include <string.h>

#define BANK(address) RDRAM_BUS_BANK(address)
#define ROW(address)  ((uint16_t)((((address) >> 11) & 0x1ffu) + 1))

void rdram_bus_reset(struct rdram_bus *bus)
{
   memset(bus, 0, sizeof(*bus));
}

/* The CPU gets the bus at the end of a packet, the first that ends no sooner
 * than RDRAM_BUS_CPU_AHEAD from now, and at least one is sent between two of
 * its accesses. Then the RSP goes on. */
static mclock_t beside_sp(struct rdram_bus *bus, mclock_t at, uint32_t address, uint32_t bytes)
{
   const mclock_t packet = mclock_from_rcp(RDRAM_BUS_PACKET);
   const mclock_t from_start = at + mclock_from_rcp(RDRAM_BUS_CPU_AHEAD) - bus->sp_from;
   const int same_bank = BANK(address) == BANK(bus->sp_address);
   mclock_t grant = bus->sp_from + (from_start > packet ? (from_start + packet - 1) / packet : 1) * packet;
   mclock_t taken = mclock_from_rcp(RDRAM_BUS_CPU_WORD + (bytes > 8 ? bytes / 8 - 1 : 0));

   if (grant >= bus->sp_until)
      return bus->sp_until;
   /* In one bank each closes the other's row. */
   if (same_bank)
      taken += mclock_from_rcp(2 * RDRAM_BUS_PAGE);
   bus->sp_from = grant + taken;
   bus->sp_until += taken;
   if (bus->sp_queued > grant)
      bus->sp_queued += taken;
   return grant;
}

uint32_t rdram_bus_cpu_access(struct rdram_bus *bus, mclock_t at, uint32_t address, uint32_t bytes, int page,
      const struct rdram_bus_load *load)
{
   uint16_t *const row = &bus->row[BANK(address)];
   const int same_bank = BANK(address) == BANK(bus->sp_address);
   mclock_t grant = at;
   int sp_goes_on = 0;
   uint32_t halves;

   if (load->refresh_until > grant)
      grant = load->refresh_until;
   if (grant < bus->sp_until)
   {
      grant = beside_sp(bus, grant, address, bytes);
      page &= !same_bank;
      sp_goes_on = grant < bus->sp_until;
   }
   else
      grant += mclock_from_rcp(RDRAM_BUS_RDP) * load->rdp / 256;
   if (page && *row != ROW(address))
      grant += mclock_from_rcp(RDRAM_BUS_PAGE);
   /* In its own bank the RSP closes the row again as it goes on. */
   *row = same_bank && sp_goes_on ? 0 : ROW(address);

   /* The master clock's unit is half a PClock. */
   halves = (uint32_t)(grant - at) + bus->half;
   bus->half = halves % MCLOCK_PER_PCLOCK;
   return halves / MCLOCK_PER_PCLOCK;
}

int rdram_bus_row_open(const struct rdram_bus *bus, uint32_t address)
{
   return bus->row[BANK(address)] == ROW(address);
}

static void put(unsigned char **to, uint64_t value, unsigned bytes)
{
   while (bytes--)
   {
      *(*to)++ = (unsigned char)value;
      value >>= 8;
   }
}

static uint64_t get(const unsigned char **from, unsigned bytes)
{
   uint64_t value = 0;
   unsigned i;

   for (i = 0; i < bytes; ++i)
      value |= (uint64_t)*(*from)++ << (8 * i);
   return value;
}

void rdram_bus_save(const struct rdram_bus *bus, mclock_t now, unsigned char *payload)
{
   const mclock_t setup = mclock_from_rcp(RDRAM_BUS_SP_SETUP);
   const int busy = rdram_bus_sp_busy(bus, now);
   unsigned i;

   /* A DMA that is over leaves nothing behind. */
   put(&payload, busy ? (uint64_t)(bus->sp_from - now) : 0, 8);
   put(&payload, busy ? (uint64_t)(bus->sp_until + setup - now) : 0, 8);
   put(&payload, rdram_bus_sp_full(bus, now) ? (uint64_t)(bus->sp_queued + setup - now) : 0, 8);
   put(&payload, bus->sp_address, 4);
   put(&payload, bus->half, 4);
   for (i = 0; i < 16; ++i)
      put(&payload, bus->row[i], 2);
}

/* No packet starts this long after a state is made, in master clock units. */
#define SAVE_FAR 0x20000

void rdram_bus_load(struct rdram_bus *bus, mclock_t now, const unsigned char *payload)
{
   const mclock_t base = now - mclock_from_rcp(RDRAM_BUS_SP_SETUP);
   mclock_t from, left;
   unsigned i;

   rdram_bus_reset(bus);
   if (!payload)
      return;
   from = (mclock_t)get(&payload, 8);
   if ((left = (mclock_t)get(&payload, 8)) != 0)
   {
      /* The CPU waits for the packet's end: a damaged state must not make Count
       * jump past every event. */
      bus->sp_from  = now + (from > SAVE_FAR ? SAVE_FAR : from);
      bus->sp_until = base + left;
   }
   if ((left = (mclock_t)get(&payload, 8)) != 0)
      bus->sp_queued = base + left;
   bus->sp_address = (uint32_t)get(&payload, 4);
   bus->half       = (uint32_t)get(&payload, 4) & 1;
   for (i = 0; i < 16; ++i)
      bus->row[i] = (uint16_t)get(&payload, 2);
}

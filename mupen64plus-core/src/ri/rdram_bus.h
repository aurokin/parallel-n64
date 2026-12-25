/* What an RDRAM access of the CPU waits for beyond its own time.
 *
 * Part of the VR4300 cost model (r4300/cpu_time_model.h, a development
 * switch): the model charges an access what it takes in an open page on a free
 * bus and asks rdram_bus_cpu_access for the rest. That is
 *
 *  - a page to open: a bank keeps one 2 KiB row open;
 *  - the refresh, once a line of the VI's raster;
 *  - the RSP's DMA. It moves packets of 128 bytes back to back, and the CPU
 *    gets the bus between two of them if it asked early enough;
 *  - the RDP. Only an average is known.
 *
 * What the VI, the AI and the PI take has no effect that a console shows
 * (Accu64 #960 to #992). Every number is from a console: docs/RDP_TIME.md, "The
 * CPU on the bus". Times are master clock units, costs whole RCP cycles.
 */
#ifndef M64P_RI_RDRAM_BUS_H
#define M64P_RI_RDRAM_BUS_H

#include <stdint.h>

#include "main/master_clock.h"

#define RDRAM_BUS_BANK(address) (((address) >> 20) & 15u)

#define RDRAM_BUS_PACKET        19u /* the RSP's 128 bytes */
#define RDRAM_BUS_PAGE           5u /* opening a row */
#define RDRAM_BUS_CPU_WORD      12u /* the CPU's word keeps the bus from the RSP */
#define RDRAM_BUS_CPU_AHEAD     12u /* the CPU has to ask this long before a packet ends to be next */
#define RDRAM_BUS_SP_SETUP      12u /* what the RSP waits for its DMA beyond the packets; an estimate, 6 to 12 */
#define RDRAM_BUS_REFRESH       52u /* RI_REFRESH as libultra sets it */
#define RDRAM_BUS_RDP           13u /* the wait beside an RDP that does nothing but move data */

/* How long an access of the CPU keeps the bus from the RDP, in 1/256 RCP cycle
 * (rdp_time_held), over the part of the drawing that waits for the bus. From
 * what Accu64's CRP1 to CRP3 lost for each data line read and written back, in
 * a row the access opens and in one the CPU left open. An instruction line was
 * measured only where it opens the row; that in an open one it saves what a data
 * line does is a guess. A word read is from Accu64's NZC1 to NZC3, where it left its
 * row open; that opening one costs it what it costs a line is a guess, and that
 * a word written costs what a line written does is another. In the bank of the
 * colour or the depth image both have to open their rows again: a line there is
 * from sm64-lightning's lab ROM, a word from NZC1. */
#define RDRAM_BUS_HELD_ILINE      4820u /* 18.8 cycles, 32 bytes read */
#define RDRAM_BUS_HELD_READ       4592u /* 17.9 cycles, 16 bytes read */
#define RDRAM_BUS_HELD_WORD       4122u /* 16.1 cycles, 1 to 8 bytes read */
#define RDRAM_BUS_HELD_ROW        1536u /* 6.0 cycles of each: the row it opens */
#define RDRAM_BUS_HELD_LINE_RDP   1920u /* 7.5 cycles more for a line in the drawing's banks */
#define RDRAM_BUS_HELD_WORD_RDP    742u /* 2.9 cycles more for a word there */
#define RDRAM_BUS_HELD_WRITE      2430u /* 9.5 cycles, 16 bytes written */
#define RDRAM_BUS_HELD_WRITE_OPEN 1690u /* 6.6 cycles, the same in an open row */

struct rdram_bus
{
   mclock_t sp_from;      /* start of the packet that is counted from */
   mclock_t sp_until;     /* the RSP's DMA has the bus until then */
   mclock_t sp_queued;    /* the DMA that waits behind another starts then; 0: none */
   uint32_t sp_address;
   uint32_t half;         /* half a PClock left over from the last answer */
   uint16_t row[16];      /* open in each megabyte: its number and one, 0 not known */
};

/* What else the bus does when the CPU asks. */
struct rdram_bus_load
{
   mclock_t refresh_until;  /* end of the refresh in progress, or anything before `at` */
   uint32_t rdp;            /* how much of its time the RDP moves data, in 1/256 */
};

void rdram_bus_reset(struct rdram_bus *bus);

/* A row of an RSP DMA, asked for at `now`. It closes the row the CPU left open
 * in its bank. */
static inline void rdram_bus_sp_row(struct rdram_bus *bus, mclock_t now, uint32_t address, uint32_t length)
{
   const uint32_t words = (length + 7) / 8, packets = (words + 15) / 16;

   if (bus->sp_until <= now)
      bus->sp_from = bus->sp_until = now;
   bus->sp_until += mclock_from_rcp(words + packets * (RDRAM_BUS_PACKET - 16));
   bus->sp_address = address;
   bus->row[RDRAM_BUS_BANK(address)] = 0; /* the RSP opens its own there */
}

/* Someone asks for an RSP DMA at `now`; its rows follow. The registers hold one
 * DMA behind the one that runs. */
static inline void rdram_bus_sp_dma(struct rdram_bus *bus, mclock_t now)
{
   bus->sp_queued = bus->sp_until > now ? bus->sp_until : 0;
}

/* Whether at `now` an RSP DMA is not finished, and whether another waits behind
 * it: DMA_BUSY and DMA_FULL. The setup keeps the RSP waiting, not the bus. */
static inline int rdram_bus_sp_busy(const struct rdram_bus *bus, mclock_t now)
{
   return bus->sp_until && now < bus->sp_until + mclock_from_rcp(RDRAM_BUS_SP_SETUP);
}

static inline int rdram_bus_sp_full(const struct rdram_bus *bus, mclock_t now)
{
   return bus->sp_queued && now < bus->sp_queued + mclock_from_rcp(RDRAM_BUS_SP_SETUP);
}

/* The CPU asks for `bytes` at `address` at machine time `at`: the PClock it
 * waits beyond the access's own. `page` is 0 for an access whose own time
 * includes opening the row. */
uint32_t rdram_bus_cpu_access(struct rdram_bus *bus, mclock_t at, uint32_t address, uint32_t bytes, int page,
      const struct rdram_bus_load *load);

/* Whether the CPU's last access to the bank of `address` left its row open and no
 * RSP DMA has used the bank since. The RDP, which closes rows too, is not known
 * here. */
int rdram_bus_row_open(const struct rdram_bus *bus, uint32_t address);

/* In a savestate, times count from `now`, and a DMA that is over by then is left
 * out: nobody may ask about an earlier time after loading. NULL loads a bus at
 * rest. */
#define RDRAM_BUS_SAVE_SIZE 64u
void rdram_bus_save(const struct rdram_bus *bus, mclock_t now, unsigned char *payload);
void rdram_bus_load(struct rdram_bus *bus, mclock_t now, const unsigned char *payload);

/* At power-on, after every device's: under the cost model, and with the RSP,
 * the RDP and the VI on times of their own, the machine's bus answers
 * cpu_time_bus_wait; otherwise nothing does. rdram_bus_wanted is 0 to leave it
 * out all the same (PARALLEL_N64_CPU_BUS=0, to compare). */
extern int rdram_bus_wanted;
void rdram_bus_attach(void);

#endif

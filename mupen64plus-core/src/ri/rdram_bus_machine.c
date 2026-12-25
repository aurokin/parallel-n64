/* The machine around the CPU's waits for the RDRAM bus. See rdram_bus.h. */
#include "rdram_bus.h"

#include "api/callbacks.h"
#include "main/device.h"
#include "main/main.h"
#include "r4300/cpu_time_model.h"

int rdram_bus_wanted = 1;

/* How long the access keeps the bus from the RDP, in 1/256 RCP cycle. The row
 * the CPU left open counts as closed again in a bank that the RDP draws in or
 * the VI reads the picture from. */
static uint32_t held_from_rdp(enum cpu_bus_access kind, uint32_t paddr, const struct rdp_time_registers *drawing)
{
   const unsigned int bank = RDP_BANK(paddr);
   const int shared = bank == RDP_BANK(drawing->color_address) || bank == RDP_BANK(drawing->depth_address);
   const int open = rdram_bus_row_open(&g_dev.ri.bus, paddr) && !shared && bank != RDP_BANK(g_dev.vi.regs[VI_ORIGIN_REG]);

   if (kind == CPU_BUS_LINE_WRITE || kind == CPU_BUS_WRITE)
      return open ? RDRAM_BUS_HELD_WRITE_OPEN : RDRAM_BUS_HELD_WRITE;
   if (kind == CPU_BUS_READ)
      return RDRAM_BUS_HELD_WORD + (shared ? RDRAM_BUS_HELD_WORD_RDP : 0) - (open ? RDRAM_BUS_HELD_ROW : 0);
   return (kind == CPU_BUS_ICACHE_FILL ? RDRAM_BUS_HELD_ILINE : RDRAM_BUS_HELD_READ)
      + (shared ? RDRAM_BUS_HELD_LINE_RDP : 0) - (open ? RDRAM_BUS_HELD_ROW : 0);
}

static uint32_t machine_bus_wait(enum cpu_bus_access kind, uint32_t paddr, uint32_t bytes, uint32_t ahead)
{
   const mclock_t at = master_clock_now() + mclock_from_pclock(ahead);
   const struct rdp_time *rdp = &g_dev.dp.time;
   struct rdram_bus_load load;
   const mclock_t line = vi_line_start(&g_dev.vi, at);

   /* Where in the line the refresh falls does not matter to anything modelled. */
   load.refresh_until = line < 0 ? 0 : line + mclock_from_rcp(RDRAM_BUS_REFRESH);
   /* How dense the commands in progress are is known only as what a second
    * user of the bus costs them (rdp_time_bus). That they cost the CPU in the
    * same proportion is a guess; the wait beside a fill is measured. */
   load.rdp = 0;
   if (at < rdp->busy_until && rdp->work)
   {
      load.rdp = rdp->exposed >= rdp->work ? 256 : (uint32_t)(rdp->exposed * 256 / rdp->work);
      rdp_time_held(&g_dev.dp, at, held_from_rdp(kind, paddr, &rdp->registers));
   }
   /* A line write's own time includes the row it opens. */
   return rdram_bus_cpu_access(&g_dev.ri.bus, at, paddr, bytes, kind != CPU_BUS_LINE_WRITE, &load);
}

void rdram_bus_attach(void)
{
   const int on = rdram_bus_wanted && cpu_time_driving && g_dev.sp.timeslice &&
      g_dev.dp.device_time && g_dev.vi.device_time;

   if (on)
      cpu_time_bus_wait = machine_bus_wait;
   else if (cpu_time_bus_wait == machine_bus_wait)   /* not a function a test has set */
      cpu_time_bus_wait = NULL;
   if (cpu_time_driving)
      DebugMessage(M64MSG_INFO, "CPU time: waits for the RDRAM bus %s.", on ? "on" : "off");
}

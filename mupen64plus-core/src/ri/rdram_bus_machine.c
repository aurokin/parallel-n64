/* The machine around the CPU's waits for the RDRAM bus. See rdram_bus.h. */
#include "rdram_bus.h"

#include "api/callbacks.h"
#include "main/device.h"
#include "main/main.h"
#include "r4300/cpu_time_model.h"

int rdram_bus_wanted = 1;

static uint32_t machine_bus_wait(enum cpu_bus_access kind, uint32_t paddr, uint32_t bytes, uint32_t ahead)
{
   const mclock_t at = master_clock_now() + mclock_from_pclock(ahead);
   const struct rdp_time *rdp = &g_dev.dp.time;
   const int write = kind == CPU_BUS_LINE_WRITE || kind == CPU_BUS_WRITE;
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
      rdp_time_held(&g_dev.dp, at, write ? RDRAM_BUS_HELD_WRITE :
            kind == CPU_BUS_ICACHE_FILL ? RDRAM_BUS_HELD_ILINE : RDRAM_BUS_HELD_READ);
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

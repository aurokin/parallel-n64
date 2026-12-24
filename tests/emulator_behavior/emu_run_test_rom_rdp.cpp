/* The RDP of emu_run_test_rom: the renderer's own command ingest with nothing
 * behind it, so the DPC registers and the DP interrupt behave as in the core
 * and no pixel is drawn. The renderer's headers define the core's register
 * names again, so the registers come as arguments. */
#include "rdp_command_ingest.hpp"

extern "C" void emu_run_test_rom_ingest(const void *dram, const void *dmem, const uint32_t *start, uint32_t *end,
      uint32_t *current, uint32_t *status, void (*raise_dp_interrupt)(void *));

static uint32_t commands[2 * RDP::detail::CommandIngestCapacity];
static RDP::detail::CommandIngestState ingest;

void emu_run_test_rom_ingest(const void *dram, const void *dmem, const uint32_t *start, uint32_t *end,
      uint32_t *current, uint32_t *status, void (*raise_dp_interrupt)(void *))
{
   RDP::detail::CommandIngestHooks hooks;

   ingest.cmd_data = commands;
   hooks.raise_dp_interrupt = raise_dp_interrupt;
   RDP::detail::process_command_ingest(ingest, static_cast<const uint8_t *>(dram),
         static_cast<const uint8_t *>(dmem), *start, *end, *current, *status, hooks);
}

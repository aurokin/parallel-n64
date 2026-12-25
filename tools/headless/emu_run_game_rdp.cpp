// The core's own command ingest, in a file of its own: z64.h's macros clash with the core's enums.
#include "../../mupen64plus-video-paraLLEl/rdp_command_ingest.hpp"
static uint32_t buffer[0x40000 / 4 + 64];
extern "C" void rdp_read(const uint8_t *dram, const uint8_t *dmem, uint32_t *start, uint32_t *end, uint32_t *current, uint32_t *status,
	void (*observe)(void *, const uint32_t *), void (*sync)(void *))
{
	static RDP::detail::CommandIngestState state;
	RDP::detail::CommandIngestHooks h;
	state.cmd_data = buffer; h.observe_command = observe; h.raise_dp_interrupt = sync;
	RDP::detail::process_command_ingest(state, dram, dmem, *start, *end, *current, *status, h);
}

// The PARALLEL_N64_SAVE_TIMING report is what decides whether the hidden-RDRAM
// readback needs avoiding, so its numbers must be right: count, median (the
// lower middle sample for an even count) and maximum per step, only steps that
// ran, and nothing at all when timing is off.
#include "mupen64plus-video-paraLLEl/savestate_timing.hpp"

#undef NDEBUG
#include <assert.h>
#include <string>

using namespace RDP::detail;

int main()
{
	SaveTiming off;
	off.note(SaveTimingSaveCall, 100);
	assert(off.report().empty());

	SaveTiming on;
	on.enabled = true;
	for (unsigned us : { 900u, 100u, 300u, 200u })
		on.note(SaveTimingHiddenSaveCopy, us);
	for (unsigned us : { 7u, 5u, 9u })
		on.note(SaveTimingSaveCall, us);
	on.note(SaveTimingMetricCount, 1);   // not a metric: ignored
	const std::string report = on.report();
	assert(report ==
	       "Savestate timing: save_call count=3 median_us=7 max_us=9\n"
	       "Savestate timing: hidden_save_copy count=4 median_us=200 max_us=900\n");

	on.clear();
	assert(on.report().empty());
	return 0;
}

// SPDX-License-Identifier: MIT

#pragma once

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

// What savestates cost the core, for confirmation runs that must tell it apart
// from the frontend's file writing. With PARALLEL_N64_SAVE_TIMING set, every
// timed step's microseconds are kept and reported once, when the renderer
// shuts down, as count, median and maximum. Otherwise nothing is collected.

namespace RDP
{
namespace detail
{
// Same order as enum parallel_save_timing_metric in parallel.h.
enum SaveTimingMetric : unsigned
{
	SaveTimingSaveCall,        // retro_serialize, whole
	SaveTimingSync,            // renderer drain before RDRAM is written or read
	SaveTimingHiddenSaveDrain, // hidden RDRAM readback: drain
	SaveTimingHiddenSaveCopy,  // ... GPU copy to the host and fence wait
	SaveTimingHiddenSavePack,  // ... packing on the CPU
	SaveTimingLoadCall,        // retro_unserialize, whole
	SaveTimingHiddenLoadDrain, // hidden RDRAM upload: drain
	SaveTimingHiddenLoadUnpack,// ... unpacking on the CPU
	SaveTimingHiddenLoadUpload,// ... GPU copy (or fill) and fence wait
	SaveTimingMetricCount
};

inline const char *save_timing_metric_name(unsigned metric)
{
	static const char *const names[SaveTimingMetricCount] = {
		"save_call", "sync", "hidden_save_drain", "hidden_save_copy", "hidden_save_pack",
		"load_call", "hidden_load_drain", "hidden_load_unpack", "hidden_load_upload",
	};
	return metric < SaveTimingMetricCount ? names[metric] : "unknown";
}

struct SaveTiming
{
	bool enabled = false;
	std::vector<uint32_t> samples[SaveTimingMetricCount];

	void note(unsigned metric, uint64_t microseconds)
	{
		if (enabled && metric < SaveTimingMetricCount)
			samples[metric].push_back(uint32_t(std::min<uint64_t>(microseconds, UINT32_MAX)));
	}

	// One line per metric that has samples ("Savestate timing: <metric>
	// count=N median_us=M max_us=X"); empty when nothing was recorded. The
	// median of an even count is the lower middle sample.
	std::string report() const
	{
		std::string out;
		for (unsigned m = 0; m < SaveTimingMetricCount; m++)
		{
			if (samples[m].empty())
				continue;
			auto sorted = samples[m];
			std::sort(sorted.begin(), sorted.end());
			char line[160];
			snprintf(line, sizeof(line), "Savestate timing: %s count=%zu median_us=%u max_us=%u\n",
			         save_timing_metric_name(m), sorted.size(), sorted[(sorted.size() - 1) / 2], sorted.back());
			out += line;
		}
		return out;
	}

	void clear()
	{
		for (auto &s : samples)
			s.clear();
	}
};
}
}

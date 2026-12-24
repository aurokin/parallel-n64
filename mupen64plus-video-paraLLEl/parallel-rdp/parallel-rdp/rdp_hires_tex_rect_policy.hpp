// SPDX-License-Identifier: MIT

#pragma once

#include "rdp_data_structures.hpp"

namespace RDP
{
namespace detail
{
struct HiresTexRectLift
{
	// The queued setup carried the native-resolution snap.
	bool was_snapped = false;
	// Its fractional bottom edge goes down to the end of its native line (counted).
	bool rounds_up_bottom = false;
};

// Patches the queued setup of a texture rectangle whose TEXEL0 replacement is
// bound and sampled (or copied).
//
// The snap keeps copy-mode strips stable at upscale, but it also puts
// rasterization on the native pixel grid, capping replacement detail for the
// texrects hi-res packs care about most (UI, text). Clearing the snap lets the
// replacement rasterize at full scale. Copy-mode rects are snapped under
// either native-tex-rect value (build_texture_rectangle_policy) and qualify
// only when replaced: the replacement branch bypasses TMEM, so the fragile
// raw-transport strips the snap protects are exactly the unreplaced ones,
// which keep it.
//
// Only the texels go to full scale. The rectangle keeps the native pixels its
// snapped draw covers (TRIANGLE_SETUP_TILE_HIRES_NATIVE_SPAN_BIT): what the
// game drew beside it - a frame, the next strip of the same picture - lies on
// the native grid, and an edge at its own quarter pixel would overlap that or
// leave a gap. Copy mode is included whatever the snap was; its last line and
// column are inclusive.
// An unsnapped 1- or 2-cycle rect keeps its edges: its partial pixels are real
// geometry, which the same rect without a pack also presents and which
// abutting unsnapped strips complete.
//
// The edges themselves are left alone, so the CPU span job range and the
// binning bounds stay what they were (a native pixel's upscaled samples never
// straddle an 8x8 bin at 2x, 4x or 8x).
//
// The setup is shared by both passes, so only state the native pass ignores
// may change here (ADR-0020): the snap bit is read only where SCALING_FACTOR
// > 1, and so is the native-span bit.
inline HiresTexRectLift lift_hires_tex_rect_snap(TriangleSetup &queued_setup, unsigned upscaling)
{
	HiresTexRectLift lift;
	lift.was_snapped = (queued_setup.flags & TRIANGLE_SETUP_DISABLE_UPSCALING_BIT) != 0;
	// Texrects carry SKIP_XFRAC exactly in copy mode (build_texture_rectangle_policy).
	const bool copy = (queued_setup.flags & TRIANGLE_SETUP_SKIP_XFRAC_BIT) != 0;
	queued_setup.flags &= ~TRIANGLE_SETUP_DISABLE_UPSCALING_BIT;
	if (upscaling > 1 && (lift.was_snapped || copy))
	{
		queued_setup.tile |= TRIANGLE_SETUP_TILE_HIRES_NATIVE_SPAN_BIT;
		lift.rounds_up_bottom = (queued_setup.yl & 3) != 0;
	}
	return lift;
}
}
}

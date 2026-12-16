// SPDX-License-Identifier: MIT

#ifndef WORK_LIST_BINDING_H_
#define WORK_LIST_BINDING_H_

// The tile work list holds one slice of TILE_INSTANCE_STRIDE entries per
// static raster state. Bound whole, its 64 slices are 512 MiB at 4x, above
// the 128 MiB that maxStorageBufferRange is guaranteed to be (and is, on
// lavapipe). Tile binning therefore binds it as WORK_LIST_BINDINGS
// consecutive ranges of WORK_LIST_STATES_PER_BINDING slices each; one range
// is the size of the per-tile shaded colour buffer at every factor.
//
// Binding b starts at slice b * WORK_LIST_STATES_PER_BINDING, so element
// work_list_element() of binding work_list_binding() is element
// offset + stride * state of the whole buffer: every entry keeps the byte
// offset the rasterizer reads it from.
//
// Shared with the host: tests compile this file as C++.
const uint WORK_LIST_BINDINGS = 4u;
const uint WORK_LIST_STATES_PER_BINDING = 16u;

uint work_list_binding(uint state)
{
	return state / WORK_LIST_STATES_PER_BINDING;
}

uint work_list_element(uint state, uint offset, uint stride)
{
	return offset + stride * (state % WORK_LIST_STATES_PER_BINDING);
}

#endif

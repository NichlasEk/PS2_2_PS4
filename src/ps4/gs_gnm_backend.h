#pragma once

#include "runtime/gs/gs_backend.h"
#include <memory>

// PS4 GCN Compute Shader GSRasterBackend (libSceGnmDriver + libSceVideoOut).
// Implements the full PS2 GS rasterizer on PS4's GPU using 8x8 tile binning
// and two compute dispatches per frame (gs_raster_cs -> scanout_ct32_cs -> flip).
std::unique_ptr<GSRasterBackend> createPs4GnmBackend();

// Directly presents a stitched linear RGBA FMV frame (e.g. 640x448) scaled to
// 960x720 4:3 via scanout_ct32_cs + VideoOut flip.
bool ps4GnmPresentMovieRgba(const uint8_t *rgba, uint32_t width, uint32_t height);
void ps4GnmTakePerfStats(uint64_t &binUs, uint64_t &wfUs, uint64_t &prims, uint64_t &flushes);

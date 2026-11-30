#pragma once

#include "runtime/gs/gs_backend.h"
#include <memory>

// PS4 GCN Compute Shader GSRasterBackend (libSceGnmDriver + libSceVideoOut).
// Implements the full PS2 GS rasterizer on PS4's GPU using 8x8 tile binning
// and two compute dispatches per frame (gs_raster_cs -> scanout_ct32_cs -> flip).
std::unique_ptr<GSRasterBackend> createPs4GnmBackend();

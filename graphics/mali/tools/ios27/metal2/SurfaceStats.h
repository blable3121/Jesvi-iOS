// SPDX-License-Identifier: MIT
// tools/ios27/metal2/SurfaceStats.h: part of NativeBridgeMetalFrontend.mm (included before NBBuffer's implementation; a file
// of its own for the size rule). Counters of what holds IOSurfaces and what else might, said every 30 s by
// surfaceStatsLocked (SurfaceImportSweep.h) when mtl2-env has SWEET_MTL2_SURFACE_SWEEP=2. Atomic increments only.
// IOSurfaces held by this frontend's objects (SWEET_MTL2_SURFACE_SWEEP=2 logs them every 30 s): imports (NBBuffer.surfaceOwner)
// and textures (NBTexture.surface / turnedSurface) alive, and the bytes of the imports
static std::atomic<long> gSurfaceImportsLive{0},gSurfaceTexturesLive{0},gSurfaceImportBytes{0},gResourceGroupsLive{0};
// Who else might hold them (a second line): command buffers alive, residency sets alive and their allocations, the calls
// residency sets get (add, remove, remove all, commit, set current / expired generation) and how often the device's
// allocated size and working set are asked
static std::atomic<long> gCommandBuffersLive{0},gResidencySetsLive{0},gResidencyAllocations{0},gResidencySurfaceTextures{0};
static std::atomic<unsigned long> gResidencyCalls[6],gAllocatedAsked{0},gWorkingSetAsked{0};
static std::atomic<unsigned long long> gResidencyCurrent{0},gResidencyExpired{0};

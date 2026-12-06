#pragma once

// The asset registry's meta-value read counts, beside AssetRegistry.cpp so that its tests reach them.
// The counting exists where GE_DEBUG_INSTRUMENTATION is 1 (Debug, DebugFast), never in Release.

#include "Types/Types.h"

namespace GameEngine
{

/// Meta-value reads made on one thread, for tests that pin what a repeated call costs.
struct AssetMetaReadCounts
{
    uint32 StoredLookups = 0;
    uint32 PathLookups = 0;
    uint32 SessionLockTakes = 0;
};

#if GE_DEBUG_INSTRUMENTATION
/// Counts the calling thread's meta-value reads into `counts`; null stops it.
void SetAssetMetaReadCountsForTest(AssetMetaReadCounts* counts);
#endif

} // namespace GameEngine

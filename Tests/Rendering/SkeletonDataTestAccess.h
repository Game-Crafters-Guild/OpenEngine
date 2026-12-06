#pragma once

#include "Animation/Skeleton/SkeletonData.h"

namespace GameEngine::Animation
{

// The private state of a skeleton that the tests read.
struct SkeletonDataTestAccess
{
#if GE_DEBUG_INSTRUMENTATION
    static uint64 NameLookupsOnThisThread() { return SkeletonData::NameLookupsOnThisThread(); }
#endif
};

} // namespace GameEngine::Animation

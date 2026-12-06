#pragma once

#include <string_view>

namespace GameEngine::Memory::Testing
{

/// True where an `AllocationCountScope` counts, and a `ScopedAllocationFault` denies, the allocations
/// of Engine.dll. On Windows each image has its own `operator new`, and Engine.dll carries the hook only
/// where `GE_DEBUG_INSTRUMENTATION` is 1 (`ProductionAllocationHook.cpp`). EngineAllocationHookTests pins it.
#if defined(_WIN32) && !GE_DEBUG_INSTRUMENTATION
inline constexpr bool kEngineAllocationsCounted = false;
#else
inline constexpr bool kEngineAllocationsCounted = true;
#endif

/// The skip reason of a test that counts or denies the allocations of Engine.dll where
/// `kEngineAllocationsCounted` is false.
///
///     if (!Memory::Testing::kEngineAllocationsCounted)
///         GTEST_SKIP() << Memory::Testing::kEngineAllocationsNotCounted;
inline constexpr std::string_view kEngineAllocationsNotCounted =
    "Engine.dll has no allocation hook in this build (GE_DEBUG_INSTRUMENTATION is 0), so its requests are not "
    "counted and a fault cannot deny them; run the Debug or DebugFast build";

} // namespace GameEngine::Memory::Testing

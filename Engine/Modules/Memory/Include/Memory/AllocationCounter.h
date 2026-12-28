#pragma once

#include <cstddef>

namespace GameEngine::Memory::Detail
{

/// The allocation hook's entry into the process's one allocation counter
/// (`Source/AllocationCounter.cpp`). Every global `operator new` replacement in
/// `Memory/AllocationHook.inl` calls it once per allocation, before allocating.
///
/// Counts the allocation on the calling thread, for the innermost
/// `AllocationSiteTag` of that thread and for every open process window. Returns
/// false, counting nothing, when the calling thread's armed
/// `Testing::ScopedAllocationFault` denies an allocation of `bytes`; the hook then
/// throws `std::bad_alloc`, or returns null from a `nothrow` form.
///
/// A plain function with no `GE_API`: on Windows it reaches `Engine.dll`'s export
/// table through the generated `exports.def`, so every image's hook counts into the
/// counter in `Engine.dll`; on macOS and Linux it is exported by default visibility.
bool OnAllocation(std::size_t bytes);

#if defined(__APPLE__)
/// Registers the Mach-O image that contains `addressInImage` as a counted image so
/// allocations made by that image (directly or through `libc++`/`libc++abi`) reach
/// the counter. Reference-counted per image; returns the header handle for
/// `UnregisterCountedImage`.
const void* RegisterCountedImage(const void* addressInImage) noexcept;

/// Releases one registration of the Mach-O image returned by `RegisterCountedImage`.
void UnregisterCountedImage(const void* imageHeader) noexcept;

/// Attributes a global `operator new` request on macOS to its calling image and
/// forwards requests from registered images to `OnAllocation`. `callerAddress` is the
/// direct return address of `operator new` and `callerFrame` is the caller's saved
/// frame pointer.
bool OnAllocationFromCaller(std::size_t bytes, const void* callerAddress, const void* callerFrame);
#endif

} // namespace GameEngine::Memory::Detail

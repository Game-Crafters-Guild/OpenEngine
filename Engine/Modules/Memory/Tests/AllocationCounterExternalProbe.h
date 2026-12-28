#pragma once

#include <cstddef>

// External unhooked probe library used by AllocationCounterCallerImageTests on macOS.
// None of these functions compile Memory/AllocationHook.inl, modeling a GPU driver or
// third-party dylib whose operator new calls coalesce onto the test executable's hook.

extern "C"
{
void MemoryExternalProbeAllocateDirect(std::size_t bytes);
bool MemoryExternalProbeAllocateNothrow(std::size_t bytes);
std::size_t MemoryExternalProbeAllocateString(std::size_t length);
void MemoryExternalProbeInvokeCallback(void (*callback)());
const void* MemoryExternalProbeAnchor();
}

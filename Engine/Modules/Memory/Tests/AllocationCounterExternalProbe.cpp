#include "AllocationCounterExternalProbe.h"

#include <new>
#include <string>

namespace
{
void* volatile g_ExternalProbeSink = nullptr;
} // namespace

extern "C"
{

void MemoryExternalProbeAllocateDirect(std::size_t bytes)
{
    void* const memory = ::operator new(bytes);
    g_ExternalProbeSink = memory;
    ::operator delete(memory);
}

bool MemoryExternalProbeAllocateNothrow(std::size_t bytes)
{
    void* const memory = ::operator new(bytes, std::nothrow);
    g_ExternalProbeSink = memory;
    ::operator delete(memory);
    return memory != nullptr;
}

std::size_t MemoryExternalProbeAllocateString(std::size_t length)
{
    std::string text(length, 'e');
    g_ExternalProbeSink = text.data();
    text.append(length, 'x');
    g_ExternalProbeSink = text.data();
    return text.size();
}

void MemoryExternalProbeInvokeCallback(void (*callback)())
{
    if (callback != nullptr)
        callback();
}

const void* MemoryExternalProbeAnchor()
{
    return reinterpret_cast<const void*>(&MemoryExternalProbeAllocateDirect);
}

} // extern "C"

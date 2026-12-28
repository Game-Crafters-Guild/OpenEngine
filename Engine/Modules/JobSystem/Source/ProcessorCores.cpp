#include "JobSystem/ProcessorCores.h"

#include "JobSystem/AvailableProcessors.h"
#include "Platform/Thread.h"

#include <algorithm>
#include <vector>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#elif defined(__APPLE__)
#include <sys/sysctl.h>
#endif

namespace JobSystem {
namespace {

#if defined(_WIN32)
// The cores that hold a processor of the process's mask. Zero cores when the query fails.
ProcessorCores ReadMachine()
{
    DWORD length = 0;
    GetLogicalProcessorInformationEx(RelationProcessorCore, nullptr, &length);
    std::vector<uint8> buffer(length);
    if (length == 0 || !GetLogicalProcessorInformationEx(
                           RelationProcessorCore,
                           reinterpret_cast<PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX>(buffer.data()), &length))
        return {0, 0};

    // An empty mask allows every processor. A mask is of the one processor group that the process runs in.
    const std::vector<uint64> allowed = GameEngine::Platform::GetAllowedProcessorMask();
    USHORT group = 0;
    USHORT groupCount = 1;
    if (!allowed.empty() && !GetProcessGroupAffinity(GetCurrentProcess(), &groupCount, &group))
        return {0, 0};
    ProcessorCores cores{0, 0};
    BYTE fastestClass = 0;
    for (DWORD offset = 0; offset < length;)
    {
        const auto* info = reinterpret_cast<const SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX*>(buffer.data() + offset);
        offset += info->Size;
        const PROCESSOR_RELATIONSHIP& core = info->Processor;
        if (!allowed.empty() &&
            (core.GroupMask[0].Group != group || (core.GroupMask[0].Mask & allowed.front()) == 0))
            continue;
        ++cores.Physical;
        // A higher class is a faster core. The machine has one class when it is not hybrid.
        if (core.EfficiencyClass > fastestClass)
        {
            fastestClass = core.EfficiencyClass;
            cores.Fast = 0;
        }
        if (core.EfficiencyClass == fastestClass)
            ++cores.Fast;
    }
    return cores;
}
#elif defined(__APPLE__)
uint32 ReadCoreCount(const char* name)
{
    int32 count = 0;
    size_t size = sizeof(count);
    return sysctlbyname(name, &count, &size, nullptr, 0) == 0 && count > 0 ? static_cast<uint32>(count) : 0;
}

ProcessorCores ReadMachine()
{
    const uint32 physical = ReadCoreCount("hw.physicalcpu");
    // Performance level 0 is the fastest one. A machine with one level does not have the name.
    const uint32 fast = ReadCoreCount("hw.perflevel0.physicalcpu");
    return {physical, fast > 0 ? fast : physical};
}
#else
ProcessorCores ReadMachine()
{
    return {0, 0};
}
#endif

} // namespace

ProcessorCores ProcessorCores::Query()
{
    const uint32 processors = AvailableProcessors::Query().Count;
    ProcessorCores cores = ReadMachine();
    if (cores.Physical == 0)
        cores.Physical = cores.Fast = processors / 2;
    cores.Physical = std::clamp<uint32>(cores.Physical, 1, processors);
    cores.Fast = std::clamp<uint32>(cores.Fast, 1, cores.Physical);
    return cores;
}

} // namespace JobSystem

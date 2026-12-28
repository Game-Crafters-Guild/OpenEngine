#include "Platform/Debugger.h"

#if defined(__EMSCRIPTEN__)
#elif defined(_WIN32)
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  ifndef NOMINMAX
#    define NOMINMAX
#  endif
#  include <windows.h>
#  include <intrin.h>
#elif defined(__APPLE__)
#  include <sys/sysctl.h>
#  include <sys/types.h>
#  include <unistd.h>
#elif defined(__linux__)
#  include "Types/ParseNumber.h"
#  include "Types/StringUtils.h"
#  include <csignal>
#  include <cstdio>
#  include <string_view>
#endif

namespace GameEngine::Platform
{

bool IsDebuggerAttached()
{
#if defined(__EMSCRIPTEN__)
    return false;
#elif defined(_WIN32)
    return IsDebuggerPresent() != FALSE;
#elif defined(__APPLE__)
    int query[4] = {CTL_KERN, KERN_PROC, KERN_PROC_PID, getpid()};
    kinfo_proc info{};
    size_t size = sizeof(info);
    if (sysctl(query, 4, &info, &size, nullptr, 0) != 0)
        return false;
    return (info.kp_proc.p_flag & P_TRACED) != 0;
#elif defined(__linux__)
    // A line "TracerPid:\t<pid>" names the tracing process, 0 when none traces this one.
    std::FILE* status = std::fopen("/proc/self/status", "r");
    if (!status)
        return false;
    constexpr std::string_view kTracerKey = "TracerPid:";
    char line[256];
    bool attached = false;
    while (std::fgets(line, sizeof(line), status))
    {
        const std::string_view text(line);
        if (text.starts_with(kTracerKey))
        {
            attached = ParseInt(TrimWhitespaceView(text.substr(kTracerKey.size()))).value_or(0) != 0;
            break;
        }
    }
    std::fclose(status);
    return attached;
#else
    return false;
#endif
}

void BreakIntoDebugger()
{
#if defined(__EMSCRIPTEN__)
#elif defined(_WIN32)
    __debugbreak();
#elif defined(__clang__)
    // The debugtrap instruction, which lldb and gdb step over when the user continues.
    __builtin_debugtrap();
#elif defined(__linux__)
    std::raise(SIGTRAP);
#endif
}

} // namespace GameEngine::Platform

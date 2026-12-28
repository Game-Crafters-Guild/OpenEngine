#include "Editor/Application/BuildConfigStatus.h"

#include "FileSystem/FileTime.h"
#include "NativeScripting/EngineBuildIdentity.h"
#include "Platform/Shell.h"

#include <chrono>
#include <ctime>
#include <filesystem>

namespace GameEngine::Editor
{
namespace
{
    std::string BuildTimestampSuffix()
    {
        std::error_code ec;
        const std::filesystem::path exe = Platform::GetExecutablePath();
        if (exe.empty())
            return {};
        const auto fsTime = std::filesystem::last_write_time(exe, ec);
        if (ec)
            return {};
        const std::time_t t = std::chrono::system_clock::to_time_t(FileSystem::ToSystemTime(fsTime));
        std::tm local{};
#if defined(_WIN32)
        localtime_s(&local, &t);
#else
        localtime_r(&t, &local);
#endif
        char buf[32];
        if (std::strftime(buf, sizeof(buf), " - %b %d %H:%M", &local) == 0)
            return {};
        return buf;
    }
} // namespace

std::string BuildConfigStatusText()
{
    return std::string(NativeScripting::EngineBuildConfiguration()) + " Build" + BuildTimestampSuffix();
}
} // namespace GameEngine::Editor

#include "Diagnostics/CpuProfile/CpuProfileExport.h"

#include "Core/Engine.h"
#include "Diagnostics/CpuProfile/CpuProfileCsv.h"
#include "FileSystem/FileSystem.h"
#include "FileSystem/FileTime.h"
#include "JobSystem/WorkStealingThreadPool.h"
#include "Logger/Logger.h"
#include "Platform/Shell.h"
#include "SceneView/SceneViewNoticeOverlay.h"
#include "Types/PathUtils.h"
#include "Types/StringUtils.h"

#include <chrono>
#include <filesystem>
#include <format>
#include <string>
#include <system_error>
#include <utility>

namespace GameEngine::Editor
{
namespace
{
constexpr const char* kProfileExtension = ".csv";

// The file for the name that the user picked: a name can hold a point and no extension ("frame 16.6ms"). The dialog
// asked about the replacement of that name only, so the added extension never makes it the name of a file that exists.
std::filesystem::path FileForPick(const std::filesystem::path& picked)
{
    if (EqualsIgnoreCase(PathToUtf8(picked.extension()), kProfileExtension))
        return picked;
    std::filesystem::path withExtension = picked;
    withExtension += kProfileExtension;
    std::error_code error;
    return std::filesystem::exists(withExtension, error) ? picked : withExtension;
}

struct ExportNotice
{
    std::string Title;
    std::string Text;
};

ExportNotice SaveReading(const Profiling::CpuProfiler::Reading& reading, const std::filesystem::path& file)
{
    std::string reason;
    if (FileSystem::ReplaceFileContents(file, WriteCpuProfileCsv(reading), &reason))
    {
        ExportNotice saved{"CPU profile saved", std::format("CPU profile saved to '{}'.", PathToNativeUtf8(file))};
        Logger::Log::Info("[CPU Profiler] {}", saved.Text);
        return saved;
    }
    ExportNotice failed{"CPU profile not saved",
                        std::format("CPU profile not saved: cannot write '{}' ({}). Close any program that has the "
                                    "file open, or export to another file.",
                                    PathToNativeUtf8(file), reason)};
    Logger::Log::Error("[CPU Profiler] {}", failed.Text);
    return failed;
}
} // namespace

void ExportCpuProfile(Profiling::CpuProfiler::Reading reading, UI::UiPostHandle post)
{
    const std::string time = FileSystem::LocalTimeForFileName(std::chrono::system_clock::now());
    const std::filesystem::path picked =
        Platform::SaveFile(std::format("cpu-profile-{}{}", time, kProfileExtension), "CPU Profile", "*.csv");
    Profiling::CpuProfiler::Get().DiscardLiveFrame();
    if (picked.empty())
        return;
    EngineCore::GetInstance().GetJobSystem().EnqueueWork(
        [reading = std::move(reading), file = FileForPick(picked), post = std::move(post)]
        {
            ExportNotice notice = SaveReading(reading, file);
            post.Post([notice = std::move(notice)] { ShowSceneViewNoticeOrDialog(notice.Title, notice.Text); });
        });
}

} // namespace GameEngine::Editor

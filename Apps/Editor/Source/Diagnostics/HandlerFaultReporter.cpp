#include "Diagnostics/HandlerFaultReporter.h"

#include "SceneView/SceneViewNoticeOverlay.h"

#if defined(_WIN32)
#include "Diagnostics/EditorDumpPath.h"
#include "Logger/CrashDump.h"
#include "Logger/Logger.h"
#include "Types/PathUtils.h"

#include <filesystem>
#include <format>
#include <system_error>
#endif

namespace GameEngine::Editor
{

HandlerFaultReporter::HandlerFaultReporter()
{
    UI::SetHandlerFaultHost(this);
}

HandlerFaultReporter::~HandlerFaultReporter()
{
    UI::SetHandlerFaultHost(nullptr);
}

std::string HandlerFaultReporter::WriteFaultDump([[maybe_unused]] const UI::HandlerFault& fault)
{
#if defined(_WIN32)
    const std::filesystem::path dumpPath = EditorDumpPath(std::format("handler-fault-{}", ++m_DumpsWritten));
    if (dumpPath.empty())
        return {};
    std::error_code error;
    std::filesystem::create_directories(dumpPath.parent_path(), error);
    if (error)
    {
        Logger::Log::Warning("Handler fault dump: the folder '{}' could not be made: {}",
                             PathToUtf8(dumpPath.parent_path()), error.message());
        return {};
    }
    // The stacks and the memory they point to hold the handler's frames; the whole heap is not needed.
    const Logger::CrashDumpResult result =
        Logger::WriteCrashDump(dumpPath, nullptr, Logger::CrashDumpMemory::Referenced);
    if (result.Outcome != Logger::CrashDumpOutcome::Written)
    {
        Logger::Log::Warning("Handler fault dump: '{}' was not written: system error {}", PathToUtf8(dumpPath),
                             result.SystemError);
        return {};
    }
    return PathToUtf8(dumpPath);
#else
    return {};
#endif
}

void HandlerFaultReporter::NotifyUser([[maybe_unused]] const UI::HandlerFault& fault)
{
    // The notice keeps the user's words plain; the log line names the handler and the exception.
    ShowSceneViewNoticeOrDialog(kHandlerFaultNoticeTitle, kHandlerFaultNoticeText);
}

} // namespace GameEngine::Editor

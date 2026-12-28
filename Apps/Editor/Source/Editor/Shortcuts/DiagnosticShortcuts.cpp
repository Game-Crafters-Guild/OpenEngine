#include "Editor/Shortcuts/DiagnosticShortcuts.h"

#include "Core/CpuProfiler.h"
#include "Editor/Shortcuts/EditorShortcuts.h"
#include "EditorInputActions.h"
#include "Input/InputSystem.h"
#include "Logger/Logger.h"
#include "SceneView/SceneViewNoticeOverlay.h"

#include <format>
#include <string>
#include <utility>

namespace GameEngine::Editor
{
#if GE_ENABLE_CPU_PROFILING
namespace
{
// The notice of an armed profiler, with the keys that are bound now.
std::string ProfilerOnNotice()
{
    std::string notice = std::format("CPU profiler on. Press {} again to export",
                                     CatalogShortcutLabel("Diagnostics", "CPU Profiler"));
    if (const std::string off = CatalogShortcutLabel("Diagnostics", "CPU Profiler Off"); !off.empty())
        notice += std::format(", {} to turn it off", off);
    return notice + ".";
}
} // namespace
#endif

DiagnosticShortcuts::DiagnosticShortcuts(std::function<void()> exportCpuProfile, std::function<void()> showUiDemo)
    : m_ExportCpuProfile(std::move(exportCpuProfile))
    , m_ShowUiDemo(std::move(showUiDemo))
{
}

void DiagnosticShortcuts::Update(const Input::InputSystem& input) const
{
#if GE_ENABLE_CPU_PROFILING
    auto& profiler = Profiling::CpuProfiler::Get();
    if (input.WasActionTriggered(EditorInput::kEditorCpuProfilerOff))
    {
        profiler.SetEnabled(false);
        Logger::Log::Info("[CPU Profiler] OFF");
    }
    else if (input.WasActionTriggered(EditorInput::kEditorCpuProfiler))
    {
        if (!profiler.IsEnabled())
        {
            profiler.SetEnabled(true);
            const std::string notice = ProfilerOnNotice();
            Logger::Log::Info("[CPU Profiler] {}", notice);
            ShowSceneViewNotice(notice);
        }
        else
        {
            m_ExportCpuProfile();
        }
    }
#endif

    if (input.WasActionTriggered(EditorInput::kEditorShowUIDemo))
        m_ShowUiDemo();
}

} // namespace GameEngine::Editor

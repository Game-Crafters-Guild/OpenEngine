// Boot sequencing for EditorApplication: idle the world path while the project
// picker covers the canvas, and open the startup scene only after Update
// has a settled workspace. Split from EditorApplication.cpp.
#include "EditorApplication/EditorApplication.h"

#include "Core/Engine.h"
#include "Logger/Logger.h"
#include "Platform/Capabilities.h"
#include "Platform/Environment.h"
#include "Scene/SceneEditorController.h"
#include "Types/PathUtils.h"

#include <optional>
#include <utility>

namespace GameEngine
{

bool EditorApplication::ShouldIdleWorldPathForProjectPicker() const
{
    // Only a host that owns the frame loop needs the world path parked: there a
    // cold first frame behind the picker starves the picker of input. Where the
    // editor pumps its own loop the world keeps rendering behind the picker.
    // Without a project, a dialog in front of the hidden picker needs the same.
    if (!Platform::HostDrivesFrameLoop() || !m_ProjectPickerModal)
        return false;
    return m_ProjectPickerModal->IsVisible() ||
           (EngineCore::GetInstance().IsWorkspaceRootFallback() && m_SceneEditor && m_SceneEditor->IsAnyModalOpen());
}

void EditorApplication::SyncWorldPathForProjectPicker()
{
    const bool idle = ShouldIdleWorldPathForProjectPicker();
    if (idle == m_WorldPathIdledForProjectPicker)
        return;
    m_WorldPathIdledForProjectPicker = idle;
    EngineCore::GetInstance().SetRenderingLoopAutoDrive(!idle);
    if (idle)
        Logger::Log::Info("Editor: idling world path while the project picker is open");
    else
        Logger::Log::Info("Editor: resuming world path after project picker closed");
}

void EditorApplication::ShowPickerAfterNotice()
{
    if (!m_ProjectPickerModal)
        return;
    m_ProjectPickerModal->Show();
    // Without an open project there is nothing to go back to.
    m_ProjectPickerModal->SetShowButtons(!EngineCore::GetInstance().IsWorkspaceRootFallback());
}

void EditorApplication::ShowStartupNotice()
{
    if (m_StartupNoticeText.empty())
        return;
    Logger::Log::Error("Editor: {}. {}", m_StartupNoticeTitle, m_StartupNoticeText);
    m_SceneEditor->ShowNoticeDialog(m_StartupNoticeTitle, m_StartupNoticeText, [this]() { ShowPickerAfterNotice(); });
    // The picker would sit over the notice.
    if (m_ProjectPickerModal)
        m_ProjectPickerModal->Hide();
}

void EditorApplication::QueueDeferredStartupScene()
{
    const auto& config = GetConfig();
    if (!m_SceneEditor || config.WorkspaceDirectoryIsFallback || config.WorkspaceDirectory.empty())
        return;
    m_DeferredStartupSceneWorkspace = config.WorkspaceDirectory;
    m_DeferredStartupScene.clear();
    // Web host maps `?GE_EDITOR_STARTUP_SCENE=` (and WebMain seeds it from the
    // project's game.config when `?project=` is set) so a freshly planted
    // project actually opens its scene. Queue it for Update: doing the open
    // from Initialize is the same boot-open class the wasm last-project skip
    // avoids.
    if (std::optional<std::filesystem::path> startupScene = Platform::EnvironmentPath("GE_EDITOR_STARTUP_SCENE"))
        m_DeferredStartupScene = std::move(*startupScene);
    Logger::Log::Info("Editor: deferring startup scene for '{}' until the world path is settled",
                      PathToUtf8(m_DeferredStartupSceneWorkspace));
}

void EditorApplication::TryOpenDeferredStartupScene()
{
    if (m_DeferredStartupSceneWorkspace.empty() || !m_SceneEditor || m_IsShuttingDown)
        return;

    if (m_StartupFrameCount < GetConfig().StartupSceneOpenFrame)
        return;
    if (ShouldIdleWorldPathForProjectPicker())
        return;
    if (GetConfig().WorkspaceDirectoryIsFallback)
        return;

    const std::filesystem::path workspace =
        EngineCore::GetInstance().GetWorkspaceRoot().lexically_normal();
    const std::filesystem::path expected = m_DeferredStartupSceneWorkspace.lexically_normal();
    if (workspace.empty() || workspace != expected)
        return;

    m_DeferredStartupSceneWorkspace.clear();
    if (m_DeferredStartupScene.empty())
    {
        // Boot owns the interim scene; there are no outgoing edits to save.
        m_SceneEditor->OpenProjectStartupScene(workspace, /*outgoingChangesDiscarded=*/true);
        return;
    }

    Logger::Log::Info("Editor: opening GE_EDITOR_STARTUP_SCENE '{}'",
                      PathToNativeUtf8(m_DeferredStartupScene));
    const std::filesystem::path path = std::move(m_DeferredStartupScene);
    m_DeferredStartupScene.clear();
    m_SceneEditor->RequestOpenScene(path, /*additive=*/false);
}

} // namespace GameEngine

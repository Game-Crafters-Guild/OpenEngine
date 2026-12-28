#include "Scene/SceneThumbnailCapture.h"

#include "Editor/EditorPaths.h"
#include "Engine/Rendering/RenderServices.h"
#include "Engine/Rendering/ViewReadbackUtils.h"
#include "Image/Encode.h"
#include "Logger/Logger.h"
#include "Thumbnails/ThumbnailService.h"
#include "Core/Engine.h"
#include "JobSystem/WorkStealingThreadPool.h"
#include "Types/PathUtils.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <functional>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

namespace GameEngine::Editor
{

void SceneThumbnailCapture::RequestCapture(const std::filesystem::path& scenePath)
{
    m_Pending = true;
    m_PendingPath = scenePath;
}

void SceneThumbnailCapture::BeginReadbackRG(Rendering::RenderGraph::RGFrame& frame,
                                            uint32_t sceneViewId,
                                            Engine::Renderer::RenderServices* rs)
{
    if (!WantsCapture() || !rs || !rs->GetDevice() || sceneViewId == 0)
        return;
    const auto out = rs->GetPipelineOutputRG(frame, sceneViewId);
    if (!out.IsValid())
        return;
    m_Ticket = Rendering::RequestTextureReadbackRG(rs->GetDevice(), frame, out.Out,
                                                   "Editor.SceneThumbnail.Readback");
    if (m_Ticket)
    {
        // The pipeline's own stamp for what it wrote into FinalColor this frame,
        // carried to the PNG write rather than re-derived from the readback format.
        m_InFlightSpace = rs->GetPipelineOutputSpaceRG();
        m_InFlightPath = m_PendingPath;
        m_PendingPath.clear();
        m_Pending = false;
    }
}

void SceneThumbnailCapture::Poll(const ReadyCallback& onReady)
{
    // Stage 1: poll the GPU readback; when it resolves, kick off the background
    // PNG write.
    if (m_Ticket)
    {
        // A cancelled ticket (declaring frame abandoned) never resolves —
        // re-arm the pending request instead of wedging the capture.
        if (m_Ticket->IsConsumed())
        {
            m_Ticket = nullptr;
            m_InFlightSpace.reset();
            if (m_PendingPath.empty() && !m_InFlightPath.empty())
                m_PendingPath = std::move(m_InFlightPath);
            else
                m_InFlightPath.clear();
            m_Pending = !m_PendingPath.empty();
        }
        else
        {
            Rendering::ViewReadbackResult result;
            if (m_Ticket->TryGet(result))
            {
                m_Ticket = nullptr;
                if (m_InFlightSpace)
                    CommitResult(result, *m_InFlightSpace);
                else
                    Logger::Log::Warning(
                        "SceneThumbnailCapture: readback resolved without a source-space stamp — "
                        "thumbnail skipped");
                m_InFlightSpace.reset();
                m_InFlightPath.clear();
                m_Pending = !m_PendingPath.empty();
            }
        }
    }

    // Stage 2: poll the background PNG write's ready flag.
    std::string cachePath;
    std::string scenePath;
    {
        std::lock_guard<std::mutex> lock(m_Ready->Mutex);
        if (m_Ready->Flag)
        {
            cachePath = std::move(m_Ready->CachePath);
            scenePath = std::move(m_Ready->ScenePath);
            m_Ready->Flag = false;
        }
    }
    if (!cachePath.empty() && onReady)
        onReady(cachePath, scenePath);
}

void SceneThumbnailCapture::CommitResult(const Rendering::ViewReadbackResult& result,
                                         UI::UITextureSpace sourceSpace)
{
    const std::filesystem::path capturePath = !m_InFlightPath.empty() ? m_InFlightPath : m_PendingPath;
    if (capturePath.empty() || result.pixels.empty())
        return;

    const EditorProjectPaths projectPaths = GetCurrentEditorProjectPaths();
    if (projectPaths.thumbnailsRoot.empty())
        return;

    std::error_code ec;
    std::filesystem::create_directories(projectPaths.thumbnailsRoot, ec);
    if (ec)
        return;

    const std::filesystem::path cachePath =
        projectPaths.thumbnailsRoot / ThumbnailService::MakeSceneCacheFileName(capturePath);

    // The cache path goes to the UI's image loader as UTF-8 text; the files are written by path.
    const std::string cachePathText = PathToUtf8(cachePath);
    // Fixed-name project-card thumbnail: the picker reads this with a single
    // exists() (no directory walk), so it shows on web and always reflects the
    // latest load/save capture.
    const std::filesystem::path cardPath = projectPaths.thumbnailsRoot / "card.png";
    const std::string scenePathText = PathToNativeUtf8(capturePath);
    const Rendering::TextureFormat format = result.format;
    const uint32_t width = result.width;
    const uint32_t height = result.height;
    std::vector<uint8_t> pixels = result.pixels;

    EngineCore::GetInstance().GetJobSystem().EnqueueWork([ready = m_Ready, pixels = std::move(pixels), cachePath, cachePathText, cardPath, scenePathText, format, width, height,
                 sourceSpace]() mutable
    {
        // Normalize the readback to sRGB 8-bit RGBA via the shared converter, under
        // the space the pipeline stamped when the copy was declared.
        Rendering::ViewReadbackResult readback;
        readback.width = width;
        readback.height = height;
        readback.format = format;
        readback.pixels = std::move(pixels);
        std::vector<uint8_t> rgba8 = Rendering::ReadbackToRgba8Srgb(readback, sourceSpace);
        if (rgba8.empty())
        {
            Logger::Log::Warning("SceneThumbnailCapture: unhandled pixel format {}",
                                 static_cast<int>(format));
            return;
        }
        if (!Image::WritePngFile(cachePath, rgba8, width, height))
        {
            Logger::Log::Warning("SceneThumbnailCapture: failed to write '{}'", cachePathText);
            return;
        }

        Logger::Log::Info("Editor: wrote scene thumbnail '{}'", cachePathText);

        // Also update the fixed-name card thumbnail the picker reads without a walk.
        Image::WritePngFile(cardPath, rgba8, width, height);

        std::lock_guard<std::mutex> lock(ready->Mutex);
        ready->CachePath = cachePathText;
        ready->ScenePath = scenePathText;
        ready->Flag = true;
    }, JobSystem::JobPriority::Background);
}

} // namespace GameEngine::Editor

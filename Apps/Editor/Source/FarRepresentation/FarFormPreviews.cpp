#include "FarRepresentation/FarFormPreviews.h"

#include "Assets/FarRepresentationCache.h"
#include "Assets/TextureCook.h"
#include "Core/Engine.h"
#include "Engine/Rendering/RenderServices.h"
#include "Engine/Rendering/TextureService.h"
#include "JobSystem/WorkStealingThreadPool.h"
#include "Logger/Logger.h"
#include "Rendering/Utils/TextureUploadHelpers.h"
#include "Types/PathUtils.h"
#include "UI/UIManager.h"

#include <algorithm>
#include <format>
#include <span>
#include <string>
#include <vector>

namespace GameEngine::Editor
{

namespace
{

// The preview is the first atlas level whose side is at most this many texels.
constexpr uint64 kPreviewSide = 512u;
constexpr const char* kPreviewDebugName = "Editor.FarFormPreview";

const FarFormPreview kNoPreview;

} // namespace

// One decode of map 0 of a far form's file, on a job: its color and coverage at a small level, as sRGB RGBA8.
struct FarFormPreviews::Job
{
    std::filesystem::path File;
    GUID Model;
    FarCombination Combination;
    std::vector<uint8> Rgba;
    // The side of the decoded level in texels; 0 when the file did not read or decode.
    uint32 Side = 0;
    // What the file holds, for the preview's caption.
    uint32 FrameCount = 0;
    uint32 FrameSize = 0;
    uint64 FileBytes = 0;
};

struct FarFormPreviews::Preview
{
    // The file that the decode in flight, or the last failed decode, reads.
    std::filesystem::path Wanted;
    std::shared_ptr<Job> Decode;
    JobSystem::TaskHandle Task;
    // The decode of Wanted failed; it is not tried again until the file changes.
    bool Failed = false;
    // The made preview, its texture and the texture's side.
    FarFormPreview Made;
    Rendering::TextureHandle Texture;
    uint32 Side = 0;
};

FarFormPreviews::FarFormPreviews(Engine::Renderer::RenderServices& services)
    : m_Services(&services), m_ServicesAlive(services.LifetimeToken())
{
}

FarFormPreviews::~FarFormPreviews()
{
    for (auto& [identity, preview] : m_Previews)
        if (preview->Task.IsValid())
            preview->Task.Wait();
    for (JobSystem::TaskHandle& task : m_OrphanJobs)
        task.Wait();
    Release();
}

void FarFormPreviews::Ask(uint64 identity)
{
    if (!m_Previews.Contains(identity))
        m_Previews.InsertOrAssign(identity, std::make_unique<Preview>());
}

const FarFormPreview& FarFormPreviews::Update(uint64 identity, const std::filesystem::path& file, const GUID& model,
                                              const FarCombination& combination)
{
    std::unique_ptr<Preview>* found = m_Previews.Find(identity);
    if (!found || !m_Services)
        return kNoPreview;
    Preview& preview = **found;
    if (preview.Task.IsValid() && preview.Task.IsDone())
    {
        const Rendering::TextureHandle texture = MakeTexture(*preview.Decode);
        preview.Failed = !texture.IsValid();
        if (texture.IsValid())
        {
            RetireTexture(preview);
            const Job& decoded = *preview.Decode;
            preview.Made = {std::format("far-form-preview/{}", PathToUtf8(preview.Wanted.stem())), preview.Wanted,
                            decoded.FrameCount, decoded.FrameSize, decoded.FileBytes};
            preview.Texture = texture;
            preview.Side = decoded.Side;
        }
        preview.Task = {};
        preview.Decode.reset();
    }
    if (preview.Wanted != file)
    {
        StopDecode(preview);
        preview.Wanted = file;
        preview.Failed = false;
    }
    if (preview.Made.File != file && !preview.Task.IsValid() && !preview.Failed)
    {
        auto job = std::make_shared<Job>();
        job->File = file;
        job->Model = model;
        job->Combination = combination;
        preview.Decode = job;
        preview.Task = EngineCore::GetInstance().GetJobSystem().Submit([job] { Decode(*job); });
    }
    return preview.Made;
}

void FarFormPreviews::Forget(uint64 identity)
{
    std::unique_ptr<Preview>* preview = m_Previews.Find(identity);
    if (!preview)
        return;
    RetireTexture(**preview);
    StopDecode(**preview);
    m_Previews.Erase(identity);
}

void FarFormPreviews::Bind(uint64 windowId, UIManager& ui)
{
    std::erase_if(m_OrphanJobs, [](const JobSystem::TaskHandle& task) { return task.IsDone(); });
    TrackRound(windowId);
    Window* found = m_Windows.Find(windowId);
    Window& window = found ? *found : m_Windows.InsertOrAssign(windowId, Window{});
    // A new UI for the window means that its old UI is gone, and what that UI held with it.
    if (window.Ui != &ui)
        window.Bound.clear();
    window.Ui = &ui;
    window.Ticking = true;
    UnbindStale(window);
    DiscardUnheldRetired();
    for (const auto& [identity, preview] : m_Previews)
        if (preview->Texture.IsValid() && !Holds(window, preview->Texture))
        {
            ui.SetExternalTexture(preview->Made.Name, preview->Texture, preview->Side, preview->Side,
                                  UI::UITextureSpace::SrgbAuthored());
            window.Bound.push_back({preview->Made.Name, preview->Texture});
        }
}

void FarFormPreviews::Release()
{
    for (auto& [identity, preview] : m_Previews)
        RetireTexture(*preview);
    if (m_Services && Engine::Renderer::RenderServices::IsAlive(m_ServicesAlive) && m_Services->GetDevice())
        for (const Rendering::TextureHandle texture : m_Retired)
            m_Services->Textures().DiscardTextureDeferred(texture);
    m_Retired.clear();
    m_Windows.Clear();
    m_Services = nullptr;
}

void FarFormPreviews::Decode(Job& job)
{
    FarFormFile file;
    if (ReadFarFormFile(job.File, job.Model, job.Combination, nullptr, file) != FarFormStatus::Hit)
        return;
    uint64 side = static_cast<uint64>(file.Layout.FrameCount) * file.Layout.FrameSize;
    uint32 level = 0;
    while (side > kPreviewSide && level + 1 < file.Maps.Map0.size())
    {
        side /= 2u;
        ++level;
    }
    const Vector<uint8>& blocks = file.Maps.Map0[level];
    const uint32 texels = static_cast<uint32>(side);
    if (!DecodeBlockPayloadRGBA8(TextureFormat::BC7, texels, texels, blocks.data(), blocks.size(), job.Rgba))
        return;
    job.Side = texels;
    job.FrameCount = file.Layout.FrameCount;
    job.FrameSize = file.Layout.FrameSize;
    std::error_code sizeError;
    const uint64 bytes = std::filesystem::file_size(job.File, sizeError);
    job.FileBytes = sizeError ? 0u : bytes;
}

Rendering::TextureHandle FarFormPreviews::MakeTexture(const Job& job) const
{
    if (job.Side == 0)
        return {};
    const Rendering::TextureMipUploadEntry level{job.Rgba.data(), job.Rgba.size(), job.Side, job.Side};
    std::string refusal;
    const Rendering::TextureHandle texture = m_Services->Textures().CreateTextureFromMips(
        Rendering::TextureFormat::RGBA8_SRGB, std::span(&level, 1), kPreviewDebugName, refusal);
    if (!texture.IsValid())
        Logger::Log::Warning("Impostor preview of '{}' has no texture: {}", PathToUtf8(job.File.filename()), refusal);
    return texture;
}

void FarFormPreviews::RetireTexture(Preview& preview)
{
    if (preview.Texture.IsValid())
        m_Retired.push_back(preview.Texture);
    preview.Texture = {};
    preview.Made = {};
}

void FarFormPreviews::StopDecode(Preview& preview)
{
    if (preview.Task.IsValid())
        m_OrphanJobs.push_back(std::move(preview.Task));
    preview.Task = {};
    preview.Decode.reset();
}

void FarFormPreviews::TrackRound(uint64 windowId)
{
    if (std::find(m_Round.begin(), m_Round.end(), windowId) == m_Round.end())
    {
        m_Round.push_back(windowId);
        return;
    }
    for (auto& [id, window] : m_Windows)
        if (std::find(m_Round.begin(), m_Round.end(), id) == m_Round.end())
            window.Ticking = false;
    m_Round = {windowId};
}

bool FarFormPreviews::IsLive(const Binding& binding) const
{
    for (const auto& [identity, preview] : m_Previews)
        if (preview->Texture == binding.Texture && preview->Made.Name == binding.Name)
            return true;
    return false;
}

bool FarFormPreviews::Holds(const Window& window, Rendering::TextureHandle texture)
{
    for (const Binding& binding : window.Bound)
        if (binding.Texture == texture)
            return true;
    return false;
}

void FarFormPreviews::UnbindStale(Window& window)
{
    for (const Binding& binding : window.Bound)
        if (!IsLive(binding))
            window.Ui->RemoveExternalTexture(binding.Name);
    std::erase_if(window.Bound, [this](const Binding& binding) { return !IsLive(binding); });
}

void FarFormPreviews::DiscardUnheldRetired()
{
    for (const Rendering::TextureHandle texture : m_Retired)
        if (m_Services && !IsHeldByATickingWindow(texture))
            m_Services->Textures().DiscardTextureDeferred(texture);
    std::erase_if(m_Retired, [this](Rendering::TextureHandle texture) { return !IsHeldByATickingWindow(texture); });
}

bool FarFormPreviews::IsHeldByATickingWindow(Rendering::TextureHandle texture) const
{
    for (const auto& [id, window] : m_Windows)
        if (window.Ticking && Holds(window, texture))
            return true;
    return false;
}

} // namespace GameEngine::Editor

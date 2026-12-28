#include "Assets/Textures/EmbeddedTextureLoad.h"

#include "Assets/AssetDecodeCancellation.h"
#include "Assets/AssetIOService.h"
#include "Assets/AssetLoadStep.h"
#include "Assets/AssetManager.h"
#include "Assets/TextureAsset.h"
#include "Logger/Logger.h"
#include "Types/PathUtils.h"

#include <exception>
#include <memory>
#include <string_view>
#include <utility>

namespace GameEngine {

namespace
{
void ReportEmbeddedLoadFailure(const EmbeddedTextureLoad& load, std::string_view reason)
{
    if (!load.CancelRequested->load(std::memory_order_acquire))
        Logger::Log::Error("Embedded image '{}' did not load: {}", PathToNativeUtf8(load.DisplayPath), reason);
}

// The decode of `load`, inside its decode job. Null when it failed, with one error line, or was cancelled.
SharedPtr<TextureAsset> DecodeEmbeddedTexture(AssetManager& manager, const EmbeddedTextureLoad& load)
{
    if (load.CancelRequested->load(std::memory_order_acquire))
        return nullptr;
    const AssetManager::ScopedThreadAssetManager current(&manager);
    const ScopedAssetDecodeCancellation cancellation(load.CancelRequested);
    try
    {
        auto texture = MakeShared<TextureAsset>(load.Key, load.DisplayPath);
        return texture->LoadEmbeddedSource(load.Bytes) ? texture : nullptr;
    }
    catch (const std::exception& error)
    {
        // An allocation the size of an 8K float texture can fail.
        ReportEmbeddedLoadFailure(load, error.what());
        return nullptr;
    }
}

// Gives the owner of `load` its texture, or null. An owner that throws (an allocation failed) gets one error
// line: the callers still end the load, which AssetManager::Shutdown waits for.
void TellOwner(const EmbeddedTextureLoad& load, SharedPtr<TextureAsset> texture)
{
    try
    {
        load.OnLoaded(std::move(texture));
    }
    catch (...)
    {
        Logger::Log::Error("Embedded image '{}': its load ended, but the result was not taken. Reload the model to "
                           "load the image again",
                           PathToNativeUtf8(load.DisplayPath));
    }
}
} // namespace

void AssetManager::LoadEmbeddedTexture(EmbeddedTextureLoad embedded)
{
    const auto load = std::make_shared<EmbeddedTextureLoad>(std::move(embedded));
    if (!m_IOService)
    {
        ReportEmbeddedLoadFailure(*load, "the asset manager has no job system");
        TellOwner(*load, nullptr);
        return;
    }

    m_ActiveReloadJobCount.fetch_add(1, std::memory_order_acq_rel);
    AssetIOService::ReadRequest request;
    request.AssetGuid = load->Key;
    request.Metadata.Guid = load->Key;
    request.Metadata.Type = AssetType::Texture; // takes a texture slot of the decode gate
    request.Metadata.Path = load->DisplayPath;
    request.CancelRequested = load->CancelRequested;
    request.NextLoadStep = [this, load](AssetLoadState& state)
    { return TextureAsset::NextEmbeddedLoadStep(*load, state, m_Registry); };
    request.ProcessData = [this, load](ByteBuffer) -> SharedPtr<Asset>
    {
        const SharedPtr<TextureAsset> texture = DecodeEmbeddedTexture(*this, *load);
        TellOwner(*load, texture);
        FinishReloadJob();
        return texture;
    };
    request.OnFailure = [this, load](const String& error)
    {
        ReportEmbeddedLoadFailure(*load, error);
        TellOwner(*load, nullptr);
        FinishReloadJob();
    };
    m_IOService->SubmitRead(std::move(request));
}

void AssetManager::CancelEmbeddedTextureLoad(const std::shared_ptr<std::atomic<bool>>& cancelRequested)
{
    cancelRequested->store(true, std::memory_order_release);
    if (m_IOService)
        m_IOService->CancelRequest(cancelRequested);
}

} // namespace GameEngine

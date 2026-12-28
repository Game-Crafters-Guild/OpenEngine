#pragma once

#include "AssetCore/GUID.h"
#include "Assets/TextureCook.h"
#include "Types/ByteBuffer.h"
#include "Types/Types.h"

#include <atomic>
#include <filesystem>
#include <functional>
#include <memory>

namespace GameEngine {

class TextureAsset;

// One load of an image that a model file embeds (AssetManager::LoadEmbeddedTexture).
struct EmbeddedTextureLoad
{
    GUID Key;       // names the texture, its artifact and this load (EmbeddedTextureKey)
    GUID ModelGuid; // the artifact is in the derived cache of this model's source
    // Names the image in messages, and its extension is the image's encoding. No file has this path.
    std::filesystem::path DisplayPath;
    ByteBuffer Bytes;       // the encoded image
    uint64 ContentHash = 0; // FNV-1a 64 of Bytes
    TextureCookInputs Inputs;
    // The identity of this load for AssetManager::CancelEmbeddedTextureLoad. Never null.
    std::shared_ptr<std::atomic<bool>> CancelRequested;
    // Runs once, on a worker or inside the call that starts or cancels the load. Null: the load failed, with
    // one error line, or was cancelled.
    std::function<void(SharedPtr<TextureAsset>)> OnLoaded;
};

} // namespace GameEngine

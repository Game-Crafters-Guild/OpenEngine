#include "Assets/BinaryAsset.h"
#include "FileSystem/SharedFileRead.h"
#include "Assets/AssetManager.h"
#include "Logger/Logger.h"
#include "Types/PathUtils.h"

namespace GameEngine {

BinaryAsset::BinaryAsset(const GUID& guid, const std::filesystem::path& path, AssetType type)
    : Asset(guid, type, path)
{
}

BinaryAsset::~BinaryAsset() {
    Unload();
}

bool BinaryAsset::Load() {
    if (GetState() == AssetState::Loaded) {
        return true;
    }

    SetState(AssetState::Loading);
    Logger::Log::Info("Loading binary asset: {}", PathToNativeUtf8(GetPath()));

    if (!Exists()) {
        Logger::Log::Error("Binary file does not exist: {}", PathToNativeUtf8(GetPath()));
        SetState(AssetState::Failed);
        return false;
    }

    // Read file data
    ByteBuffer fileData;
    if (!ReadFileBytesShared(GetPath(), fileData)) {
        Logger::Log::Error("Failed to read binary file: {}", PathToNativeUtf8(GetPath()));
        SetState(AssetState::Failed);
        return false;
    }

    return LoadFromData(fileData);
}

bool BinaryAsset::LoadFromData(std::span<const uint8> data) {
    if (GetState() == AssetState::Loaded) {
        return true;
    }

    SetState(AssetState::Loading);
    Logger::Log::Info("Loading binary asset from memory data: {}", GetName());

    if (data.empty()) {
        Logger::Log::Warning("Empty binary data provided for: {}", GetName());
        // Allow empty binary files
        m_Data = ByteBuffer();
        SetState(AssetState::Loaded);
        return true;
    }

    m_Data = ByteBuffer::CopyOf(data);

    SetState(AssetState::Loaded);
    Logger::Log::Info("Binary asset loaded successfully: {} ({} bytes)", GetName(), m_Data.Size());
    return true;
}

void BinaryAsset::Unload() {
    m_Data = ByteBuffer();
    SetState(AssetState::Unloaded);
    
    Logger::Log::Debug("Binary asset unloaded: {}", GetName());
}

Vector<uint8> BinaryAsset::GetDataCopy() const {
    return Vector<uint8>(m_Data.begin(), m_Data.end());
}

// BinaryAssetParser implementation
AssetParseResult BinaryAssetParser::Parse(const AssetMetadata& metadata, [[maybe_unused]] AssetManager& assetManager) {
    try {
        auto asset = std::make_shared<BinaryAsset>(metadata.Guid, metadata.Path, metadata.Type);
        return AssetParseResult(asset);
    }
    catch (const std::exception& e) {
        return AssetParseResult(false, "Failed to create binary asset: " + std::string(e.what()));
    }
}

} // namespace GameEngine

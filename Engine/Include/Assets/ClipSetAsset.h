#pragma once

#include "AssetCore/Asset.h"
#include "FileSystem/SharedFileRead.h"
#include "Serialization/JsonRead.h"

#include <filesystem>
#include <string>

#include <nlohmann/json.hpp>

namespace GameEngine {

// Lane-based clip arrangement asset (.clipset JSON).
// Stores the parsed JSON document; consumers (e.g. AnimationWindowPanel) own
// the schema and convert to/from their own model types.
class ClipSetAsset : public Asset
{
public:
    ClipSetAsset(const GUID& guid, const std::filesystem::path& path)
        : Asset(guid, AssetType::ClipSet, path) {}

    // Reads the game's packed content first, else the disk (ReadFileTextShared).
    bool Load() override
    {
        String text;
        if (!ReadFileTextShared(GetPath(), text))
            return false;
        return ParseJson(text);
    }

    bool LoadFromData(std::span<const uint8> data) override
    {
        return ParseJson(std::string(reinterpret_cast<const char*>(data.data()), data.size()));
    }

    void Unload() override
    {
        m_Doc = nlohmann::json{};
    }

    const nlohmann::json& GetDocument() const { return m_Doc; }

private:
    bool ParseJson(const std::string& text)
    {
        // Without an exception: the web build ends at one.
        std::string error;
        return Serialization::ParseJson(text, m_Doc, error) && m_Doc.is_object();
    }

    nlohmann::json m_Doc;
};

} // namespace GameEngine

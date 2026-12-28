#pragma once

#include "AssetCore/Asset.h"
#include "FileSystem/SharedFileRead.h"

#include <filesystem>
#include <string>

#include <nlohmann/json.hpp>

namespace GameEngine {

// Pose-graph asset (.animgraph JSON). Nested AnimationGraphSerializer
// documents use `rootNode`. Authoring Graph::Model documents use `nodes`
// (compiled at instantiate when `rootNode` is absent).
class AnimationGraphAsset : public Asset
{
public:
    AnimationGraphAsset(const GUID& guid, const std::filesystem::path& path)
        : Asset(guid, AssetType::AnimationGraph, path) {}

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
    void SetDocument(nlohmann::json doc) { m_Doc = std::move(doc); }

private:
    bool ParseJson(const std::string& text)
    {
        try
        {
            m_Doc = nlohmann::json::parse(text);
            return m_Doc.is_object();
        }
        catch (const std::exception&)
        {
            m_Doc = nlohmann::json{};
            return false;
        }
    }

    nlohmann::json m_Doc;
};

} // namespace GameEngine

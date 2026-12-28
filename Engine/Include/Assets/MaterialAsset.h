#pragma once

#include "AssetCore/Asset.h"
#include "Rendering/Materials/MaterialDocument.h"

#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <nlohmann/json_fwd.hpp>

namespace GameEngine {

// Serialize a MaterialDocument to JSON (schemaVersion 3).
nlohmann::json SerializeMaterialDocument(const MaterialDocument& doc);

// True when a texture value of a material document is a path: the file names the texture by its path only, and the
// load found no texture there. False for an empty value, a GUID and an image of the model ("__embedded:N").
bool IsTexturePath(std::string_view textureValue);

// Text-based material asset (.material JSON, schemaVersion 2 or 3).
class MaterialAsset : public Asset
{
public:
    MaterialAsset(const GUID& guid, const std::filesystem::path& path)
        : Asset(guid, AssetType::Material, path)
    {
    }

    bool Load() override;
    bool LoadFromData(std::span<const uint8> data) override;
    void Unload() override;

    const MaterialDocument& GetDocument() const { return m_Doc; }
    const std::vector<std::string>& GetErrors() const { return m_Errors; }

    // The root of the asset source of the file, for a load with no AssetManager on the thread (the export's cook): a
    // path that a MaterialX document names walks up only inside it. A load with an AssetManager asks its registry.
    void SetSourceRoot(std::filesystem::path sourceRoot) { m_SourceRoot = std::move(sourceRoot); }

protected:
    // A refused file leaves the last good document in memory, and the state says Failed until the file loads.
    bool ReloadFromData(std::span<const uint8> data) override;

private:
    // Reads the bytes of a material file into `outDocument`, and the reasons of a refusal into `outErrors`.
    bool ParseDocument(std::span<const uint8> data, MaterialDocument& outDocument,
                       std::vector<std::string>& outErrors) const;
    bool ParseFromText(std::string_view text, const std::filesystem::path& sourcePathForRelativeErrors,
                       MaterialDocument& outDocument, std::vector<std::string>& outErrors) const;

private:
    MaterialDocument m_Doc{};
    std::vector<std::string> m_Errors;
    std::filesystem::path m_SourceRoot;
};

} // namespace GameEngine


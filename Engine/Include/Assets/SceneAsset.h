#pragma once

#include "AssetCore/Asset.h"
#include <string>

namespace GameEngine
{

// Human-readable scene text: a scene (.scene, AssetType::Scene) or a prefab (.prefab,
// AssetType::Prefab), which share one grammar. This is primarily an editor-authoring format.
// SceneLoader reads the scene file itself and makes its entities in a world.
class SceneAsset final : public Asset
{
  public:
    SceneAsset(const GUID& guid, const std::filesystem::path& path, AssetType type)
        : Asset(guid, type, path)
    {
    }

    bool Load() override;
    bool LoadFromData(std::span<const uint8> data) override;
    void Unload() override;

    const std::string& GetText() const { return m_Text; }

  private:
    std::string m_Text;
};

} // namespace GameEngine


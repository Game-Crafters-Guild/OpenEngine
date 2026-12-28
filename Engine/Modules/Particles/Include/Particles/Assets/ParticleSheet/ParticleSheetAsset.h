#pragma once

#include "AssetCore/Asset.h"
#include "Particles/Assets/ParticleSheet/ParticleSheetDocument.h"

#include <filesystem>
#include <memory>
#include <span>
#include <string>

namespace GameEngine
{
class AssetManager;
}

namespace GameEngine::Particles
{

/// A Particle Sheet (.particlesheet): the textures that give a Lit particle its cells and its light from each side.
/// A refused reload keeps the last valid document, and Error says what is wrong.
class ParticleSheetAsset final : public Asset
{
  public:
    ParticleSheetAsset(const GUID& guid, const std::filesystem::path& path);

    bool Load() override;
    bool LoadFromData(std::span<const uint8> data) override;
    void Unload() override;

    /// The document as last loaded, or null before a valid one was.
    const ParticleSheetDocument* Document() const { return m_Document.get(); }
    /// Why the last load or reload was refused; empty after one that succeeded.
    const std::string& Error() const { return m_Error; }
    bool KeptAfterRefusal() const override { return m_Document && !m_Error.empty(); }
    /// Steps each time the asset takes a new document, so a reader rebuilds only on a change.
    uint64 Revision() const { return m_Revision; }

    /// The sheet with each texture's reference resolved in `assets`: a GUID as written, a path to the GUID the
    /// registry gives it. A path that resolves nowhere gives a null GUID.
    ParticleSheet Resolve(AssetManager& assets) const;

  protected:
    bool ReloadFromData(std::span<const uint8> data) override;

  private:
    bool Adopt(std::span<const uint8> bytes);

    std::shared_ptr<const ParticleSheetDocument> m_Document;
    std::string m_Error;
    uint64 m_Revision = 0;
};

} // namespace GameEngine::Particles

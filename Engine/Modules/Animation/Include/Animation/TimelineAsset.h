#pragma once

#include "AssetCore/Asset.h"

#include <filesystem>
#include <memory>
#include <span>

namespace GameEngine::Animation
{

struct CompiledTimeline;

/// A .timeline file, checked and compiled once on each load and reload. A refused file fails the load
/// with one error that names the file, track, field and allowed values; a refused reload keeps the last.
class TimelineAsset : public ::GameEngine::Asset
{
  public:
    TimelineAsset(const ::GameEngine::GUID& guid, const std::filesystem::path& path);

    bool Load() override;
    bool LoadFromData(std::span<const uint8> data) override;
    void Unload() override;

    /// The compiled timeline, or null when the asset is not loaded. A reload replaces the object
    /// and does not change one already returned.
    std::shared_ptr<const CompiledTimeline> GetCompiled() const { return m_Compiled; }

  protected:
    bool ReloadFromData(std::span<const uint8> data) override;

  private:
    // Keeps `compiled` and sets the state from it: Loaded, or Failed when it is null.
    bool Adopt(std::shared_ptr<const CompiledTimeline> compiled);

    std::shared_ptr<const CompiledTimeline> m_Compiled;
};

} // namespace GameEngine::Animation

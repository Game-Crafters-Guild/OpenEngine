#pragma once

#include "Types/Types.h"

#include <cstddef>
#include <vector>

namespace GameEngine::Engine::Renderer
{
/// The skin matrices of one runtime: 16 floats for each skin joint, column-major and model-relative.
/// Reads as a const vector. Two palettes with the same version hold the same matrices.
class SkinPalette
{
  public:
    SkinPalette() = default;
    // Copy only: after a move, the source would keep its version without its matrices.
    SkinPalette(const SkinPalette&) = default;
    SkinPalette& operator=(const SkinPalette&) = default;

    size_t size() const { return m_Matrices.size(); }
    bool empty() const { return m_Matrices.empty(); }
    const float& operator[](size_t index) const { return m_Matrices[index]; }
    operator const std::vector<float>&() const { return m_Matrices; }

    /// The matrices for a writer, under a new version. Call it for each write and do not keep the reference:
    /// SkinPaletteAtlas does not see a write that comes after it read the version.
    std::vector<float>& Write();

    /// Unique to one Write in the process; 0 before the first Write. A copy keeps the version of its source.
    uint64 GetVersion() const { return m_Version; }

  private:
    std::vector<float> m_Matrices;
    uint64 m_Version = 0;
};
} // namespace GameEngine::Engine::Renderer

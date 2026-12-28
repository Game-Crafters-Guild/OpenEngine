#include "Engine/Rendering/SkinPalette.h"

#include <atomic>

namespace GameEngine::Engine::Renderer
{
namespace
{
// Defined here and not in the header, so that the engine library and its hosts draw from one sequence.
std::atomic<uint64> s_LastPaletteVersion{0};
} // namespace

std::vector<float>& SkinPalette::Write()
{
    m_Version = s_LastPaletteVersion.fetch_add(1, std::memory_order_relaxed) + 1;
    return m_Matrices;
}
} // namespace GameEngine::Engine::Renderer

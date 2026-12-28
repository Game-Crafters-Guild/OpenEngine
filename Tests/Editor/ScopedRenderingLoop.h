#pragma once

#include "Core/Engine.h"

namespace GameEngine::Engine::Renderer
{
class RenderServices;
}

namespace GameEngine::EditorTesting
{

/// Enables the engine rendering loop against a stack RenderServices and disables it on destruction,
/// so an early assertion never leaves EngineCore pointing at a destroyed RenderServices.
class ScopedRenderingLoop
{
  public:
    explicit ScopedRenderingLoop(Engine::Renderer::RenderServices& renderServices)
        : m_Enabled(EngineCore::GetInstance().EnableRenderingLoop(&renderServices))
    {
    }

    ~ScopedRenderingLoop() { Disable(); }

    ScopedRenderingLoop(const ScopedRenderingLoop&) = delete;
    ScopedRenderingLoop& operator=(const ScopedRenderingLoop&) = delete;

    bool IsEnabled() const { return m_Enabled; }

    void Disable()
    {
        if (!m_Enabled)
            return;
        EngineCore::GetInstance().DisableRenderingLoop();
        m_Enabled = false;
    }

  private:
    bool m_Enabled = false;
};

} // namespace GameEngine::EditorTesting

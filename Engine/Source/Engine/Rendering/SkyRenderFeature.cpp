#include "Engine/Rendering/SkyRenderFeature.h"

#include "Core/ApplicationPaths.h"
#include "Engine/Rendering/SkyBackdrop.h"
#include "Types/Fnv1a.h"

namespace GameEngine
{
namespace Engine::Renderer
{
using namespace ::GameEngine::Rendering;

bool SkyRenderFeature::Initialize(Rendering::IDevice* device)
{
    if (m_Initialized)
        return true;

    // The renderer loads engine-owned sky art (the moon) from the staged asset tree.
    // Resolving the install layout is the host's job: the rendering module has no
    // dependency that can answer where this process was installed.
    SkyRenderer::Config config{};
    config.installAssetsRoot = ApplicationPaths::GetInstallAssetsRoot();

    if (!m_Renderer.Initialize(device, config))
        return false;

    m_Initialized = true;
    return true;
}

void SkyRenderFeature::FillScatteringAtmosphere(const Rendering::SkySettings& settings,
                                               Rendering::AtmosphereParametersGPU& atmo)
{
    Rendering::SkyRenderer::FillAtmosphere(atmo, settings.planet, settings.aerosol);
    atmo.groundAlbedo[0] = settings.groundAlbedo.r;
    atmo.groundAlbedo[1] = settings.groundAlbedo.g;
    atmo.groundAlbedo[2] = settings.groundAlbedo.b;
}

void SkyRenderFeature::SetSettings(const Rendering::SkySettings& settings, const Rendering::SkySunState& sunState)
{
    m_Settings = settings;
    m_SunState = sunState;
    m_HasSettings = true;
    if (ClassifySkyBackdrop(settings) == SkyBackdropKind::Atmosphere)
    {
        FillScatteringAtmosphere(settings, m_ScatteringAtmosphere);
        m_ScatteringDigest = Hashing::Fnv1a64(&m_ScatteringAtmosphere, sizeof(m_ScatteringAtmosphere));
    }
}

void SkyRenderFeature::ClearActiveSettings()
{
    m_HasSettings = false;
}

} // namespace Engine::Renderer
} // namespace GameEngine

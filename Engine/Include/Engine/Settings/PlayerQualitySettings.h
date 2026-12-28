#pragma once

#include "Engine/Rendering/AmbientOcclusion/GtaoQuality.h"
#include "Engine/Rendering/AntiAliasing.h"
#include "Engine/Rendering/DynamicResolutionController.h"
#include "Engine/Rendering/MeshLODThresholds.h"
#include "Engine/Rendering/PostProcessSettings.h"

namespace GameEngine::Settings
{

/// The quality values a player can change, as the engine's own types. Each field has one row
/// (PlayerSettings::GetRows) that gives its label, its unit and its choices or range.
struct PlayerQualitySettings
{
    /// The host gives the game's mode. An unchosen mode takes the device default then.
    Engine::Renderer::AntiAliasingMode AntiAliasing = Engine::Renderer::AntiAliasingMode::TAA;
    /// 1, 2, 4 or 8. Used only when AntiAliasing is MSAA.
    uint32 MsaaSamples = Engine::Renderer::kDefaultMsaaSampleCount;
    /// Used only when AntiAliasing is FXAA or TemporalFXAA.
    Engine::Renderer::FxaaQuality FxaaQuality = Engine::Renderer::FxaaQuality::Quality;
    /// Off draws at the window's resolution, Fixed at RenderScale, Dynamic keeps the target rate.
    Engine::Renderer::DynamicResolutionMode RenderScaleMode =
        Engine::Renderer::DynamicResolutionMode::Off;
    /// The part of the window's resolution to draw at. Used only when RenderScaleMode is Fixed.
    float RenderScale = 1.0f;
    /// Frames per second. Used only when RenderScaleMode is Dynamic.
    float DynamicResolutionTargetFps = 60.0f;
    /// On a high-density screen (Retina), draw the world at every pixel. Off draws it at one pixel per point and
    /// scales it up; the UI stays at every pixel unless the upscale and the view finalize both decline.
    bool DrawWorldAtFullDensity = false;
    /// Screen-space error in pixels before a mesh changes to a simpler level of detail.
    float LodErrorBudgetPx = Rendering::kDefaultLodErrorBudgetPx;
    /// The most a scene may spend on screen-space reflections. Not used with 2 or more MSAA samples, which
    /// draw without them.
    Engine::Renderer::ScreenSpaceReflectionsLimit ReflectionsLimit =
        Engine::Renderer::ScreenSpaceReflectionsLimit::High;
    /// The most a scene may spend on ambient occlusion.
    Engine::Renderer::AmbientOcclusionLimit AmbientOcclusionLimit = Engine::Renderer::AmbientOcclusionLimit::High;

    bool operator==(const PlayerQualitySettings&) const = default;
};

} // namespace GameEngine::Settings

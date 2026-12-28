#pragma once

#include "Rendering/Camera/CameraTypes.h"

namespace GameEngine::Engine::Renderer
{

// A horizontal square around the eye of `View` that a reader of the view's sun cascades samples and keeps from one
// frame to the next (the ocean's water shadow field). Each cascade's caster outline holds it, as it holds the sun
// glare's column (ShadowMapRenderFeature::SetEyeReaderSquares).
struct CascadeEyeReaderSquare
{
    Rendering::ViewId View = 0;
    // Half the side of the square, in world units.
    float HalfExtentWorld = 0.0f;
    // The height of the square in the frame of the cascade matrices, as the reader's lookups take it.
    float Height = 0.0f;
};

} // namespace GameEngine::Engine::Renderer

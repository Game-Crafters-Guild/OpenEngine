#pragma once

#include "InspectorRegistry.h"

#include <functional>
#include <span>
#include <string_view>

namespace GameEngine::Engine::Renderer
{
struct ExtractedLight;
}

namespace GameEngine
{

// A world's lights in the renderer's order (RenderServices::GetWorldLights).
using CloudShadowLights = std::function<std::span<const Engine::Renderer::ExtractedLight>()>;

// What keeps clouds that are asked to cast shadows from casting any on a world with `sortedLights`, and what to
// change, as the fixed text of a notice. Empty when the primary directional light casts light and shadows: the light
// the clouds' shadow follows.
std::string_view DescribeCloudShadowSun(std::span<const Engine::Renderer::ExtractedLight> sortedLights);

// Cast Shadows, Shadow Strength and Shadow Distance of the clouds on `ctx.Entity`. A change of Cast Shadows asks for
// the inspector to be rebuilt, and the two rows under it are inactive while it is off. With `lights`, a warning under
// the toggle shows DescribeCloudShadowSun while Cast Shadows is on, and follows both through the refresh callbacks.
void AddCloudShadowRows(const InspectorContext& ctx, CloudShadowLights lights);

} // namespace GameEngine

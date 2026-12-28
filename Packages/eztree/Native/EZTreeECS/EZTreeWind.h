#pragma once

#include "Components/Rendering/LocalBounds.h"
#include "Components/Transform.h"
#include "EZTree/EZTreeOptions.h"
#include "Engine/Rendering/WindField.h"
#include "Mathematics/Vector4.h"
#include "Wind/WindSettings.h"

#include <algorithm>
#include <numbers>

namespace GameEngine::EZTreeECS
{

// The selection mask and the tree material must move together. The field sets the
// world velocity, while the tree sets the frequency and scale of its own sway.
inline Mathematics::Vector3 ResolveTreeWind(const Engine::Renderer::WindField& field,
                                            const EZTree::WindOptions& options,
                                            const Components::WorldTransform& transform)
{
    if (!options.enabled)
        return {};

    // At the reference speed the displacement has length 1 / sqrt(2) in any direction.
    constexpr float32 kSpeedPerUnit = Wind::kVegetationReferenceSpeed * std::numbers::sqrt2_v<float32>;
    const auto velocity = field.SampleMean(transform.GetPosition()).Velocity;
    if (velocity.LengthSquared() == 0.0f)
        return {};

    const auto displacement = velocity / kSpeedPerUnit;
    const auto& axes = transform.Basis;
    using Mathematics::Vector3;
    return {Vector3::Dot(displacement, Vector3(axes[0]).NormalizeOrZero()),
            Vector3::Dot(displacement, Vector3(axes[1]).NormalizeOrZero()),
            Vector3::Dot(displacement, Vector3(axes[2]).NormalizeOrZero())};
}

struct TreeWindParameters
{
    Mathematics::Vector4 Strength;
    Mathematics::Vector4 Params;
};

// Use the same shader inputs for the material document, live material and selection mask.
inline TreeWindParameters MakeTreeWindParameters(const Mathematics::Vector3& localWind,
                                                 const EZTree::WindOptions& options,
                                                 const Components::LocalBounds* bounds, float strengthScale)
{
    const float height = bounds ? std::max(0.25f, bounds->Box.halfExtents.y * 2.0f) : 20.0f;
    const float baseY = bounds ? bounds->Box.center.y - bounds->Box.halfExtents.y : 0.0f;
    return {{localWind * strengthScale, options.enabled ? 1.0f : 0.0f},
            {std::max(options.frequency, 0.0f), std::max(0.001f, options.scale), height, baseY}};
}

} // namespace GameEngine::EZTreeECS

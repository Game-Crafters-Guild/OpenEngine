#pragma once

// AbiTransform.h - Reads the local pose (GE_ECS_Transform) that a script passes to the GE_* C ABI.

#include "Components/Transform.h"
#include "Scripting/ECSABI.h"

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstddef>
#include <iterator>
#include <type_traits>

namespace GameEngine::ScriptingAbi
{

static_assert(std::is_trivially_copyable_v<Components::Transform>,
              "TransformFromAbi copies GE_ECS_Transform into Components::Transform byte for byte");
static_assert(sizeof(GE_ECS_Transform) == sizeof(Components::Transform) &&
                  offsetof(GE_ECS_Transform, positionY) ==
                      offsetof(Components::Transform, Position) + offsetof(Mathematics::WorldPosition, Y) &&
                  offsetof(GE_ECS_Transform, positionZ) ==
                      offsetof(Components::Transform, Position) + offsetof(Mathematics::WorldPosition, Z) &&
                  offsetof(GE_ECS_Transform, basis) == offsetof(Components::Transform, Basis) &&
                  offsetof(GE_ECS_Transform, padding) == offsetof(Components::Transform, Padding),
              "GE_ECS_Transform has the layout of Components::Transform");

/// True when every value of `pose` is finite: the three position doubles and the nine basis floats.
inline bool IsFinitePose(const GE_ECS_Transform& pose)
{
    if (!std::isfinite(pose.positionX) || !std::isfinite(pose.positionY) || !std::isfinite(pose.positionZ))
        return false;
    return std::all_of(std::begin(pose.basis), std::end(pose.basis), [](float value) { return std::isfinite(value); });
}

/// The Components::Transform with the bytes of `pose`, its padding zero.
inline Components::Transform TransformFromAbi(const GE_ECS_Transform& pose)
{
    auto transform = std::bit_cast<Components::Transform>(pose);
    transform.Padding = 0u;
    return transform;
}

} // namespace GameEngine::ScriptingAbi

#pragma once

#include "ECS/ECS.h"

#include <cstdint>
#include <vector>

namespace GameEngine::ECS
{
class World;
}

namespace GameEngine::Editor
{

/// The spline of a SplineComponent: its type, its loop and its points, as SplineUndo::EncodeSplineConfig writes them.
/// The spline service holds the points and the component only names them, so the bytes of a component are no copy of
/// its spline. A paste and an undo step keep this copy beside the bytes.
struct CopiedSpline
{
    std::vector<std::uint8_t> Config; // empty: the component is no spline, or its spline is gone

    /// A component that has no spline yet gives a spline without points.
    static CopiedSpline Of(const ECS::World& world, ECS::EntityHandle entity);

    bool IsEmpty() const { return Config.empty(); }
    /// False when the clipboard text gave no spline, or a part of one.
    bool IsReadable() const;

    /// Writes the copy into the spline of `entity`, and makes that spline when the SplineComponent names none. Does
    /// nothing for an empty copy and for an entity without the component.
    void WriteTo(ECS::World& world, ECS::EntityHandle entity) const;

    bool operator==(const CopiedSpline&) const = default;
};

} // namespace GameEngine::Editor

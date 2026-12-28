#include "SceneView/Gizmos/GizmoUnitCircle.h"

#include "Mathematics/VectorOps.h"
#include "Types/FlatMap.h"

#include <cmath>
#include <cstddef>
#include <vector>

namespace GameEngine::Editor::SceneTools
{

using Mathematics::Vector2;

namespace
{

std::vector<Vector2> BuildUnitCircle(int segments)
{
    std::vector<Vector2> points;
    points.reserve(static_cast<std::size_t>(segments) + 1u);
    for (int i = 0; i < segments; ++i)
    {
        const float angle = static_cast<float>(i) / static_cast<float>(segments) * 2.0f * Mathematics::Pi;
        points.emplace_back(std::cos(angle), std::sin(angle));
    }
    points.push_back(points.front());
    return points;
}

} // namespace

std::span<const Vector2> UnitCircle(int segments)
{
    if (segments <= 0)
        return {};
    // An insert moves the vectors, which keep their storage: the spans handed out stay valid.
    static thread_local FlatMap<int, std::vector<Vector2>> s_Circles;
    std::vector<Vector2>& circle = s_Circles.GetOrInsert(segments);
    if (circle.empty())
        circle = BuildUnitCircle(segments);
    return circle;
}

} // namespace GameEngine::Editor::SceneTools

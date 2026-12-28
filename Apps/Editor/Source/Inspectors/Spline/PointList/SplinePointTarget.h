#pragma once

#include "ECS/Entity.h"
#include "SplineECS/SplineService.h"
#include "Types/Types.h"

namespace GameEngine::ECS
{
class World;
}
namespace GameEngine::Spline
{
class SplineData;
}

namespace GameEngine::Editor
{

class EditorChangeNotifications;
class UndoRedoService;

/// The spline whose control points an inspector section edits, and the services that an edit goes through.
struct SplinePointTarget
{
    SplineECS::SplineService* Splines = nullptr;
    SplineECS::SplineHandle Spline{};
    ECS::World* World = nullptr;
    ECS::EntityHandle Entity{};
    EditorChangeNotifications* Notifications = nullptr;
    UndoRedoService* Undo = nullptr;

    /// The spline's data; null when the spline is gone.
    GameEngine::Spline::SplineData* Data() const;
    /// Selects the knot of `point` in the Scene View.
    void Select(uint32 point) const;
    /// The point whose knot is selected in the Scene View; -1 with none of this spline.
    int32 SelectedPoint() const;
    /// Asks the Inspector to build the Spline section again.
    void RebuildSection() const;
};

} // namespace GameEngine::Editor

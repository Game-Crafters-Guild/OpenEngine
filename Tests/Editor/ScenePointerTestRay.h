#pragma once

#include "Mathematics/Vector3.h"
#include "Mathematics/WorldPosition.h"
#include "SceneView/SceneViewEvents.h"

namespace GameEngine::Editor::TestStubs
{

/// Sets the anchor and both rays of a test pointer event: `origin` is an offset from `anchor` (the world origin
/// by default), as PopulateScenePointerEvent writes them.
inline void SetTestPointerRay(SceneTools::ScenePointerEvent& event, const Mathematics::Vector3& origin,
                              const Mathematics::Vector3& direction, const Mathematics::WorldPosition& anchor = {})
{
    event.Anchor = anchor;
    event.AnchorRay = SceneTools::GizmoRay{origin, direction};
    event.Ray = Mathematics::WorldRay{anchor + origin, direction};
}

} // namespace GameEngine::Editor::TestStubs

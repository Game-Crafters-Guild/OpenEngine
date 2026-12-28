#pragma once

// The box of a test mesh's own vertices, which a loader computes and the LOD selection reads.

#include "Assets/ModelAsset.h"
#include "Mathematics/Geometry.h"
#include "MeshWindingSummary.h"

#include <cstddef>

namespace GameEngine::TestUtils {

inline Mathematics::AABB LevelZeroBox(const Mesh& mesh) {
    Mathematics::AABB box = Mathematics::AABB::Empty();
    for (const Vertex& vertex : mesh.Vertices)
        box.Expand(VertexPosition(vertex));
    return box;
}

// Sets the mesh's box, as a loader does. Without it, a mesh row takes no level's start from the level's error.
inline void SetLevelZeroBox(Mesh& mesh) {
    const Mathematics::AABB box = LevelZeroBox(mesh);
    for (size_t axis = 0; axis < 3; ++axis) {
        mesh.MinBounds[axis] = box.min[axis];
        mesh.MaxBounds[axis] = box.max[axis];
    }
}

} // namespace GameEngine::TestUtils

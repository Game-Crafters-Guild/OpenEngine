#pragma once

#include "Components/Transform.h"
#include "NavigationTriangles.h"
#include "PathfindingECS/Navigation.h"
#include "Types/Types.h"

#include <memory>
#include <vector>

namespace GameEngine
{
struct Mesh;
} // namespace GameEngine

namespace GameEngine::PathfindingECS
{

// What NavigationStaticGeometry is built from, taken out of the world when a bake starts: every
// collider shape and mesh renderer as its exact pose, its triangles in its own space (each distinct
// mesh once) and its bake source. One snapshot builds the geometry in any frame, on any thread.
struct NavigationGeometrySources
{
    // One distinct mesh in its own space. A collider shape and a model's mesh are copied into Triangles: a
    // reload replaces a model's meshes on the main thread. A generated mesh or a primitive does not change
    // while it is referenced, so the build reads it in place and nothing copies it.
    struct SourceMesh
    {
        NavigationTriangles Triangles;
        // The mesh the build reads instead of Triangles: a generated mesh, which Owner keeps alive, or a
        // primitive, which the process keeps. Null for a copied mesh.
        const Mesh* InPlace = nullptr;
        std::shared_ptr<const Mesh> Owner;
    };

    struct Instance
    {
        uint32 Mesh = 0;
        Components::WorldTransform Pose;
        Navigation::BakeSource Source;
        // True for closed solid colliders (box, sphere, capsule) whose interior is not walkable.
        bool SolidVolume = false;
    };

    // One per collider shape, one per distinct mesh; each has at least one triangle.
    std::vector<SourceMesh> Meshes;
    // The collider shapes, then the mesh renderers, each in the order it is gathered.
    std::vector<Instance> Instances;
};

} // namespace GameEngine::PathfindingECS

#pragma once

#include "Assets/RecordedMeshBounds.h"
#include "ECS/ECS.h"
#include "Mathematics/WorldPosition.h"
#include "Types/Types.h"

#include <chrono>
#include <limits>
#include <optional>
#include <span>
#include <vector>

// The order in which SceneResolveService asks for model files and binds landed models: first what somebody waits for,
// then what is largest on screen.
namespace GameEngine::Engine::Renderer
{

// How soon an entity needs its model: the largest side of its mesh over its distance to the nearest view point. A
// higher value comes first. An entity spawned one at a time comes before every entity of a scene, and an animated one
// before every other entity of its scene, because animation, sockets and scripts read its skeleton.
inline constexpr float32 kSpawnedUrgency = std::numeric_limits<float32>::infinity();
inline constexpr float32 kAnimatedUrgency = std::numeric_limits<float32>::max();
// 5 % of the view height at a vertical field of view of 60 degrees. From here on somebody sees that the model is not
// there.
inline constexpr float32 kVisibleUrgency = 0.0577f;

// An entity that waits for its model.
struct WaitingEntity
{
    ECS::EntityHandle Entity;
    float32 Urgency = 0.0f;
    float32 Size = 0.0f; // the largest side of its mesh, in meters; 0 when the next order is to place it
    Mathematics::WorldPosition Center;
    bool WasOfferedItsBox = false; // GiveNextRecordedBounds has looked at it
};

// Whether an entity, or one above it, has an Animator. It keeps the answer for each parent, so the entities of one
// parent walk up the hierarchy once: use one for one pass over a world that does not change.
class AnimatedHierarchy
{
  public:
    explicit AnimatedHierarchy(const ECS::World& world) : m_World(world) {}
    bool Holds(ECS::EntityHandle entity);

  private:
    const ECS::World& m_World;
    FastHashMap<ECS::EntityHandle, bool, ECS::EntityHandleHash> m_Parents;
};

// Writes the entity's size and place from the recorded boxes of its model. A mesh with no record gets the size that is
// visible from 200 m, so that distance alone orders the models whose records are not read, or not made yet.
void PlaceWaitingEntity(ECS::World& world, std::span<const RecordedMeshBounds> meshes, WaitingEntity& waiting);

// The places from which the world is seen: its enabled cameras, or the one place that the owner of the resolve gives.
class ResolveViewPoints
{
  public:
    void SetOnly(const Mathematics::WorldPosition& point) { m_Only = point; }

    // Reads the view points again, at most once a second. True when one of them is far from every point that the last
    // true answered for, so the order is out of date.
    bool HaveMoved(ECS::World& world, std::chrono::steady_clock::time_point now);

    // Reads the view points now.
    void Read(ECS::World& world, std::chrono::steady_clock::time_point now);

    bool HasAny() const { return !m_Points.empty(); }

    // For an entity that PlaceWaitingEntity placed. Its size alone when the world has no view point.
    float32 UrgencyOf(const WaitingEntity& waiting) const;

  private:
    std::vector<Mathematics::WorldPosition> m_Points; // that the present order was made for
    std::vector<Mathematics::WorldPosition> m_Before; // storage for HaveMoved
    std::optional<Mathematics::WorldPosition> m_Only;
    std::chrono::steady_clock::time_point m_NextRead;
};

} // namespace GameEngine::Engine::Renderer

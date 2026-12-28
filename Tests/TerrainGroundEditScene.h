#pragma once

#include "AssetCore/GUID.h"
#include "Components/Terrain/TerrainModifierBlend.h"
#include "Components/Terrain/TerrainModifierVolume.h"
#include "ECS/Entity.h"
#include "ECS/World.h"
#include "JobSystem/WorkStealingThreadPool.h"
#include "Mathematics/Vector3.h"
#include "TerrainECS/TerrainModifierSystem.h"
#include "TerrainECS/TerrainService.h"
#include "Types/Types.h"

#include <vector>

namespace GameEngine::TerrainTests
{

// The terrain and spline services for the time of one test.
class ScopedGroundServices
{
  public:
    ScopedGroundServices();
    ~ScopedGroundServices();
    ScopedGroundServices(const ScopedGroundServices&) = delete;
    ScopedGroundServices& operator=(const ScopedGroundServices&) = delete;
};

// One modifier volume of a ground edit test. Volumes of one priority bake in the order of their scene ids, and one that
// has no scene id yet, as before the first save, bakes after them.
struct GroundVolume
{
    uint32 Id = 0;
    Components::TerrainVolumeShape Shape = Components::TerrainVolumeShape::Circle;
    std::vector<Mathematics::Vector3> Points;   // of a spline shape, from the terrain's corner
    std::vector<float32> Radii;                 // the half width at each point; empty: Radius at all of them
    std::vector<Mathematics::Vector3> Tangents; // out of each point of a Bezier path; empty: a Catmull-Rom path
    bool Closed = false;                        // a path that ends where it starts
    float32 X = 0.0f;                           // of a circle, from the terrain's corner
    float32 Z = 0.0f;
    float32 Radius = 5.0f; // the half width of a spline shape
    float32 Falloff = 3.5f;
    float32 Priority = 0.0f;
    float32 Height = 0.0f; // the flatten's target of a circle, the offset of a height offset
    Components::TerrainModifierBlend Blend = Components::TerrainModifierBlend::Average;
    bool Offsets = false; // carries a height offset, not a flatten
    bool OwnPool = false;
    bool Claims = false;
    uint32 PaintLayer = 1;
    float32 GrassDensity = 0.0f;
    float32 GroundDarkening = 1.0f; // of the grass effect: how much of the grass's soil the color map keeps
    float32 ColorStrength = 0.0f;   // of a color effect; 0 carries none
    bool HasSceneId = true;
};

// A square of texels that a brush adds to a sculpt zone.
struct ZoneDab
{
    int32 FirstX = 0;
    int32 FirstZ = 0;
    int32 Size = 0;
    float32 Height = 0.0f;
};

// A sculpt zone's texels in the service. The scenes that show the zone share them.
constexpr uint32 kZoneTexelsPerSide = 129;
GUID MakeFlatZone();
void DabZone(const GUID& zone, const ZoneDab& dab);

// A tiled terrain with grass that darkens its ground, on a pool of four workers. The first two tiles on each axis hold
// their heights at full detail; a terrain of more tiles streams them in a game, and here they stay empty.
// ScopedGroundServices outlives it.
class GroundEditScene
{
  public:
    GroundEditScene(float32 sizeX, float32 sizeZ, float32 samplesPerMeter);
    ~GroundEditScene();
    GroundEditScene(const GroundEditScene&) = delete;
    GroundEditScene& operator=(const GroundEditScene&) = delete;

    // Makes the scene hold exactly `volumes`: adds and removes entities, and writes the others.
    void SetVolumes(const std::vector<GroundVolume>& volumes);

    // A sculpt zone of 200 m a side over (x, z) from the terrain's corner, above every volume.
    void AddZone(const GUID& zone, float32 x, float32 z);

    // A rules volume over the whole terrain, which paints by the slope and the height of the ground.
    void AddWholeTerrainRules();

    // One update of the modifier system.
    void Update();
    // Updates until the grass and the color map have followed the last edit.
    void Settle();

    // Settles and ends the job that measures the height range, which reads the stack of its edit until then.
    void SettleAndEndRangeJob();

    TerrainECS::TiledTerrainData& Tiled() { return *m_Tiled; }
    const TerrainECS::TerrainModifierSystem& System() const { return m_System; }

  private:
    struct Placed
    {
        GroundVolume Volume;
        ECS::EntityHandle Entity;
    };
    ECS::EntityHandle AddEntity(const GroundVolume& volume);
    void Write(ECS::EntityHandle entity, const GroundVolume& volume);
    void Remove(ECS::EntityHandle entity);

    // The pool outlives the world and the system, whose jobs run on it.
    JobSystem::WorkStealingThreadPool m_Pool;
    ECS::World m_World;
    TerrainECS::TerrainModifierSystem m_System;
    TerrainECS::TiledTerrainHandle m_Handle;
    TerrainECS::TiledTerrainData* m_Tiled = nullptr;
    std::vector<Placed> m_Placed;
};

} // namespace GameEngine::TerrainTests

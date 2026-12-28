#pragma once

#include "Components/Rendering/ParticleRenderer.h"
#include "Engine/Rendering/MeshGPURegistry.h"
#include "Mathematics/Matrix4x4.h"
#include "Mathematics/Vector3.h"
#include "Mathematics/Vector3Int.h"
#include "Particles/Rendering/ParticleDrawSort.h"
#include "Particles/Rendering/ParticleRenderData.h"
#include "Rendering/Core/GPUScene.h"
#include "Types/Types.h"

#include <array>
#include <span>
#include <vector>

namespace GameEngine::Engine::Renderer
{
class Material;
}

namespace GameEngine::Particles
{
struct CompiledParticleStack;
struct ParticleEmitterState;

/// What an emitter draws with, resolved from its renderer. Equal sources and equal particles build equal records.
struct ParticleDrawSource
{
    /// The emitter's renderer with the flipbook cells that the material samples.
    Components::ParticleRenderer Renderer{};
    /// Null while the emitter has no material to draw with. The build compares the pointer and never reads through it.
    const Engine::Renderer::Material* Material = nullptr;
    uint32 MaterialIndex = 0;
    /// The meshes that each particle draws, one record each, and how far each one reaches from the particle for unit
    /// size and scale. A sprite is one mesh that reaches 0.
    std::array<Rendering::MeshGPUHandle, Components::ParticleMaxMeshes> Meshes{};
    std::array<float, Components::ParticleMaxMeshes> MeshExtents{};
    uint32 MeshCount = 0;
    bool Sprite = true;
    /// The mesh of the trails, also when the particles draw meshes.
    Rendering::MeshGPUHandle SpriteMesh{};
    /// How far the material's wing flutter moves a mesh vertex, in meters.
    float FlutterReach = 0.0f;

    bool operator==(const ParticleDrawSource&) const = default;
};

/// What the views read of a record beside its ParticleRenderData.
struct ParticleDrawItem
{
    Rendering::MeshGPUHandle Mesh{};
    /// The emitter's index in ParticleDrawFrame::Emitters.
    uint32 Emitter = 0;
    /// The radius of the record's cull sphere, in meters.
    float Radius = 1.0f;
};

/// The range of records that an emitter fills. It is shorter than the emitter's records where the record budget ends.
struct ParticleRecordRange
{
    std::span<ParticleRenderData> Records;
    std::span<ParticleDrawItem> Items;
    std::span<ParticleDrawTie> Ties;
    uint32 Written = 0;

    bool IsFull() const { return Written == Records.size(); }
};

/// What the build keeps of an emitter from one frame to the next. While the emitter's particles and its source stay
/// the same, the emitter copies the records it built instead of building them again. It keeps at most the records of
/// one frame, which the record budget bounds, and its storage is reused.
struct ParticleKeptRecords
{
    /// Where the emitter's particles are drawn. They move on screen only when one of these changes: a paused emitter
    /// or simulation keeps all of them.
    struct Pose
    {
        double Elapsed = -1.0;
        float Interpolation = -1.0f;
        Mathematics::Vector3Int Sector{};
        Mathematics::Matrix4x4 Transform;

        bool operator==(const Pose&) const = default;
    };

    /// What the records are built from, apart from the views: equal inputs build equal records.
    struct Inputs
    {
        const CompiledParticleStack* Stack = nullptr;
        uint64 Revision = 0;
        Pose At;
        uint32 Amount = 0;
        bool LocalSpace = false;
        ParticleDrawSource Source;

        bool operator==(const Inputs&) const = default;
    };

    /// Copies the kept records into `range`, which has their size, as records of the emitter at `emitterIndex`.
    void CopyTo(ParticleRecordRange& range, uint32 emitterIndex) const;
    /// Keeps the records of `range`. The storage grows only when the emitter has more records than before.
    void Keep(const Inputs& builtFrom, const ParticleRecordRange& range);

    /// The pose of the emitter's last frame.
    Pose LastPose;
    Inputs BuiltFrom;
    std::vector<ParticleRenderData> Records;
    std::vector<ParticleDrawItem> Items;
    std::vector<ParticleDrawTie> Ties;
};

/// A world sector in the two words that a record holds it in.
struct PackedSector
{
    explicit PackedSector(const Mathematics::Vector3Int& sector)
    {
        Rendering::PackSector(sector.x, sector.y, sector.z, Word0, Word1);
    }

    /// `local`, a position in this sector, relative to the corner of `origin`.
    Mathematics::Vector3 RelativeTo(const Mathematics::Vector3Int& origin, const Mathematics::Vector3& local) const
    {
        return Rendering::SectorLocalPointRelativeTo(local, Word0, Word1, origin);
    }

    uint32 Word0 = 0;
    uint32 Word1 = 0;
};

/// How many records WriteRecords writes for the emitter when all of them fit.
uint32 CountRecords(const ParticleEmitterState& state, const ParticleDrawSource& source);

/// Writes the emitter's records into `range`, in order until it is full: one for each particle and mesh, then one for
/// each trail segment. `emitterIndex` is the emitter's index in ParticleDrawFrame::Emitters.
void WriteRecords(const ParticleEmitterState& state, const ParticleDrawSource& source, uint32 emitterIndex,
                  ParticleRecordRange& range);

/// The radius of a sphere around the emitter's position that holds the cull sphere of every record of this frame.
float RecordReach(const ParticleEmitterState& state, const ParticleDrawSource& source);

} // namespace GameEngine::Particles

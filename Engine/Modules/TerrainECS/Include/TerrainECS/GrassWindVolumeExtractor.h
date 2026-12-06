#pragma once

#include "ECS/ChangeFilter.h"
#include "Mathematics/WorldPosition.h"
#include "Rendering/Core/WindVolumeGPU.h"
#include "Types/Types.h"

#include <vector>

namespace GameEngine::ECS
{
class World;
}

namespace GameEngine
{

/// Per-tick GPU snapshot of the world's wind volumes for the terrain grass upload. It is built again only when
/// a WindVolume or WorldTransform column, the archetype layout or the blade frame origin changed.
/// The vector keeps its capacity across ticks.
class GrassWindVolumeExtractor
{
public:
    /// The volumes, each center as its offset from `bladeFrameOrigin`: the origin of the
    /// frame of the blade positions that the grass wind pass reads.
    const std::vector<Rendering::WindVolumeGPU>& Extract(ECS::World& world,
                                                         const Mathematics::WorldPosition& bladeFrameOrigin);

private:
    bool HasChangedSince(ECS::World& world) const;

    std::vector<Rendering::WindVolumeGPU> m_Volumes;
    Mathematics::WorldPosition m_BladeFrameOrigin{};
    ECS::ChangeGate m_Gate{};
    std::size_t m_StructuralVersion = 0;
    bool m_Primed = false;
};

} // namespace GameEngine

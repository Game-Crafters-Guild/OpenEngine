#pragma once

#include "Types/Types.h"
#include "Rendering/Core/WindVolumeGPU.h"
#include <vector>

namespace GameEngine::ECS
{
class World;
}

namespace GameEngine::Mathematics
{
struct WorldPosition;
}

namespace GameEngine::Engine::Renderer
{

struct ResolvedWind
{
    float32 VelocityX = 0.0f;
    float32 VelocityY = 0.0f;
    float32 VelocityZ = 0.0f;
    float32 Turbulence = 0.0f;
    float32 GustFrequency = 0.5f;
    float32 GustScale = 70.0f;
    float32 Weight = 0.0f;
};

class WindVolumeResolver
{
public:
    /// The wind at `point`: `baseWind` blended with every enabled wind volume in priority order.
    /// A volume's weight reads its offset from the volume center in the frame of
    /// `point.FrameAnchor()`, so the weight keeps its precision at any distance from the origin.
    static ResolvedWind ResolveAt(ECS::World& world,
                                  const Mathematics::WorldPosition& point,
                                  const ResolvedWind& baseWind = {});

    /// Write the enabled volumes into `out` (cleared first) in the CPU resolver's priority order, each center
    /// as its offset from `frameOrigin`, the origin of the consumer's position frame. `out` keeps its capacity.
    static void ExtractGPU(ECS::World& world,
                           const Mathematics::WorldPosition& frameOrigin,
                           std::vector<Rendering::WindVolumeGPU>& out);

    static uint64 QuantizedHash(const ResolvedWind& wind);
};

} // namespace GameEngine::Engine::Renderer

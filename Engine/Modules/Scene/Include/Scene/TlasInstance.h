#pragma once

#include "ECS/Entity.h"
#include "Rendering/RenderLayerMask.h"
#include "Types/Types.h"

namespace GameEngine::Scene
{

// Per-entity record passed to TLAS traversal callbacks. POD; no backend
// implementation bits leak through. Callers needing per-mesh data (BLAS,
// material, bounds) resolve via Entity through the existing registries.
struct TlasInstance
{
    GameEngine::ECS::EntityHandle Entity{};
    Rendering::RenderLayerMask    LayerMask    = Rendering::RenderLayerMask::All();
    uint8                         InstanceMask = 0xFFu;  // 8-bit projection of LayerMask for future HW RT
    uint8                         _pad[3]      = {};
};

}

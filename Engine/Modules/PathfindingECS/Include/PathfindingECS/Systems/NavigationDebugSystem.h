#pragma once
#include "ECS/Systems.h"
#include "Types/FlatMap.h"

namespace GameEngine::PathfindingECS
{

class NavigationDebugSystem : public ECS::ISystem
{
public:
    const char* GetName() const override { return "NavigationDebugSystem"; }
    void Update(ECS::World& world, float32 deltaTime) override;

private:
    FlatMap<uint64, uint32> m_GridVersionCache;
    bool m_LastShowCosts = false;
};

} // namespace GameEngine::PathfindingECS

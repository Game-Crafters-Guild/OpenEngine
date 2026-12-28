#pragma once

#include "ECSModules/Rendering/Systems/BoneSocketResolveSystem.h"

namespace GameEngine::Engine::Renderer
{
// The counts of resolves of BoneSocketResolveSystem, for the tests of its sockets and of its swing chains.
struct BoneSocketResolveSystemTestAccess
{
    static uint64 ResolveCount(const BoneSocketResolveSystem& system) { return system.m_ResolveCount; }
    static uint64 SwingResolveCount(const BoneSocketResolveSystem& system) { return system.m_SwingResolveCount; }
};
} // namespace GameEngine::Engine::Renderer

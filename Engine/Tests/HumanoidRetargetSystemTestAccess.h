#pragma once

#include "Animation/Humanoid/HumanoidRig.h"
#include "Animation/RetargetMap.h"
#include "AssetCore/GUID.h"
#include "Assets/ModelAsset.h"
#include "ECSModules/Rendering/Systems/HumanoidRetargetSystem.h"
#include "Engine/Rendering/RetargetBindings.h"
#include "Engine/Rendering/RetargetSourceResolver.h"

#include <algorithm>
#include <memory>
#include <mutex>

namespace GameEngine::Engine::Renderer
{
// The internals of HumanoidRetargetSystem and of its bindings and resolver that the tests read and seed.
struct HumanoidRetargetSystemTestAccess
{
    static void SeedCachedAssets(HumanoidRetargetSystem& system,
                                 const GUID& mapGuid,
                                 const Animation::RetargetMap* map,
                                 const GUID& srcModelGuid,
                                 std::shared_ptr<const Animation::HumanoidRig> srcRig,
                                 const GUID& tgtModelGuid,
                                 std::shared_ptr<const Animation::HumanoidRig> tgtRig)
    {
        system.m_Resolver.m_HipsBones.clear();
        // The test owns `map`: the cache holds a handle that owns nothing.
        system.m_Resolver.m_MapCache[mapGuid] = std::shared_ptr<const Animation::RetargetMap>(std::shared_ptr<void>{}, map);
        system.m_Resolver.m_RigCache[ModelAsset::DeriveHumanoidRigGuid(srcModelGuid)] = std::move(srcRig);
        system.m_Resolver.m_RigCache[ModelAsset::DeriveHumanoidRigGuid(tgtModelGuid)] = std::move(tgtRig);
    }
    // The target rig that the character of a target runtime id uses: the rig of the binding it used last. Null when
    // not resolved.
    static const Animation::HumanoidRig* TargetRig(const HumanoidRetargetSystem& system, uint32 runtimeId)
    {
        const auto it = system.m_Characters.find(runtimeId);
        if (it == system.m_Characters.end())
            return nullptr;
        const auto bindings = it->second.Bindings.Entries();
        const auto last = std::max_element(bindings.begin(), bindings.end(),
                                           [](const auto& a, const auto& b) { return a.LastUseFrame < b.LastUseFrame; });
        return last == bindings.end() ? nullptr : last->TargetRig;
    }
    // The map of the binding that the character of a target runtime id used last; null when no binding is
    // resolved. The binding holds the map.
    static const Animation::RetargetMap* Map(const HumanoidRetargetSystem& system, uint32 runtimeId)
    {
        const auto it = system.m_Characters.find(runtimeId);
        if (it == system.m_Characters.end())
            return nullptr;
        const auto bindings = it->second.Bindings.Entries();
        const auto last = std::max_element(bindings.begin(), bindings.end(),
                                           [](const auto& a, const auto& b) { return a.LastUseFrame < b.LastUseFrame; });
        return last == bindings.end() ? nullptr : last->Map.get();
    }
    // The GPU rig pair key of the binding that the character of a target runtime id used last, as the GPU route
    // builds it. A default key when no binding is resolved.
    static RetargetRigPairKey RigPairKey(const HumanoidRetargetSystem& system, uint32 runtimeId,
                                         uint32 targetSkeletonId)
    {
        const auto it = system.m_Characters.find(runtimeId);
        if (it == system.m_Characters.end())
            return {};
        const auto bindings = it->second.Bindings.Entries();
        const auto last = std::max_element(bindings.begin(), bindings.end(),
                                           [](const auto& a, const auto& b) { return a.LastUseFrame < b.LastUseFrame; });
        if (last == bindings.end() || !last->Map)
            return {};
        return HumanoidRetargetSystem::RigPairKey(*last, last->SourceSkeletonId, targetSkeletonId);
    }
    // The RetargetNode builds of the character of a target runtime id.
    static uint32 BuildGeneration(const HumanoidRetargetSystem& system, uint32 runtimeId)
    {
        const auto it = system.m_Characters.find(runtimeId);
        return it == system.m_Characters.end() ? 0 : it->second.Bindings.BuildGeneration();
    }
    // The joint count of the GPU dispatch that the character of a target runtime id holds; 0 when it holds none.
    static uint32 HeldGpuJointCount(const HumanoidRetargetSystem& system, uint32 runtimeId)
    {
        const auto it = system.m_Characters.find(runtimeId);
        if (it == system.m_Characters.end() || !it->second.HasHeldGpuParams)
            return 0;
        return it->second.HeldGpuParams.paletteJointCount;
    }
    // Runs the drain of the queued asset events, as the next update does before it touches a character.
    static void DrainEvents(HumanoidRetargetSystem& system) { system.DrainHotReloadEvents(); }
    // Queues a rig event, as an asset event callback does on its own thread.
    static void QueueRig(HumanoidRetargetSystem& system, const GUID& rig) { system.m_Resolver.QueueRigReload(rig); }
    // The rig events that wait for a drain.
    static size_t QueuedRigs(HumanoidRetargetSystem& system)
    {
        std::lock_guard<std::mutex> lock(system.m_Resolver.m_PendingReloadMutex);
        return system.m_Resolver.m_PendingRigReloads.size();
    }
};
} // namespace GameEngine::Engine::Renderer

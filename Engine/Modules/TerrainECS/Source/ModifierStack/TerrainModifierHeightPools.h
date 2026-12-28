#pragma once

#include "TerrainECS/TerrainModifierSystem.h"
#include "Types/StringId.h"
#include "Types/Types.h"

#include <cstddef>
#include <span>
#include <vector>

namespace GameEngine::TerrainECS
{

// How a poolable effect (IsPoolableKind) combines with the ground. The blend and pooling fields live in the effect's
// union, so a reader of any kind goes through these functions.
Components::TerrainModifierBlend EffectBlend(const ResolvedEffect& fx);

// The group of a poolable effect: with its kind, the name of the pool it joins.
StringId EffectPoolGroup(const ResolvedEffect& fx);

// True for an effect that joins a pool and does not write at its own place in the order. The planar bake, the GPU
// packer and the sphere path all ask it.
bool IsPooled(const ResolvedEffect& fx);

// True for a volume whose flatten is pooled: along a route it grades to the heights of the route's stations. No other
// effect reads them.
bool ReadsRouteStations(const ResolvedModifier& mod);

// One height pool of a stack and its place in the bake order. A pool is keyed by (Kind, Group), not by the group name
// alone: it averages ONE quantity, and a flatten's is an absolute height while the other kinds' are displacements.
struct HeightPoolSlot
{
    ResolvedEffect::Kind Kind = ResolvedEffect::Kind::Flatten;
    StringId Group = 0;
    // The pool applies once, after this entry: its last member in bake order.
    std::size_t LastMember = 0;
    // Pools that share a last member apply in the stack order of its effects.
    int32 LastMemberStackOrder = 0;

    bool Holds(const ResolvedEffect& fx) const
    {
        return fx.EffectKind == Kind && IsPooled(fx) && EffectPoolGroup(fx) == Group;
    }
};

// The pools of `modifiers`, which are in bake order, in the order they apply.
std::vector<HeightPoolSlot> FindHeightPools(std::span<const ResolvedModifier> modifiers);

} // namespace GameEngine::TerrainECS

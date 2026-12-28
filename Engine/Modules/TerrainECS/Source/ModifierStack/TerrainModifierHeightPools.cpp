#include "ModifierStack/TerrainModifierHeightPools.h"

#include "ModifierStack/TerrainModifierFootprint.h"

#include <algorithm>
#include <cassert>

namespace GameEngine::TerrainECS
{

Components::TerrainModifierBlend EffectBlend(const ResolvedEffect& fx)
{
    switch (fx.EffectKind)
    {
    case ResolvedEffect::Kind::Flatten:      return fx.Flatten.Blend;
    case ResolvedEffect::Kind::HeightOffset: return fx.HeightOffset.Blend;
    case ResolvedEffect::Kind::Noise:        return fx.Noise.Blend;
    case ResolvedEffect::Kind::Stamp:        return fx.Stamp.Blend;
    default:
        assert(false && "EffectBlend read on a kind that carries no blend");
        return Components::TerrainModifierBlend::Add;
    }
}

StringId EffectPoolGroup(const ResolvedEffect& fx)
{
    switch (fx.EffectKind)
    {
    case ResolvedEffect::Kind::Flatten:      return fx.Flatten.PoolGroup;
    case ResolvedEffect::Kind::HeightOffset: return fx.HeightOffset.PoolGroup;
    case ResolvedEffect::Kind::Noise:        return fx.Noise.PoolGroup;
    case ResolvedEffect::Kind::Stamp:        return fx.Stamp.PoolGroup;
    default:
        assert(false && "EffectPoolGroup read on a kind that cannot pool");
        return kDefaultHeightPool;
    }
}

bool IsPooled(const ResolvedEffect& fx)
{
    // The first test keeps EffectBlend off a kind that has no blend.
    return IsPoolableKind(fx.EffectKind) && JoinsPool(fx.EffectKind, EffectBlend(fx));
}

bool ReadsRouteStations(const ResolvedModifier& mod)
{
    return mod.ModType == ResolvedModifier::Type::Volume &&
           std::any_of(mod.Effects.begin(), mod.Effects.end(), [](const ResolvedEffect& fx) {
               return fx.EffectKind == ResolvedEffect::Kind::Flatten && IsPooled(fx);
           });
}

std::vector<HeightPoolSlot> FindHeightPools(std::span<const ResolvedModifier> modifiers)
{
    // A handful of pools at most, so a flat vector with a linear find beats a
    // hash map on both lookup cost and allocation.
    std::vector<HeightPoolSlot> pools;
    for (std::size_t i = 0; i < modifiers.size(); ++i)
    {
        if (modifiers[i].ModType != ResolvedModifier::Type::Volume)
            continue;
        for (const ResolvedEffect& fx : modifiers[i].Effects)
        {
            if (!IsPooled(fx))
                continue;
            auto pool = std::find_if(pools.begin(), pools.end(), [&fx](const HeightPoolSlot& slot) { return slot.Holds(fx); });
            if (pool == pools.end())
                pool = pools.insert(pools.end(), HeightPoolSlot{fx.EffectKind, EffectPoolGroup(fx)});
            pool->LastMember = i;
            pool->LastMemberStackOrder = fx.StackOrder;
        }
    }
    std::stable_sort(pools.begin(), pools.end(), [](const HeightPoolSlot& a, const HeightPoolSlot& b) {
        return a.LastMember != b.LastMember ? a.LastMember < b.LastMember : a.LastMemberStackOrder < b.LastMemberStackOrder;
    });
    return pools;
}

} // namespace GameEngine::TerrainECS

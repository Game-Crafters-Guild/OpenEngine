#include "Particles/Rendering/ParticleDrawSort.h"

#include <algorithm>

namespace GameEngine::Particles
{
namespace
{
// Whether record `a` draws before record `b`, which has the same depth.
bool DrawsBeforeAtOneDepth(std::span<const ParticleDrawTie> ties, uint32 a, uint32 b)
{
    using Components::ParticleDrawOrder;
    const ParticleDrawTie& left = ties[a];
    const ParticleDrawTie& right = ties[b];
    if (left.Emitter != right.Emitter)
        return left.Emitter < right.Emitter;
    if (left.Order == ParticleDrawOrder::Lifetime && left.Age != right.Age)
        return left.Age < right.Age;
    if (left.Order == ParticleDrawOrder::ReverseLifetime && left.Age != right.Age)
        return left.Age > right.Age;
    if (left.SpawnIndex != right.SpawnIndex)
        return left.SpawnIndex < right.SpawnIndex;
    return a < b;
}
} // namespace

uint32 SortRecords(std::span<KeyedIndex> records, std::span<KeyedIndex> scratch, std::span<const ParticleDrawTie> ties)
{
    RadixSort(records, scratch);
    uint32 comparisons = 0;
    const auto drawsBefore = [ties, &comparisons](const KeyedIndex& a, const KeyedIndex& b)
    {
        ++comparisons;
        return DrawsBeforeAtOneDepth(ties, a.Index, b.Index);
    };
    for (auto first = records.begin(); first != records.end();)
    {
        const auto last = std::find_if(first + 1, records.end(), [depth = first->Key](const KeyedIndex& record)
                                       { return record.Key != depth; });
        // The records of an emitter are often in order already: the meshes of one particle, and particles in spawn order.
        if (!std::is_sorted(first, last, drawsBefore))
            std::sort(first, last, drawsBefore);
        first = last;
    }
    return comparisons;
}

} // namespace GameEngine::Particles

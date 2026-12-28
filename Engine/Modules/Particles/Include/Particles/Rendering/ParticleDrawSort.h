#pragma once

#include "Components/Rendering/ParticleRenderer.h"
#include "Types/RadixSort.h"
#include "Types/Types.h"

#include <span>

namespace GameEngine::Particles
{

/// Where one particle draws among the particles at its depth.
struct ParticleDrawTie
{
    uint64 Emitter = 0;
    Components::ParticleDrawOrder Order = Components::ParticleDrawOrder::ViewDepth;
    float Age = 0.0f;
    uint32 SpawnIndex = 0;
};

/// The sort key of a view-space depth: the farther particle has the lower key, so blending composites back to
/// front. The depth is the particle's own for ViewDepth, and its emitter origin's for the other orders.
constexpr uint32 DrawDepthKey(float depth) { return ~FloatSortKey(depth); }

/// Sorts the records of a view into draw order: the farther first; at one depth, emitters in id order and one
/// emitter's particles by its draw order; then the lower record first. The order is total, so it does not depend on
/// the sort. An entry holds the DrawDepthKey of a record and the record's index, lower indices first. `scratch` has
/// room for as many entries, and `ties` holds one element for each record, by record index.
/// Returns how many comparisons the records at one depth took: particles at different depths take none.
uint32 SortRecords(std::span<KeyedIndex> records, std::span<KeyedIndex> scratch, std::span<const ParticleDrawTie> ties);

} // namespace GameEngine::Particles

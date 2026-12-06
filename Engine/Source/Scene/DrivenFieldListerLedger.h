#pragma once

// The engine's calls into the registry of driven field listers (Scene/DrivenFields.h): the write context collects
// the list of a world, and the module ledger purges the listers of a failed load and counts the listers that keep an
// image mapped.

#include <cstddef>
#include <cstdint>
#include <string_view>

namespace GameEngine::ECS
{
class World;
}

namespace GameEngine::Scene
{
struct DrivenFieldList;

/// Runs each lister on `world`. Main thread outside a job, or a process with no engine.
void CollectDrivenFields(ECS::World& world, DrivenFieldList& out);

/// Drops each lister that the load {moduleId, generation} registered, before its image unmaps. Returns the count.
std::size_t PurgeModuleDrivenFieldListers(std::string_view moduleId, std::uint64_t generation);

/// The listers of `moduleId` that a load older than `currentGeneration` registered. Each one keeps that image mapped.
std::size_t CountSupersededModuleDrivenFieldListers(std::string_view moduleId, std::uint64_t currentGeneration);
} // namespace GameEngine::Scene

#include "SplineRecipes/RecipeBuildStates.h"

#include "Components/Spline/SplineComponent.h"
#include "Components/Spline/SplineExtrude.h"
#include "Components/Spline/SplineFence.h"
#include "Components/Spline/SplinePaving.h"
#include "Components/Spline/SplinePlacement.h"
#include "Components/Spline/SplineWall.h"
#include "Components/Transform.h"
#include "ECS/ECSTemplates.h"
#include "ECS/World.h"

#include <algorithm>
#include <cstddef>
#include <utility>

namespace GameEngine::SplineRecipes
{
namespace
{

// True when `entity` matches a recipe controller's query: a recipe the controllers update.
bool IsRecipe(const ECS::World& world, ECS::EntityHandle entity)
{
    if (!world.HasComponent<Components::SplineComponent>(entity) ||
        !world.HasComponent<Components::WorldTransform>(entity))
        return false;
    return world.HasComponent<Components::SplineExtrude>(entity) ||
           world.HasComponent<Components::SplineWall>(entity) ||
           world.HasComponent<Components::SplineFence>(entity) ||
           world.HasComponent<Components::SplinePlacement>(entity) ||
           world.HasComponent<Components::SplinePaving>(entity);
}

// Calls `visit` with each recipe of kind RecipeT: the entities a recipe controller's query matches.
template <typename RecipeT, typename VisitT>
void ForEachRecipeOfKind(ECS::World& world, VisitT&& visit)
{
    world.Query<ECS::Read<Components::SplineComponent>, ECS::Read<RecipeT>,
                ECS::Read<Components::WorldTransform>>()
        .Each([&](ECS::EntityHandle e, const Components::SplineComponent&, const RecipeT&,
                  const Components::WorldTransform&) { visit(e); });
}

template <typename VisitT>
void ForEachRecipe(ECS::World& world, VisitT&& visit)
{
    ForEachRecipeOfKind<Components::SplinePlacement>(
        world, [&visit](ECS::EntityHandle recipe) { visit(RecipeKind::Placement, recipe); });
    ForEachRecipeOfKind<Components::SplineFence>(
        world, [&visit](ECS::EntityHandle recipe) { visit(RecipeKind::Fence, recipe); });
    ForEachRecipeOfKind<Components::SplinePaving>(
        world, [&visit](ECS::EntityHandle recipe) { visit(RecipeKind::Paving, recipe); });
    ForEachRecipeOfKind<Components::SplineExtrude>(
        world, [&visit](ECS::EntityHandle recipe) { visit(RecipeKind::Extrude, recipe); });
    ForEachRecipeOfKind<Components::SplineWall>(
        world, [&visit](ECS::EntityHandle recipe) { visit(RecipeKind::Wall, recipe); });
}

} // namespace

void RecipeBuildStates::BeginUpdate(const ECS::World& world)
{
    const uint64 resetGeneration = world.GetLifecycleResetGeneration();
    if (m_World != &world || m_WorldResetGeneration != resetGeneration)
    {
        for (KindEntries& entries : m_Entries)
            entries.Clear();
        m_Changed = true;
        m_SettledAtLastUpdate = false;
    }
    m_World = &world;
    m_WorldResetGeneration = resetGeneration;
}

void RecipeBuildStates::Set(RecipeKind kind, ECS::EntityHandle recipe, BuildState state, std::string_view reason)
{
    KindEntries& entries = m_Entries[static_cast<size_t>(kind)];
    Entry* entry = entries.Find(recipe);
    if (entry && entry->State == state && entry->Reason == reason)
        return;
    if (!entry)
        entry = &entries.GetOrInsert(recipe);
    entry->State = state;
    entry->Reason.assign(reason);
    m_Changed = true;
}

void RecipeBuildStates::Erase(RecipeKind kind, ECS::EntityHandle recipe)
{
    m_Changed |= m_Entries[static_cast<size_t>(kind)].Erase(recipe);
}

void RecipeBuildStates::KeepOnly(RecipeKind kind, std::span<const ECS::EntityHandle> recipes)
{
    m_Changed |= m_Entries[static_cast<size_t>(kind)].EraseIf(
                     [recipes](ECS::EntityHandle recipe, const Entry&)
                     { return !std::binary_search(recipes.begin(), recipes.end(), recipe); }) > 0u;
}

bool RecipeBuildStates::Counts(size_t kind, ECS::EntityHandle recipe) const
{
    return std::none_of(m_Entries.begin() + static_cast<std::ptrdiff_t>(kind) + 1, m_Entries.end(),
                        [recipe](const KindEntries& later) { return later.Contains(recipe); });
}

void RecipeBuildStates::FailEveryRecipe(ECS::World& world, std::string_view reason)
{
    for (KindEntries& entries : m_Entries)
        entries.Clear();
    ForEachRecipe(world, [this, reason](RecipeKind kind, ECS::EntityHandle recipe)
                  { Set(kind, recipe, BuildState::Failed, reason); });
}

void RecipeBuildStates::EndUpdate(bool recipesWait)
{
    if (std::exchange(m_Changed, false))
    {
        m_Failures.clear();
        m_AnyWaits = false;
        for (size_t kind = 0; kind < m_Entries.size(); ++kind)
        {
            for (const auto& [recipe, entry] : m_Entries[kind])
            {
                if (entry.State == BuildState::Built || !Counts(kind, recipe))
                    continue;
                if (entry.State == BuildState::Failed)
                    m_Failures.push_back({recipe, BuildState::Failed});
                else
                    m_AnyWaits = true;
            }
        }
        std::ranges::sort(m_Failures, {}, &RecipeStatus::Recipe);
    }
    // Every recipe has a state: each controller sees a new one in the update that follows it.
    m_SettledAtLastUpdate = !m_AnyWaits && !recipesWait;
}

const RecipeBuildStates::Entry* RecipeBuildStates::Find(const ECS::World& world,
                                                        ECS::EntityHandle recipe) const
{
    if (m_World != &world || m_WorldResetGeneration != world.GetLifecycleResetGeneration())
        return nullptr;
    for (size_t kind = m_Entries.size(); kind-- > 0;)
    {
        if (const Entry* entry = m_Entries[kind].Find(recipe))
            return entry;
    }
    return nullptr;
}

RecipeStatus RecipeBuildStates::StateOf(ECS::World& world, ECS::EntityHandle recipe) const
{
    if (!world.IsValid(recipe) || !IsRecipe(world, recipe))
        return {recipe, BuildState::Built};
    const Entry* entry = Find(world, recipe);
    return {recipe, entry ? entry->State : BuildState::Pending};
}

std::string_view RecipeBuildStates::ReasonOf(ECS::World& world, ECS::EntityHandle recipe) const
{
    const Entry* entry = Find(world, recipe);
    return entry ? std::string_view(entry->Reason) : std::string_view();
}

bool RecipeBuildStates::IsSceneSettled(ECS::World& world) const
{
    bool settled = true;
    ForEachRecipe(world, [&](RecipeKind, ECS::EntityHandle recipe)
    {
        const BuildState state = StateOf(world, recipe).State;
        if (state == BuildState::Pending || state == BuildState::Held)
            settled = false;
    });
    return settled;
}

bool RecipeBuildStates::IsSceneSettledAtLastUpdate(ECS::World& world) const
{
    if (m_World != &world || m_WorldResetGeneration != world.GetLifecycleResetGeneration())
        return IsSceneSettled(world);
    return m_SettledAtLastUpdate;
}

std::span<const RecipeStatus> RecipeBuildStates::Failures(ECS::World& world) const
{
    if (m_World != &world || m_WorldResetGeneration != world.GetLifecycleResetGeneration())
        return {};
    return m_Failures;
}

} // namespace GameEngine::SplineRecipes

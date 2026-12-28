#pragma once

#include "Components/Spline/SplineComponent.h"
#include "Components/Transform.h"
#include "ECS/ChangeFilter.h"
#include "ECS/ECSTemplates.h"
#include "ECS/Query.h"
#include "ECS/World.h"
#include "Scene/SceneTlas.h"
#include "SplineECS/SplineService.h"
#include "SplineRecipes/SplineRebuildGate.h"
#include "SplineRecipes/SplineSurfaceConform.h"
#include "SplineRecipes/Wake/RecipeSignals.h"
#include "Types/FlatMap.h"

#include <cstddef>
#include <span>
#include <string_view>
#include <utility>
#include <vector>

namespace GameEngine::SplineRecipes
{

// What a wake list keeps on the state of one recipe.
struct RecipeWakeMark
{
    uint64 DueUpdate = 0;  // the last update that observed the recipe
    uint64 SeenUpdate = 0; // the last update that found it while it looked for recipes that left the world
    bool ReadsGround = false;
    bool ReadsSceneMeshes = false;
};

// Chooses the recipes of one kind that an update observes: those not at rest, those with a written column, those that a
// signal reaches, and the audited one. StateT holds a SplineRebuildGate `Gate`, a ConformGroundWatch `Ground`, a
// RecipeWakeMark `Wake` and, for a kind that can stand on meshes, a SceneConformDigest `SceneDigest`. Main thread only.
template <typename RecipeT, typename StateT>
class RecipeWakeList
{
public:
    using StateMap = FlatMap<ECS::EntityHandle, StateT>;

    // The next update observes every recipe.
    void WakeAll() { m_Gate = {}; }

    // WakeAll for a controller that dropped its states.
    void Reset()
    {
        WakeAll();
        m_Awake.clear();
        m_GroundReaders = 0;
        m_MeshReaders = 0;
    }

    // The recipe is not at rest: the next update observes it.
    void KeepAwake(ECS::EntityHandle recipe) { m_Awake.push_back(recipe); }

    // Records what the observed recipe reads: the signals of that input can wake it.
    void SetReads(StateT& state, bool ground, bool sceneMeshes)
    {
        m_GroundReaders += static_cast<int32>(ground) - static_cast<int32>(state.Wake.ReadsGround);
        m_MeshReaders += static_cast<int32>(sceneMeshes) - static_cast<int32>(state.Wake.ReadsSceneMeshes);
        state.Wake.ReadsGround = ground;
        state.Wake.ReadsSceneMeshes = sceneMeshes;
    }

    // Matches `states` with the recipes of `world` and returns the recipes to observe, until the next call.
    // `retire(recipe, state)` ends the state of a recipe that left. `outputsAlive(state)` says whether its pieces
    // stand. `kindSignal` is a signal of this kind alone, and then `isNamed(recipe, state)` says whom it reaches.
    template <typename RetireT, typename OutputsAliveT, typename IsNamedT>
    std::span<const ECS::EntityHandle> CollectDue(ECS::World& world, const SplineECS::SplineService& splines,
                                                  StateMap& states, RecipeSignals& signals, RetireT&& retire,
                                                  OutputsAliveT&& outputsAlive, bool kindSignal, IsNamedT&& isNamed)
    {
        ++m_Update;
        m_Due.clear();
        m_Audited = {};
        m_Waiting.swap(m_Awake);
        m_Awake.clear();

        AddWrittenRows(world, states, signals);
        RetireStatesThatLeft(world, states, retire);
        for (const ECS::EntityHandle recipe : m_Waiting)
        {
            if (StateT* state = states.Find(recipe))
                Add(recipe, *state, signals);
        }

        const Raised raised = ReadSignals(splines, signals);
        if (raised.Splines || raised.Ground || signals.PiecesLost() || kindSignal)
        {
            for (auto& [recipe, state] : states)
            {
                if (state.Wake.DueUpdate == m_Update)
                    continue;
                if (IsReached(world, splines, signals, raised, state) ||
                    (signals.PiecesLost() && !outputsAlive(state)) || (kindSignal && isNamed(recipe, state)))
                    Add(recipe, state, signals);
            }
        }
        if constexpr (kStandsOnMeshes)
            AddReachedByMeshes(states, signals);
        AddAudited(states, signals);
        return m_Due;
    }

    // When this update audits `recipe`: counts it, and reports inputs that changed with no signal.
    void Audit(ECS::EntityHandle recipe, bool changed, std::string_view kind, RecipeSignals& signals) const
    {
        if (m_Audited == recipe)
            signals.RecordAudit(recipe, changed, kind);
    }

private:
    using RecipeQuery = ECS::Query<ECS::Read<Components::SplineComponent>, ECS::Read<RecipeT>,
                                   ECS::Read<Components::WorldTransform>>;

    static constexpr bool kStandsOnMeshes = requires(StateT& state) { state.SceneDigest; };

    // The shared signals that were raised since this kind last read them.
    struct Raised
    {
        bool Splines = false;
        bool Ground = false;
    };

    static RecipeQuery Recipes(ECS::World& world)
    {
        return world.Query<ECS::Read<Components::SplineComponent>, ECS::Read<RecipeT>,
                           ECS::Read<Components::WorldTransform>>();
    }

    void Add(ECS::EntityHandle recipe, StateT& state, RecipeSignals& signals)
    {
        if (state.Wake.DueUpdate == m_Update)
            return;
        state.Wake.DueUpdate = m_Update;
        signals.CountObservation();
        m_Due.push_back(recipe);
    }

    // A row that enters a chunk stamps it, so a new or enabled recipe is a written row too.
    void AddWrittenRows(ECS::World& world, StateMap& states, RecipeSignals& signals)
    {
        // Sampled before the reads: a write during this update is seen on the next one.
        const uint64 entryVersion = world.GetGlobalSystemVersion();
        RecipeQuery recipes = Recipes(world);
        recipes.template Changed<Components::SplineComponent, RecipeT, Components::WorldTransform>(m_Gate);
        recipes.Each([this, &states, &signals](ECS::EntityHandle recipe, const Components::SplineComponent&,
                                               const RecipeT&, const Components::WorldTransform&)
                     { Add(recipe, states.GetOrInsert(recipe), signals); });
        m_Gate.LastRunVersion = entryVersion;
    }

    // A recipe that leaves the query writes no row there: then there are more states than recipes.
    template <typename RetireT>
    void RetireStatesThatLeft(ECS::World& world, StateMap& states, RetireT&& retire)
    {
        if (states.Size() == Recipes(world).Count())
            return;
        Recipes(world).Each([this, &states](ECS::EntityHandle recipe, const Components::SplineComponent&,
                                            const RecipeT&, const Components::WorldTransform&)
                            {
                                if (StateT* state = states.Find(recipe))
                                    state->Wake.SeenUpdate = m_Update;
                            });
        states.EraseIf([this, &retire](ECS::EntityHandle recipe, StateT& state)
                       {
                           if (state.Wake.SeenUpdate == m_Update)
                               return false;
                           SetReads(state, false, false);
                           retire(recipe, state);
                           return true;
                       });
    }

    Raised ReadSignals(const SplineECS::SplineService& splines, RecipeSignals& signals)
    {
        Raised raised;
        const uint64 splineEpoch = splines.GetEditEpoch();
        raised.Splines = std::exchange(m_SplineEpoch, splineEpoch) != splineEpoch;
        if (m_GroundReaders > 0)
        {
            const uint64 position = signals.Ground().Position();
            raised.Ground = std::exchange(m_GroundPosition, position) != position;
        }
        return raised;
    }

    static bool IsReached(ECS::World& world, const SplineECS::SplineService& splines, RecipeSignals& signals,
                          const Raised& raised, StateT& state)
    {
        if (raised.Splines && SplineChangedSince(splines, state.Gate.LastSeen().Spline))
            return true;
        return raised.Ground && state.Wake.ReadsGround && signals.Ground().Follow(world, state.Ground);
    }

    // Reads the meshes under the recipes at rest again when the tree changed. A due recipe reads them itself.
    void AddReachedByMeshes(StateMap& states, RecipeSignals& signals)
    {
        const Scene::SceneTlas* const meshes = m_MeshReaders > 0 ? signals.SceneMeshes() : nullptr;
        if (!meshes || std::exchange(m_MeshesVersion, meshes->Version()) == meshes->Version())
            return;
        for (auto& [recipe, state] : states)
        {
            if (state.Wake.ReadsSceneMeshes && state.Wake.DueUpdate != m_Update &&
                signals.MeshesChangedUnder(state.SceneDigest))
                Add(recipe, state, signals);
        }
    }

    // The audited recipe comes first: a build before it can change an input of it, whose signal the next update reads.
    void AddAudited(StateMap& states, RecipeSignals& signals)
    {
        const size_t index = signals.TakeAuditTurn(states.Size());
        if (index == states.Size())
            return;
        auto& [recipe, state] = *(states.begin() + static_cast<std::ptrdiff_t>(index));
        if (state.Wake.DueUpdate == m_Update)
            return;
        state.Wake.DueUpdate = m_Update;
        m_Audited = recipe;
        m_Due.push_back(recipe);
        std::swap(m_Due.front(), m_Due.back());
    }

    ECS::ChangeGate m_Gate;
    uint64 m_Update = 0;
    uint64 m_SplineEpoch = 0;
    uint64 m_GroundPosition = 0;
    uint64 m_MeshesVersion = 0; // of the last tree that the recipes at rest read
    int32 m_GroundReaders = 0;
    int32 m_MeshReaders = 0;
    std::vector<ECS::EntityHandle> m_Awake;   // for the next update
    std::vector<ECS::EntityHandle> m_Waiting; // scratch: m_Awake of the last update
    std::vector<ECS::EntityHandle> m_Due;
    ECS::EntityHandle m_Audited{};
};

} // namespace GameEngine::SplineRecipes

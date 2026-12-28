#pragma once

#include "Components/Spline/SplineExtrude.h"
#include "ECS/ECS.h"
#include "ECS/Entity.h"
#include "Types/FlatMap.h"
#include "Types/FlatSet.h"
#include "Types/Types.h"

#include <cstddef>
#include <optional>
#include <string>
#include <vector>

namespace GameEngine::ECS { class World; }
namespace GameEngine::Components
{
enum class TerrainVolumeShape : uint8;
}

namespace GameEngine::SplineRecipes
{
class RecipeEditJournal;
class RecipeSignals;

// Keeps the terrain effects under a generated run or a paved area in step with
// the recipe's ground authority (Components::SplineGroundAuthority).
//
// A road that owns the ground gets a Spline Path volume, an Average flatten, a ground
// claim, a grass clear and a Dirt paint. A paved area that owns its ground gets the
// same pieces on a Spline Area volume; PavingApproachGround copies them out over its
// approaches.
//
// OWNERSHIP, stated because it is the only surprising part: the recipe owns the
// pieces IT CREATED — recorded per piece on the entity's SplineGroundProvisioned
// marker at creation time, serialized with the scene — and nothing else. On a
// recipe-created flatten it owns the fields that encode the authority itself
// (the blend that makes the flatten pool at all, the pool group name, and
// whether the flatten defers to claims), and on a recipe-created volume the
// priority. It does NOT own the fields an author tunes afterwards (the volume's
// fade width and station spacing, the flatten's height offset, the claim's
// strength) — written once at provisioning and never again — and it NEVER
// writes, adopts or removes a component the author placed by hand: a
// hand-authored flatten keeps its blend, and survives every authority toggle.
// When a hand-authored piece occupies a slot the authority wants, the
// controller says so in the log instead of taking it.
//
// Removal is scoped by the same ledger: an authority that stops grading removes
// exactly the recipe-created pieces, reports what it removed, and commits the
// removal to the undo journal, so Ctrl+Z restores the pieces and their marker.
// DELETING a recipe-created Flatten or Ground Claim by hand does not stick —
// the recipe still says the run grades, so the next update adds the missing piece
// again, with its default fields. The effect's own Enabled switch takes one piece out
// of the terrain, and the scene saves it. GroundAuthority None removes every piece.
// The editor grays out the delete and says so (RemovalAdvice).
//
// Ticked once per frame by RecipeControllers after the controllers that
// generate geometry, and deliberately NOT part of SplineExtrudeController: that
// one owns generated geometry, and terrain components are not geometry.
class SplineGroundAuthorityController
{
public:
    // Provisions, updates or removes the terrain effects for every
    // (SplineComponent, SplineExtrude) entity and every SplinePaving on an Area
    // network member whose resolved authority changed, or whose Flatten or Ground Claim is gone.
    // Idempotent: an unchanged scene writes no component and stamps no column,
    // which matters because a write here would wake the terrain modifier system's
    // change gate and re-bake the region every frame.
    //
    // `journal` records what each sweep adds, rewrites or removes. With a null
    // journal the sweep still writes the SplineGroundProvisioned marker, so a process with no editor
    // still removes only the pieces that the recipe made.
    void Update(ECS::World& world, RecipeEditJournal* journal);

    // In the turn of a recipe that the last sweep recorded, compares its authority with the record and looks for its
    // Flatten and Ground Claim. A difference is a missed signal, and the next update sweeps. The authority takes
    // RecipeCount() turns of the audit round.
    void Audit(const ECS::World& world, RecipeSignals& signals);
    size_t RecipeCount() const { return m_Provisioned.Size(); }

    // Why the author cannot remove the component `piece` from `entity`, and what to do instead while it is on. An update
    // adds a Flatten or a Ground Claim that the recipe made and still wants again. Empty when a delete of `piece` holds.
    static std::string RemovalAdvice(const ECS::World& world, ECS::EntityHandle entity, ECS::ComponentTypeId piece);

    // Forgets every per-entity record. The records are scoped to the open scene:
    // a swap clears the world and can restart entity versions, so a surviving record
    // matches whichever incoming entity recycles its handle, and that entity is
    // then rewritten instead of adopted. Run it at the swap.
    void Shutdown();

private:
    // The authority this controller last provisioned for an entity, so a change
    // is detectable without reading the terrain components back (an author may
    // have retuned them, and re-deriving "what did I provision" from tuned state
    // is guesswork). Entities that disappear are dropped by the same sweep that
    // reads them.
    struct Provisioned
    {
        Components::SplineGroundAuthority Authority = Components::SplineGroundAuthority::None;
        uint64 SeenGeneration = 0;
    };
    // A recipe's resolved ground authority. The sweep collects the changed ones first and applies
    // them after the query: a component add or remove moves the entity to another archetype.
    struct Pending
    {
        ECS::EntityHandle Entity;
        Components::SplineGroundAuthority Authority;
        // Spline Path for a run, Spline Area for a paved area.
        Components::TerrainVolumeShape Shape;
        // An extrude on Auto that is a fixed-width Bevel: it grades like a path.
        bool FixedWidthBevelOnAuto = false;
        // The authority stands, and only the pieces that the author deleted come back.
        bool RestoresLostPieces = false;
    };

    // What the recipe on `entity` asks of its ground: an extrude's run, or a paving on an Area network member. Empty
    // when neither is there, and when the ground stays as it is.
    static std::optional<Pending> AskOf(const ECS::World& world, ECS::EntityHandle entity);
    // Records the authority of the recipe on `entity`, and adds the recipe to `pending` when the authority changed or a
    // piece is lost.
    void SweepRecipe(ECS::World& world, ECS::EntityHandle entity, std::vector<Pending>& pending);

    // Whether something that a sweep reads was written since the last call: a recipe, its network member, a component
    // that came to its entity or left it, or a recipe that came or left.
    bool RecipesChanged(ECS::World& world);

    FlatMap<ECS::EntityHandle, Provisioned> m_Provisioned;
    uint64 m_SweepGeneration = 0;
    ECS::ChangeGate m_Gate;
    uint64 m_WorldResetGeneration = 0;
    size_t m_Runs = 0;
    size_t m_Areas = 0;
    bool m_Swept = false;

    // Entities already told that a fixed-width Bevel grades like a path. The
    // recipe cannot tell a footpath from a fixed-width stream, so this is a
    // breadcrumb at the moment of authoring rather than a refusal. Once per
    // entity per session, the same shape as the terrain gather's warn sets.
    FlatSet<ECS::EntityHandle> m_FixedWidthBevelWarned;

    // Entities already told that a hand-authored component occupies a slot the
    // authority wants (a flatten whose blend the recipe may not rewrite, a claim
    // it may not remove). Once per entity per session.
    FlatSet<ECS::EntityHandle> m_HandAuthoredConflictWarned;
};

// The pool group name an owning run's flatten carries, and the reason a road is
// not simply in the shared pool: a run that owns its ground must not average its
// grade with the paths that stop at it, or the carriageway wanders toward
// whatever crosses it.
//
// A fixed name rather than one generated per entity: the group is serialised
// TEXT that an author reads in the inspector, and an id minted from an entity
// handle is neither stable across a scene reload nor meaningful to read.
inline constexpr const char* kOwnedRunGroupName = "Roads";

// Priorities the provisioning writes. A claim only holds ground against pools
// that flush AFTER it, so every owning run has to sort below the graded runs
// that must stop at it — which is why these are two named constants and not one
// default. Both sit above the 0 a hand-placed volume defaults to, so authored
// terrain shaping stays underneath the routes.
inline constexpr float32 kOwnedRunPriority = 10.0f;
inline constexpr float32 kGradedRunPriority = 20.0f;

// Fade width, in metres, of the graded region a run provisions: how far past the
// run's own swept edge the terrain keeps following it before returning to the
// ground that was there. The run's half-width itself comes from the spline's
// width channel, which is the same channel the extruded cross-section is scaled
// by — so the graded region is exactly as wide as the thing standing on it,
// with no second width to keep in step.
inline constexpr float32 kProvisionedRunFade = 3.0f;

} // namespace GameEngine::SplineRecipes

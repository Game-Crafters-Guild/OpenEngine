#pragma once

// The text of a model's list of impostors (designs/rendering/far-representation.md, section 8), apart from its
// controls, so a test reads what a user reads.

#include "Assets/FarRepresentationCache.h"
#include "ECS/ECS.h"
#include "Inspectors/FarRepresentation/FarForm/FarFormList.h"
#include "Types/Types.h"
#include "UI/Controls/InspectorNotice.h"

#include <optional>
#include <span>
#include <string>

namespace GameEngine
{
class GUID;
namespace Engine::Renderer
{
class FarPlacementResults;
}

namespace Editor
{

struct FarFormSummary;

/// What the list shows, and the placement that the button of each line selects.
struct ModelImpostorList
{
    FarFormList::Content Content;
    /// Per line of Content.Notices, the placement its button selects; invalid for a line with no button.
    Vector<ECS::EntityHandle> NoticeTargets;
    /// The notice under the list for the selected impostor: the cause of its failure (unless a line of Content.Notices
    /// states it), the limit that its match check sets, or when it bakes while it waits to be seen far; else empty.
    std::string SelectedNotice;
    EditorUI::InspectorNotice::Kind SelectedNoticeKind = EditorUI::InspectorNotice::Kind::Error;
    /// True while the selected impostor waits to be seen far: its notice has the action Bake now.
    bool SelectedBakesOnRequest = false;
    /// The caption under the selected impostor's atlas, for the file that the atlas shows; empty when the impostor
    /// shows no atlas.
    std::string SelectedCaption;
};

/// The materials of an impostor by name, in submesh order, as its row and its preview caption name them.
std::string ImpostorMaterialNames(const FarCombination& combination);

/// The list of `model`: with `impostorOn` false, the line that says the switch is off. Else one row per impostor
/// of `farForms` (in that order), one line per reason that stops placements from making one with its count, one
/// line per impostor that failed, and one line for the parts that draw the model outside a placement; `results`
/// gives the placements, null as before their first update. The row of the impostor whose identity is `selected` is
/// the selected row; with none, the first row is.
ModelImpostorList BuildModelImpostorList(const GUID& model, bool impostorOn, std::span<const FarFormSummary> farForms,
                                         const Engine::Renderer::FarPlacementResults* results,
                                         std::optional<uint64> selected);

} // namespace Editor
} // namespace GameEngine

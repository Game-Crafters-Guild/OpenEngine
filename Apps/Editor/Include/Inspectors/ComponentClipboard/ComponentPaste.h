#pragma once

#include "ECS/ECS.h"
#include "Inspectors/ComponentClipboard/ClipboardOrigin.h"
#include "UndoRedo/Spline/CopiedSpline.h"

#include <cstdint>
#include <string>
#include <vector>

namespace GameEngine::ECS
{
class World;
}

namespace GameEngine::Scene
{
class ISceneAssetResolver;
}

namespace GameEngine::Editor
{
class EditorChangeNotifications;
class SceneDocumentManager;
class UndoRedoService;

/// The values one component gets, in the layout its type has now.
struct PastedComponent
{
    ECS::ComponentTypeId TypeId{};
    std::vector<std::uint8_t> Bytes;
    CopiedSpline Spline{}; // of a SplineComponent
    ClipboardOrigin Origin{}; // of the numbers in Bytes; an empty one is elsewhere
};

struct ComponentPasteResult
{
    bool Pasted = false;
    // For the user: why nothing is pasted, or what the paste left out. Empty when it left nothing out.
    std::string Notice;
    // For the user: the texts of the scene file that could not be read and that a pasted value replaced. Empty without
    // one.
    std::string ReplacedTexts;
};

/// Writes the settings of `components` to `entity` (WriteComponentSettings), adding the ones it does not have, as one
/// undo step named `label`. A component that the paste adds gets the ground that its values name, or a copy
/// (PastedGround::Place). A component that `entity` has keeps its own ground. A spline component keeps its own spline
/// and gets the copied points. A link to an entity that is not in `world` is left out (LeaveOutWhatIsNotHere). When a
/// component does not take its values, nothing changes. A paste that changes nothing records no step. A field whose text
/// a load could not read keeps the text when the paste gives it the value that it has; another value replaces the text,
/// and the undo of the step brings it back. `document` is the open scene: a save of it can have given the ground of a
/// modifier another GUID after the copy.
ComponentPasteResult CommitComponentPaste(ECS::World& world, UndoRedoService* undo,
                                          EditorChangeNotifications* notifications,
                                          ECS::EntityHandle entity, const std::string& label,
                                          const std::vector<PastedComponent>& components,
                                          Scene::ISceneAssetResolver* assets, const SceneDocumentManager* document);

} // namespace GameEngine::Editor

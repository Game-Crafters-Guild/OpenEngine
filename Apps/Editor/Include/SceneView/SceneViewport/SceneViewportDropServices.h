#pragma once

#include "ECS/Entity.h"
#include "UI/Interaction/Types.h"
#include "UI/UIElement.h"

#include <functional>
#include <utility>
#include <vector>

namespace GameEngine
{
struct EditorContext;
class DownloadPillOverlay;
class SceneViewportEdits;

/// The host's services for the asset drop of its Scene View panes; the world and the undo service come from the
/// pane's binding. A pane without them is no drop target. The host unbinds its panes before it destroys them.
struct SceneViewportDropServices
{
    using SelectionIds = std::vector<UI::Interaction::ItemId>;

    /// The asset manager, the project's asset root and the download manager.
    const EditorContext* Context = nullptr;
    /// The pills of online downloads, or null without a download manager.
    DownloadPillOverlay* Pills = nullptr;
    /// The element the pills are parented to; a drag pill's point is in its pixels.
    UIElement::WeakRef<UIElement> PillHost;
    /// The hierarchy selection and its anchor, read before the drop adds an entity.
    std::function<std::pair<SelectionIds, UI::Interaction::ItemId>()> CaptureSelection;
    /// A drop added `roots` to the pane's world: select them and record the undo step through `edits`.
    /// Runs before the drop returns, so the undo step comes before the next edit.
    std::function<void(SceneViewportEdits& edits,
                       const std::vector<ECS::EntityHandle>& roots,
                       const SelectionIds& selectionBefore,
                       UI::Interaction::ItemId anchorBefore)>
        OnDropComplete;
};

} // namespace GameEngine

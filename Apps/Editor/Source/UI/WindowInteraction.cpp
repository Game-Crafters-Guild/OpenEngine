#include "UI/WindowInteraction.h"

#include "UI/Controls/TextArea.h"
#include "UI/Controls/TextField.h"
#include "UI/Interaction/DragDrop/DragDropManager.h"
#include "UI/UIManager.h"

#include <algorithm>

namespace GameEngine::Editor
{
namespace
{
// The focused text field of `window`, or the editor inside a typed field.
const TextInput* FocusedTextInput(const UIManager& window)
{
    UIElement* root = window.GetRootElement();
    UIElement* focused = root ? root->FindById(HashStringId(window.GetFocusedElementId())) : nullptr;
    if (!focused || focused->GetAsTextInput())
        return focused ? focused->GetAsTextInput() : nullptr;
    for (const auto& child : focused->GetChildren())
        if (const TextInput* input = child ? child->GetAsTextInput() : nullptr)
            return input;
    return nullptr;
}

// True when a text area below `element` holds typed text and an Inspector is above it.
bool InspectorHoldsTypedText(UIElement& element, bool inInspector)
{
    inInspector = inInspector || element.HasClass("inspector-panel"_sid);
    const auto* area = inInspector ? dynamic_cast<const TextArea*>(&element) : nullptr;
    if (area && area->HasUncommittedText())
        return true;
    UIElement* mounted = element.GetMountTarget();
    return (mounted && InspectorHoldsTypedText(*mounted, inInspector)) ||
           std::ranges::any_of(element.GetChildren(), [inInspector](const auto& child)
                               { return child && InspectorHoldsTypedText(*child, inInspector); });
}
} // namespace

bool HoldsUncommittedText(const UIManager& window)
{
    const TextInput* input = FocusedTextInput(window);
    UIElement* root = window.GetRootElement();
    return (input && input->HasUncommittedText()) || (root && InspectorHoldsTypedText(*root, /*inInspector*/ false));
}

bool HoldsDragOrPopup(const UIManager& window)
{
    const UI::Interaction::DragDropManager* dragDrop = window.GetDragDropManager();
    return (dragDrop && dragDrop->IsDragging()) || window.HasOpenPopup();
}
} // namespace GameEngine::Editor

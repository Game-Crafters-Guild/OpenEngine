#include "Inspectors/EditWindows/EditQuestion.h"

#include "Inspectors/EditWindows/EditWindowScope.h"
#include "Inspectors/InspectorUIHelpers.h"
#include "Panels/ConfirmActionModal.h"
#include "UI/UIElement.h"

#include <memory>
#include <utility>

namespace GameEngine::Editor
{
namespace
{

// Takes the question off `host` on the next UI drain, after its button handler returns.
void RemoveLater(UIElement& host, ConfirmActionModal& modal)
{
    UIElement* hostPtr = &host;
    host.PostSafeAction(
        [hostPtr, question = UIElement::MakeWeakRef(&modal)]
        {
            if (ConfirmActionModal* open = question.Get())
                hostPtr->RemoveChild(open);
        });
}

} // namespace

void AskBeforeEdit(UIElement& host, EditWindowScope* scope, const EditQuestion& question,
                   std::function<void()> onConfirm)
{
    ConfirmActionModal* modal = InspectorUI::AddControl(&host, std::make_unique<ConfirmActionModal>());
    UIElement* hostPtr = &host;
    const std::function<bool()> mayEdit = scope ? scope->OpenCheck() : [] { return true; };
    modal->SetOnConfirm(
        [hostPtr, modal, mayEdit, edit = std::move(onConfirm)]
        {
            if (mayEdit())
                edit();
            RemoveLater(*hostPtr, *modal);
        });
    modal->SetOnCancel([hostPtr, modal] { RemoveLater(*hostPtr, *modal); });
    if (scope)
        scope->AddCloseAction(
            [hostPtr, shown = UIElement::MakeWeakRef(modal)]
            {
                if (ConfirmActionModal* open = shown.Get())
                    RemoveLater(*hostPtr, *open);
            });
    modal->Show(question.Title, question.Text, question.ConfirmLabel);
}

} // namespace GameEngine::Editor

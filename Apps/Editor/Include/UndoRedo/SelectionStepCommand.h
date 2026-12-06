#pragma once

#include "UndoRedo/IEditorCommand.h"
#include "UndoRedo/UndoRedoService.h"

#include "UI/UIElement.h"

#include <memory>
#include <string>
#include <utility>

namespace GameEngine::Editor
{
/// One selection change in a panel as one undo step: undo gives the panel its selection from
/// before, redo the one from after. The step keeps the panel by a weak reference, so a step whose
/// panel is destroyed is passed over.
template <typename TPanel, typename TSelection>
class SelectionStepCommand final : public IEditorCommand
{
public:
    using ApplyFn = void (*)(TPanel& panel, const TSelection& selection);

    SelectionStepCommand(std::string name, UIElement::WeakRef<TPanel> panel, ApplyFn apply, TSelection before,
                         TSelection after, std::string selected)
        : m_Name(std::move(name)), m_Selected(std::move(selected)), m_Panel(std::move(panel)), m_Apply(apply),
          m_Before(std::move(before)), m_After(std::move(after))
    {
    }

    const char* GetName() const override { return m_Name.c_str(); }
    std::string GetTitle() const override
    {
        return m_Selected.empty() ? std::string("Selection cleared") : "Selected: " + m_Selected;
    }
    const char* GetTypeName() const override { return kSelectionStepTypeName; }
    void Do() override {}
    void Undo() override { Apply(m_Before); }
    void Redo() override { Apply(m_After); }
    ReplayResult TryUndo() override { return Apply(m_Before); }
    ReplayResult TryRedo() override { return Apply(m_After); }

private:
    ReplayResult Apply(const TSelection& selection)
    {
        TPanel* panel = m_Panel.Get();
        if (!panel)
            return ReplayResult::PassedOver;
        m_Apply(*panel, selection);
        return ReplayResult::Written;
    }

    std::string m_Name;
    std::string m_Selected;
    UIElement::WeakRef<TPanel> m_Panel;
    ApplyFn m_Apply;
    TSelection m_Before;
    TSelection m_After;
};

/// Records `panel`'s shown selection change from `before` to `after` as one step `name`; `selected` names the selection
/// for the history row ("Rock_03 and 2 more"). While `joinRevision` is the newest step, the change joins it instead, so
/// one Undo takes back an action and the selection it caused a frame later (the reveal of a created file).
template <typename TPanel, typename TSelection>
void CommitSelectionStep(UndoRedoService& undo, std::string name, TPanel& panel,
                         typename SelectionStepCommand<TPanel, TSelection>::ApplyFn apply, TSelection before,
                         TSelection after, std::string selected, UndoRedoService::NodeId joinRevision = 0)
{
    auto step = std::make_unique<SelectionStepCommand<TPanel, TSelection>>(
        std::move(name), UIElement::MakeWeakRef(&panel), apply, std::move(before), std::move(after),
        std::move(selected));
    if (joinRevision != 0 && undo.GetCurrentNodeId() == joinRevision && undo.CanJoinTop())
        undo.CommitJoiningTop(std::move(step));
    else
        undo.CommitAlreadyApplied(std::move(step));
}
} // namespace GameEngine::Editor

#pragma once

#include "ECS/Entity.h"
#include "Inspectors/BoneSocket/BoneSocketBoneChoices.h"
#include "UI/ReferenceFieldBase.h"

#include <functional>
#include <memory>

namespace GameEngine::Components
{
struct BoneSocket;
}

namespace GameEngine::Editor
{

/// The Bone field of a socket: the slot or the bone that the socket follows, and a picker that lists the humanoid
/// slots of the character's rig, then the bones of its skeleton (BoneSocketBoneSearchProvider). The picker reads the
/// choices when it opens, so a rig that loads after the inspector opened is listed. It takes no drop.
class BoneSocketBoneField final : public ReferenceFieldBase
{
  public:
    using PickFn = std::function<void(const BoneSocketBoneChoices::Choice& choice)>;

    /// A field for the socket on `socket` in `world`. `onPick` gets the row the user picks.
    BoneSocketBoneField(ECS::World& world, ECS::EntityHandle socket, PickFn onPick);

    /// Shows the selector of `socket` that the socket follows: its slot when the rig maps it, else its bone name. A
    /// slot or a name that the character lacks reads as missing.
    void SetValue(const Components::BoneSocket& socket);

    bool AcceptsPayload(UI::Interaction::PayloadTypeId typeId) const override;
    UI::Interaction::DropFeedback CanDrop(const UI::Interaction::DropRequest& request) const override;
    void PerformDrop(const UI::Interaction::DropRequest& request) override;

  protected:
    std::unique_ptr<ISearchProvider> CreateProvider() override;
    void OnResultSelected(const SearchResultItem& item) override;
    void PositionDialog(SearchDialog& dialog) override;
    SearchItemId CurrentResultId() const override;
    void OnClearRequested() override {}
    bool CanReveal() const override { return false; }
    void Reveal() override {}

  private:
    ECS::World* m_World = nullptr;
    ECS::EntityHandle m_Socket;
    PickFn m_OnPick;
    // The row that the field shows, so the picker opens with it highlighted.
    BoneSocketBoneChoices::Choice m_Shown;
};

} // namespace GameEngine::Editor

#include "Inspectors/BoneSocket/BoneSocketBoneField.h"

#include "Components/Animation/BoneSocket.h"
#include "Inspectors/BoneSocket/BoneSocketBoneSearchProvider.h"
#include "UI/Controls/SearchDialog.h"

#include <algorithm>
#include <any>
#include <string>
#include <utility>

namespace GameEngine::Editor
{

namespace
{

// The picker keeps a width that shows a slot and its bone name in a narrow Inspector.
constexpr float kMinPickerWidthPx = 360.0f;

const BoneSocketBoneChoices::Choice* FindSlot(const BoneSocketBoneChoices& choices, Animation::HumanBone slot)
{
    const auto it = std::find_if(choices.Slots.begin(), choices.Slots.end(),
                                 [slot](const BoneSocketBoneChoices::Choice& choice) { return choice.Slot == slot; });
    return it == choices.Slots.end() ? nullptr : &*it;
}

const BoneSocketBoneChoices::Choice* FindBone(const BoneSocketBoneChoices& choices, std::string_view key)
{
    const auto it = std::find_if(choices.Bones.begin(), choices.Bones.end(),
                                 [key](const BoneSocketBoneChoices::Choice& choice) { return choice.BoneName == key; });
    return it == choices.Bones.end() ? nullptr : &*it;
}

// The tooltip of a picked bone; a key that is not the bone's name in the file names the file's name, as its row does.
std::string BoneTooltip(const BoneSocketBoneChoices::Choice& bone)
{
    if (!bone.KeyIsDerived)
        return "A bone of the character's skeleton.";
    return BoneSocketBoneSearchProvider::BoneDetail(bone) + ".";
}

} // namespace

BoneSocketBoneField::BoneSocketBoneField(ECS::World& world, ECS::EntityHandle socket, PickFn onPick)
    : m_World(&world)
    , m_Socket(socket)
    , m_OnPick(std::move(onPick))
{
    AddClass("bone-socket-bone-field");
    SetClearable(false);
    SetEmptyText("Pick a bone");
}

void BoneSocketBoneField::SetValue(const Components::BoneSocket& socket)
{
    const BoneSocketBoneChoices choices = BoneSocketBoneChoices::Read(*m_World, m_Socket);
    const std::string boneName(socket.BoneNameView());
    m_Shown = {socket.HumanBone, boneName};
    // With no skeleton to check against, the field shows the selector as it is and the notice states the cause.
    const bool canCheck = !choices.Bones.empty();
    if (socket.HumanBone != Animation::HumanBone::None)
    {
        const std::string slotLabel = BoneSocketBoneSearchProvider::SlotLabel(socket.HumanBone);
        if (const BoneSocketBoneChoices::Choice* slot = FindSlot(choices, socket.HumanBone))
        {
            m_Shown = *slot;
            ShowNamed(slotLabel, "Humanoid slot " + slotLabel + ": the rig maps it to the bone '" + slot->BoneName + "'.");
            return;
        }
        if (!boneName.empty() && FindBone(choices, boneName))
        {
            m_Shown = {Animation::HumanBone::None, boneName};
            ShowNamed(boneName, "The rig maps no " + slotLabel + ", so the socket follows the bone '" + boneName + "'.");
            return;
        }
        if (!canCheck)
            ShowNamed(slotLabel, {});
        else
            ShowMissing(slotLabel, "Not mapped: the character has no humanoid rig that maps " + slotLabel + ".");
        return;
    }
    if (boneName.empty())
    {
        ShowEmpty();
        return;
    }
    const BoneSocketBoneChoices::Choice* bone = FindBone(choices, boneName);
    if (bone)
        ShowNamed(boneName, BoneTooltip(*bone));
    else if (!canCheck)
        ShowNamed(boneName, std::string());
    else
        ShowMissing(boneName, "Not found: the skeleton of the character has no bone '" + boneName + "'.");
}

std::unique_ptr<ISearchProvider> BoneSocketBoneField::CreateProvider()
{
    if (!m_World || !m_World->IsValid(m_Socket))
        return nullptr;
    return std::make_unique<BoneSocketBoneSearchProvider>(BoneSocketBoneChoices::Read(*m_World, m_Socket));
}

void BoneSocketBoneField::OnResultSelected(const SearchResultItem& item)
{
    const auto* choice = std::any_cast<BoneSocketBoneChoices::Choice>(&item.UserData);
    if (choice && m_OnPick)
        m_OnPick(*choice);
}

void BoneSocketBoneField::PositionDialog(SearchDialog& dialog)
{
    dialog.SetPanelWidth(std::max(kMinPickerWidthPx, GetLayoutWidth()));
    dialog.SetAnchorPosition(GetLayoutX() + GetLayoutWidth(), GetLayoutY() + GetLayoutHeight(),
                             SearchDialogHorizontalAnchor::TrailingRight, GetLayoutHeight());
}

SearchItemId BoneSocketBoneField::CurrentResultId() const
{
    if (!m_World || !m_World->IsValid(m_Socket))
        return 0;
    return BoneSocketBoneSearchProvider::RowId(BoneSocketBoneChoices::Read(*m_World, m_Socket), m_Shown);
}

bool BoneSocketBoneField::AcceptsPayload(UI::Interaction::PayloadTypeId) const
{
    return false;
}

UI::Interaction::DropFeedback BoneSocketBoneField::CanDrop(const UI::Interaction::DropRequest&) const
{
    return {false, "Pick a slot or a bone from the list"};
}

void BoneSocketBoneField::PerformDrop(const UI::Interaction::DropRequest&) {}

} // namespace GameEngine::Editor

#include "Sky/SkyStarLookRow.h"

#include "Components/Rendering/SkyEnvironment.h"
#include "ECS/ECSTemplates.h"
#include "ECS/World.h"
#include "EditorChangeNotifications.h"
#include "Inspectors/InspectorUIHelpers.h"
#include "Sky/StarLookPresets.h"
#include "UI/Controls/Dropdown.h"

#include <memory>
#include <span>
#include <string>
#include <vector>

namespace GameEngine
{
namespace
{

constexpr const char* kPresetTooltip =
    "Sets the star settings below in one undo step. Reads Custom when a star setting differs from every "
    "preset. Does not change Seen by.";
constexpr const char* kCustomText = "Custom";

std::vector<Dropdown::Option> PresetOptions()
{
    std::vector<Dropdown::Option> options;
    for (const StarLookPreset& preset : StarLookPresets())
        options.push_back({preset.Name, preset.Name, {}, {}, preset.PictureClass, preset.Description});
    return options;
}

// The index of the look the sky's star dials match in the Preset list, or -1 (Custom).
int MatchingLookIndex(const Components::SkyEnvironment* sky)
{
    const StarLookPreset* look = sky ? FindStarLook(*sky) : nullptr;
    return look ? static_cast<int>(look - StarLookPresets().data()) : -1;
}

// The Preset list, kept in step with the sky's dials.
class StarLookField final : public UIElement
{
  public:
    StarLookField(ECS::World* world, ECS::EntityHandle sky, Editor::EditorChangeNotifications* notifications,
                  Editor::UndoRedoService* undo)
        : m_World(world)
        , m_Sky(sky)
        , m_Notifications(notifications)
        , m_Undo(undo)
    {
        AddClass("inspector-field");
        auto presets = std::make_unique<Dropdown>();
        m_Presets = presets.get();
        m_Presets->AddClass("inspector-dropdown");
        m_Presets->SetNoSelectionText(kCustomText);
        m_Presets->SetOptions(PresetOptions());
        AddChild(std::move(presets));
        Refresh();
        m_Presets->SetOnValueChanged([this](const std::string&) { OnPresetPicked(); });
        if (m_Notifications)
        {
            m_Subscription = m_Notifications->SubscribeComponentChanged(
                [this](const Editor::EditorChangeNotifications::ComponentChangedEvent& event) { OnChanged(event); });
        }
    }

    ~StarLookField() override
    {
        if (m_Notifications && m_Subscription)
            m_Notifications->Unsubscribe(m_Subscription);
    }

  private:
    void OnPresetPicked()
    {
        const int index = m_Presets->GetSelectedIndex();
        const std::span<const StarLookPreset> presets = StarLookPresets();
        if (!m_World || index < 0 || static_cast<size_t>(index) >= presets.size())
            return;
        ApplyStarLookPreset(presets[static_cast<size_t>(index)], *m_World, m_Sky, m_Notifications, m_Undo);
        // The dial rows show the values they were built with: rebuild the inspector so they show the look's.
        if (m_Notifications)
            m_Notifications->NotifyComponentChange<Components::SkyEnvironment>(
                m_World, m_Sky, Editor::EditorChangeNotifications::ChangeKind::InspectorRebuild);
    }

    void OnChanged(const Editor::EditorChangeNotifications::ComponentChangedEvent& event)
    {
        if (event.world == m_World && event.entity == m_Sky &&
            event.componentType == ECS::GetComponentTypeId<Components::SkyEnvironment>())
            Refresh();
    }

    void Refresh()
    {
        // An open list belongs to the user: the selection is not moved under the pointer.
        if (m_Presets->IsMenuOpen())
            return;
        const auto* sky = m_World ? m_World->GetComponent<Components::SkyEnvironment>(m_Sky) : nullptr;
        m_Presets->SetSelectedIndexWithoutNotify(MatchingLookIndex(sky));
    }

    ECS::World* m_World = nullptr;
    ECS::EntityHandle m_Sky{};
    Editor::EditorChangeNotifications* m_Notifications = nullptr;
    Editor::UndoRedoService* m_Undo = nullptr;
    Editor::EditorChangeNotifications::SubscriptionToken m_Subscription{};
    Dropdown* m_Presets = nullptr;
};

} // namespace

void AddSkyStarLookRow(UIElement* parent, ECS::World* world, ECS::EntityHandle sky,
                       Editor::EditorChangeNotifications* notifications, Editor::UndoRedoService* undo)
{
    UIElement* row = InspectorUI::AddRow(parent);
    if (!row)
        return;
    InspectorUI::AddLabel(row, "Preset", kPresetTooltip);
    row->AddChild(std::make_unique<StarLookField>(world, sky, notifications, undo));
}

} // namespace GameEngine

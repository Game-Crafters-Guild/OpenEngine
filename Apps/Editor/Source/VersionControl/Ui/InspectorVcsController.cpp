#include "VersionControl/Ui/InspectorVcsController.h"

#include "Components/SceneEntityTag.h"
#include "ECS/World.h"
#include "Editor/Vcs/VcsStatusUi.h"
#include "EditorContext.h"
#include "EditorContextMenu/UIContextMenu.h"
#include "Logger/Logger.h"
#include "Panels/InspectorPanel.h"
#include "Platform/Clipboard.h"
#include "Platform/ContextMenu.h"
#include "Scene/SceneSchemaRegistry.h"
#include "Types/StringUtils.h"
#include "UI/Controls/Label.h"
#include "UI/EditorIcons.h"
#include "UI/InspectorSection.h"
#include "UI/StyleProperties.h"
#include "UI/UIElement.h"
#include "UI/UIEvents.h"
#include "VersionControl/EditorVersionControlService.h"
#include "VersionControl/SceneDiff/SceneBaselineRevert.h"
#include "VersionControl/SceneDiff/SceneDiffLiveOverlay.h"

#include <functional>
#include <algorithm>
#include <cctype>
#include <iterator>
#include <sstream>
#include <string_view>

namespace GameEngine::Editor
{
namespace
{
std::string NormalizeName(std::string_view text)
{
    std::string result;
    result.reserve(text.size());
    for (const char ch : text)
        if (std::isalnum(static_cast<unsigned char>(ch)))
            result.push_back(
                static_cast<char>(std::tolower(static_cast<unsigned char>(ch))));
    return result;
}

// The parts of a scene property key, "Light.intensity" or "Combat::Health.value".
struct PropertyKey
{
    ECS::ComponentTypeId Component = 0; // 0 when the key names no component
    std::string_view Field;
};

PropertyKey ReadPropertyKey(std::string_view key)
{
    const size_t dot = key.find('.');
    if (dot == std::string_view::npos)
        return {};
    const Scene::ISceneComponentSchema* schema = Scene::SceneSchemaRegistry::Find(key.substr(0, dot));
    return {schema ? schema->GetOwnedComponentType() : 0, key.substr(dot + 1)};
}

Label* FindRowLabel(UIElement* element)
{
    if (!element)
        return nullptr;
    if (auto* label = dynamic_cast<Label*>(element);
        label && label->HasClass("inspector-label"))
        return label;
    for (const auto& child : element->GetChildren())
        if (Label* label = FindRowLabel(child.get()))
            return label;
    return nullptr;
}

void CollectRows(UIElement* element, std::vector<UIElement*>& rows)
{
    if (!element)
        return;
    if (element->HasClass("inspector-row"))
        rows.push_back(element);
    for (const auto& child : element->GetChildren())
        CollectRows(child.get(), rows);
}

bool IsContextMenuButton(int button)
{
    return button == 1 || button == 2;
}

const char* DiffClass(SceneDiffState state)
{
    switch (state)
    {
        case SceneDiffState::Added: return "inspector-vcs-diff-added";
        case SceneDiffState::Removed: return "inspector-vcs-diff-removed";
        case SceneDiffState::Modified: return "inspector-vcs-diff-modified";
        case SceneDiffState::Unchanged: return nullptr;
    }
    return nullptr;
}

bool ElementContains(const UIElement* root, const UIElement* target)
{
    if (!root || !target)
        return false;
    if (root == target)
        return true;
    for (const auto& child : root->GetChildren())
        if (ElementContains(child.get(), target))
            return true;
    return false;
}

void RemoveDiffDots(UIElement* element)
{
    if (!element)
        return;
    std::vector<UIElement*> remove;
    for (const auto& child : element->GetChildren())
    {
        if (child->HasClass("inspector-vcs-diff-dot"))
            remove.push_back(child.get());
        else
            RemoveDiffDots(child.get());
    }
    for (UIElement* child : remove)
        element->RemoveChild(child);
}

void RemoveDiffDotFromRow(UIElement* row)
{
    if (!row)
        return;
    std::vector<UIElement*> remove;
    for (const auto& child : row->GetChildren())
        if (child->HasClass("inspector-vcs-diff-dot"))
            remove.push_back(child.get());
    for (UIElement* child : remove)
        row->RemoveChild(child);
}

std::string DiffTooltip(std::string_view providerName,
                        const ScenePropertyDiff& property)
{
    std::ostringstream tooltip;
    if (!providerName.empty())
        tooltip << providerName << " · ";
    tooltip << SceneDiffStateLabel(property.State) << '\n' << property.Key;
    if (!property.OriginalValue.empty())
        tooltip << "\nBaseline: " << property.OriginalValue;
    if (!property.CurrentValue.empty())
        tooltip << "\nCurrent: " << property.CurrentValue;
    return tooltip.str();
}

void InsertDiffDot(UIElement* row, Label* label,
                   const ScenePropertyDiff& property,
                   std::string_view providerName,
                   std::function<void(float, float)> onContextMenu)
{
    if (!row || !label)
        return;
    auto dot = std::make_unique<UIElement>();
    dot->AddClass("inspector-vcs-diff-dot");
    if (const char* cssClass = DiffClass(property.State))
        dot->AddClass(cssClass);
    dot->Style().Set(Style::BackgroundTint,
                         SceneDiffStateColorArgb(property.State));

    dot->SetTooltip(DiffTooltip(providerName, property));
    // Pop on release, not press: the macOS NSMenu tracking loop has to start
    // from a clean button-up state or it swallows the press that opened it and
    // the menu only appears on a second click. The press is still consumed here
    // so it cannot reach the row underneath.
    dot->RegisterEventHandler(
        kEventMouseDown,
        [](UIEvent& event)
        {
            if (IsContextMenuButton(event.Button))
                event.Stop();
        });
    dot->RegisterEventHandler(
        kEventMouseUp,
        [onContextMenu = std::move(onContextMenu)](UIEvent& event)
        {
            if (IsContextMenuButton(event.Button) && onContextMenu)
            {
                onContextMenu(event.X, event.Y);
                event.Stop();
            }
        });

    size_t insertIndex = row->GetChildren().size();
    for (size_t i = 0; i < row->GetChildren().size(); ++i)
        if (ElementContains(row->GetChildren()[i].get(), label))
        {
            insertIndex = i + 1;
            break;
        }
    row->InsertChild(insertIndex, std::move(dot));
}

void InsertPlaceholder(UIElement* row, Label* label)
{
    if (!row || !label)
        return;
    auto dot = std::make_unique<UIElement>();
    dot->AddClass("inspector-vcs-diff-dot");
    dot->AddClass("inspector-vcs-diff-dot-placeholder");

    size_t insertIndex = row->GetChildren().size();
    for (size_t i = 0; i < row->GetChildren().size(); ++i)
        if (ElementContains(row->GetChildren()[i].get(), label))
        {
            insertIndex = i + 1;
            break;
        }
    row->InsertChild(insertIndex, std::move(dot));
}

void ClearDiffClasses(UIElement* element)
{
    if (!element)
        return;
    element->RemoveClass("inspector-vcs-diff-added");
    element->RemoveClass("inspector-vcs-diff-removed");
    element->RemoveClass("inspector-vcs-diff-modified");
    element->RemoveClass("inspector-vcs-diff-section");
    for (const auto& child : element->GetChildren())
        ClearDiffClasses(child.get());
}
} // namespace

InspectorVcsController::InspectorVcsController(InspectorPanel& panel)
    : m_Panel(panel)
{
}

InspectorVcsController::~InspectorVcsController()
{
    DetachService();
}

void InspectorVcsController::DetachService()
{
    // Cancel keeps a refresh that is already queued from running.
    m_AnswersRefresh.Cancel();
    m_AnswersSubscription.Reset();
}

void InspectorVcsController::SetContext(const EditorContext* context)
{
    DetachService();
    SceneVersionControl* scene = EditorVersionControlService::SceneOf(context);
    if (!scene)
        return;
    // Only the markers refresh: a full ShowEntity rebuild here would destroy focus and
    // in-progress edits on every new answer.
    m_AnswersRefresh = UI::UiCoalescedPost(m_Panel.GetPostHandle(), [this]() { ApplyDecorations(); });
    m_AnswersSubscription = scene->AddListener([refresh = m_AnswersRefresh]() { refresh.Request(); });
}

void InspectorVcsController::ApplyDecorations()
{
    RemoveDiffDots(m_Panel.m_TopRoot);
    RemoveDiffDots(m_Panel.m_ContentRoot);
    ClearDiffClasses(m_Panel.m_TopRoot);
    ClearDiffClasses(m_Panel.m_ContentRoot);

    if (!AreVcsSceneDiffIndicatorsVisible())
        return;

    SceneVersionControl* scene = EditorVersionControlService::SceneOf(m_Panel.m_Context);
    if (!scene || !m_Panel.m_World ||
        !m_Panel.m_Entity.IsValid() ||
        !m_Panel.m_World->IsValid(m_Panel.m_Entity))
        return;
    const auto* tag =
        m_Panel.m_World->GetComponent<Components::SceneEntityTag>(
            m_Panel.m_Entity);
    if (!tag || tag->View().empty())
        return;

    // Null also while a job reads the entity; the markers come with its answer.
    const SceneObjectDiff* saved = scene->FindEntity(tag->View()).Diff;
    if (!saved)
        return;
    const SceneObjectDiff object = OverlaySceneDiffWithLiveValues(
        *saved, *m_Panel.m_World, m_Panel.m_Entity);
    if (object.State == SceneDiffState::Unchanged)
        return;

    // Only entities that actually carry a diff reserve the marker column, so an
    // unchanged entity costs no per-row element. Rows within one entity stay
    // aligned, which is the shift the placeholders exist to prevent.
    std::vector<UIElement*> allRows;
    CollectRows(m_Panel.m_ContentRoot, allRows);
    for (UIElement* row : allRows)
        if (Label* label = FindRowLabel(row))
            InsertPlaceholder(row, label);

    const auto nameIt = std::find_if(
        object.Properties.begin(), object.Properties.end(),
        [](const ScenePropertyDiff& property)
        {
            return property.Key == "Name.value";
        });
    if (nameIt != object.Properties.end() &&
        nameIt->State != SceneDiffState::Unchanged && m_Panel.m_TopRoot)
        for (const auto& child : m_Panel.m_TopRoot->GetChildren())
            if (child->HasClass("inspector-header-container"))
                if (const char* cssClass = DiffClass(nameIt->State))
                    child->AddClass(cssClass);

    struct ChangedField
    {
        ECS::ComponentTypeId Component = 0;
        std::string Name;
        ScenePropertyDiff Property;
    };
    std::vector<ChangedField> allChangedFields;
    for (const ScenePropertyDiff& property : object.Properties)
    {
        if (property.State == SceneDiffState::Unchanged)
            continue;
        if (const PropertyKey key = ReadPropertyKey(property.Key); key.Component != 0)
            allChangedFields.push_back({key.Component, NormalizeName(key.Field), property});
    }

    for (const auto& [section, typeId] : m_Panel.m_SectionTypeIds)
    {
        std::vector<ChangedField> changedFields;
        std::ranges::copy_if(allChangedFields, std::back_inserter(changedFields),
                             [typeId](const ChangedField& field) { return field.Component == typeId; });
        if (changedFields.empty())
            continue;

        section->AddClass("inspector-vcs-diff-section");
        section->AddClass(DiffClass(object.State));
        std::vector<UIElement*> rows;
        CollectRows(section->GetContentRoot(), rows);
        for (UIElement* row : rows)
        {
            Label* label = FindRowLabel(row);
            if (!label)
                continue;
            const std::string rowName = NormalizeName(label->GetText());
            const auto fieldIt = std::find_if(
                changedFields.begin(), changedFields.end(),
                [&rowName](const ChangedField& field)
                {
                    return field.Name == rowName;
                });
            if (fieldIt == changedFields.end())
                continue;
            RemoveDiffDotFromRow(row);
            InsertDiffDot(
                row, label, fieldIt->Property, scene->ProviderName(),
                [this, property = fieldIt->Property](float x, float y)
                {
                    ShowPropertyContextMenu(property, x, y);
                });
        }
    }
}

void InspectorVcsController::ShowPropertyContextMenu(
    const ScenePropertyDiff& property, float x, float y)
{
    if (!m_Panel.m_Window)
        return;
    if (!m_ContextMenu)
        m_ContextMenu = CreateContextMenu();
    if (!m_ContextMenu)
        return;

    constexpr uint32_t kRevertProperty = 1;
    constexpr uint32_t kCopyBaseline = 2;
    constexpr uint32_t kCopyCurrent = 3;
    m_ContextMenu->Clear();
    m_ContextMenu->SetCommandHandler(
        [this, property](uint32_t command)
        {
            if (command == kRevertProperty)
                RevertProperty(property);
            else if (command == kCopyBaseline)
                Platform::SetClipboardText(property.OriginalValue.c_str());
            else if (command == kCopyCurrent)
                Platform::SetClipboardText(property.CurrentValue.c_str());
        });

    ContextMenuBuilder builder;
    builder.AddItem(
        "Revert Property to Baseline", kRevertProperty,
        property.OriginalValue.empty() ? MenuItemFlag_Disabled
                                       : MenuItemFlag_None,
        0, EditorIcons::kReset);
    builder.AddItem(
        "Copy Baseline Value", kCopyBaseline,
        property.OriginalValue.empty() ? MenuItemFlag_Disabled
                                       : MenuItemFlag_None,
        10, EditorIcons::kCopy);
    builder.AddItem(
        "Copy Current Value", kCopyCurrent,
        property.CurrentValue.empty() ? MenuItemFlag_Disabled
                                      : MenuItemFlag_None,
        20, EditorIcons::kCopy);
    builder.Build(m_ContextMenu.get());
    m_ContextMenu->Show(
        m_Panel.m_Window, static_cast<int>(x), static_cast<int>(y));
}

void InspectorVcsController::RevertProperty(const ScenePropertyDiff& property)
{
    if (!m_Panel.m_World || !m_Panel.m_Entity.IsValid() ||
        !m_Panel.m_World->IsValid(m_Panel.m_Entity) ||
        property.OriginalValue.empty())
        return;
    std::string error;
    if (!RevertPropertyToBaseline(*m_Panel.m_World, m_Panel.m_Entity, property, m_Panel.m_Undo,
                                  m_Panel.m_ChangeNotifications, error))
    {
        Logger::Log::Warning(
            "Inspector scene diff: failed to revert '{}': {}",
            property.Key, error);
        return;
    }
    m_Panel.ShowEntity(
        m_Panel.m_World, m_Panel.m_Entity, false, false);
}

} // namespace GameEngine::Editor

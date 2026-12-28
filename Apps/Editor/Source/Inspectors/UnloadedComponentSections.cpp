#include "Inspectors/UnloadedComponentSections.h"

#include "ECS/UnresolvedComponentStore.h"
#include "ECS/World.h"
#include "EditorContext.h"
#include "Inspectors/InspectorUIHelpers.h"
#include "Scene/SceneIO.h"
#include "Scene/SceneSchemaRegistry.h"
#include "Types/StringUtils.h"
#include "UI/Controls/TextField.h"
#include "UI/InspectorSection.h"

#include <cstdint>
#include <memory>
#include <string>
#include <utility>

namespace GameEngine::Editor
{
namespace
{

constexpr std::uint32_t kUnloadedIconTint = 0xFFD7A13Bu; // amber

#if GE_ENABLE_SCRIPTING
constexpr const char* kUnloadedTooltip =
    "No loaded code registers this component, so it does nothing. Its values are kept in "
    "the scene and applied when a module that registers it loads; remove it if none does.";
#else
// A C# component can never register in a build without C# scripting, so "remove it"
// would delete authored data a scripting build still reads.
constexpr const char* kUnloadedTooltip =
    "No loaded code registers this component, so it does nothing. This build has no C# "
    "scripting: a C# component's values are kept in the scene and apply when the project "
    "opens in a build with scripting.";
#endif

// Writes the text of the field into the store, so the next save writes it and a module that loads reads it. `kept` is
// the value that the store holds. An edit that the user takes back also commits, and it is no change of the scene.
void WriteKeptValue(ECS::World& world, ECS::EntityHandle entity, const std::string& component,
                    const std::string& property, const std::string& value, std::string& kept,
                    const EditorContext* editorContext)
{
    if (value == kept || !world.GetUnresolvedComponents().SetPropText(entity, component, property, value))
        return;
    kept = value;
    if (editorContext && editorContext->OnSceneDirty)
        editorContext->OnSceneDirty();
}

void AddKeptValueRow(UIElement* body, ECS::World& world, ECS::EntityHandle entity, const std::string& component,
                     const std::pair<std::string, std::string>& property, const EditorContext* editorContext)
{
    TextField* field =
        InspectorUI::AddTextRow(body, IdentifierToWords(property.first), property.second, property.first.c_str());
    field->SetOnCommit(
        [&world, entity, component, name = property.first, kept = property.second, field, editorContext]() mutable
        { WriteKeptValue(world, entity, component, name, field->GetValue(), kept, editorContext); });
}

} // namespace

int AddUnloadedComponentSections(UIElement& parent, ECS::World& world, ECS::EntityHandle entity,
                                 const EditorContext* editorContext)
{
    const ECS::UnresolvedComponentStore* store = world.TryGetUnresolvedComponents();
    if (!store)
        return 0;
    const auto entry = store->Map().find(entity);
    if (entry == store->Map().end())
        return 0;
    int sections = 0;
    for (const ECS::PreservedComponent& preserved : entry->second)
    {
        if (preserved.Name == Scene::kLostPrefabLines) // no component: AddLostSourceNotice tells about it
            continue;
        ++sections;
        InspectorSection* section =
            InspectorUI::AddControl(&parent, std::make_unique<InspectorSection>(preserved.Name));
        const std::string unclear = Scene::SceneSchemaRegistry::DescribeUnclearName(preserved.Name);
        const std::string tooltip = unclear.empty() ? std::string(kUnloadedTooltip)
                                                    : "This name does not say which component it is: " + unclear +
                                                          ". Write the full name in the file, or rename one component. "
                                                          "Its values are kept in the scene and do nothing until then.";
        section->SetHeaderTooltip(tooltip);
        section->SetEnabledTogglePlaceholder(true); // a type that no code registers has no switch
        section->SetHeaderIconClass("inspector-section-icon-unloaded");
        section->SetHeaderIconTint(kUnloadedIconTint);
        section->SetHeaderBadge(unclear.empty() ? "Not Registered" : "Name Not Clear", tooltip);
        UIElement* body = section->GetContentRoot();
        if (preserved.Props.empty())
            InspectorUI::AddLine(body, "(no preserved values)");
        for (const auto& property : preserved.Props)
            AddKeptValueRow(body, world, entity, preserved.Name, property, editorContext);
    }
    return sections;
}

} // namespace GameEngine::Editor

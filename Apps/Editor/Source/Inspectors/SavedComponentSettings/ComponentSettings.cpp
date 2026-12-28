#include "Inspectors/SavedComponentSettings/ComponentSettings.h"

#include "Components/Terrain/Terrain.h"
#include "ECS/Component/ComponentFactory.h"
#include "ECS/Component/ComponentRegistry.h"
#include "ECS/ECSTemplates.h"
#include "ECS/Entity.h"
#include "Inspectors/InspectorComponent/ComponentTitle.h"
#include "Inspectors/SavedComponentSettings/UnreadTexts.h"
#include "Logger/Logger.h"
#include "Scene/RuntimeState.h"
#include "Scene/SceneIOContext.h"
#include "Scene/SceneSchemaRegistry.h"
#include "Types/StringUtils.h"
#include "UndoRedo/EntityComponentsEdit.h"
#include "UndoRedo/UndoRedoService.h"

#include <algorithm>
#include <optional>
#include <utility>

namespace GameEngine::Editor
{
namespace
{
using Lines = std::vector<std::pair<std::string_view, std::string_view>>;

// Applies `lines` and takes those out that the component does not take: `outLeftOut` gets a text for each of them. False
// when the component takes none.
bool ApplySettings(ECS::World& world, ECS::EntityHandle entity, const Scene::ISceneComponentSchema& schema,
                   Scene::ISceneAssetResolver* assets, Lines& lines, std::vector<std::string>& outLeftOut)
{
    std::vector<std::string> unknownFields;
    Scene::SceneReadContext context{};
    context.Resolver = assets;
    context.UnknownFields = &unknownFields;
    std::vector<Scene::RefusedLine> refused = Scene::ApplyAcceptedLines(schema, world, entity, context, lines);
    for (Scene::RefusedLine& line : refused)
    {
        lines[line.Index].first = {};
        // A schema that refuses the block as a whole gives the same text for each line.
        if (outLeftOut.empty() || outLeftOut.back() != line.Error)
            outLeftOut.push_back(std::move(line.Error));
    }
    for (const std::string& field : unknownFields)
        outLeftOut.push_back(field + " (the component has no such field now)");
    std::erase_if(lines, [&unknownFields](const auto& line)
                  { return line.first.empty() || std::ranges::find(unknownFields, line.first) != unknownFields.end(); });
    return !lines.empty();
}

// The lines of each field of the component. A set link to another entity reads as an empty one.
std::vector<std::string> LinesOfEveryField(const ECS::World& world, ECS::EntityHandle entity,
                                           const Scene::ISceneComponentSchema& schema)
{
    Scene::SceneWriteContext context = Scene::SceneWriteContext::WithoutWorld();
    context.WriteEveryField = true;
    std::vector<std::string> lines;
    schema.Serialize(world, entity, context, lines);
    return lines;
}

// Splits `lines` into the lower-case name and the value of each field. The name of the component can have changed after
// the save, so a line can have each of its names. The values point into `lines`.
std::vector<std::pair<std::string, std::string_view>> SplitLines(const Scene::ISceneComponentSchema& schema,
                                                                 const std::vector<std::string>& lines)
{
    std::vector<std::pair<std::string, std::string_view>> values;
    values.reserve(lines.size());
    std::string_view key;
    std::string_view value;
    for (const std::string& line : lines)
    {
        const std::vector<std::string_view> parts = Split(line, '.');
        if (!parts.empty() && IsNameOfComponent(parts.front(), schema.GetOwnedComponentType()) &&
            Scene::SplitComponentLine(line, parts.front(), key, value))
            values.emplace_back(ToLowerAscii(key), value);
    }
    return values;
}

// The files that the component names and that the editor writes for its entity alone.
std::vector<std::pair<GUID, AssetType>> FilesOfTheEntity(const ECS::World& world, ECS::EntityHandle entity,
                                                         const Scene::ISceneComponentSchema& schema)
{
    std::vector<std::pair<GUID, AssetType>> files;
    schema.EnumerateAssetReferences(world, entity,
                                    [&](const GUID& file, AssetType type, std::string_view, std::string_view field)
                                    {
                                        if (!schema.IsSavedInSettings(world, entity, ToLowerAscii(field)))
                                            files.emplace_back(file, type);
                                    });
    return files;
}

// Gives the component the runtime state that it had before a write: a scene line of a terrain clears the handles that
// the terrain service does not know.
void KeepRuntimeState(ECS::World& world, ECS::EntityHandle entity, ECS::ComponentTypeId typeId,
                      std::span<const std::uint8_t> before)
{
    std::vector<std::uint8_t> values;
    if (!Scene::HasRuntimeState(typeId) || !world.CaptureComponentBytes(entity, typeId, values))
        return;
    Scene::TakeRuntimeState(typeId, values, before);
    world.ApplyComponentBytesImmediate(entity, typeId, values);
}

// Gives the terrain of `entity` the scene that baked it. No scene file has a line for it.
void KeepBakeOrigin(ECS::World& world, ECS::EntityHandle entity, const Components::Terrain& before)
{
    Components::Terrain terrain = *world.GetComponent<Components::Terrain>(entity);
    terrain.BakeOriginScene = before.BakeOriginScene;
    world.AddComponentImmediate(entity, terrain);
}
} // namespace

bool IsNameOfComponent(std::string_view name, ECS::ComponentTypeId typeId)
{
    // An entity can have a component that a reload moved to another namespace. A file still gives it its short name,
    // and that name finds the new component.
    const std::string_view present = Scene::SceneSchemaRegistry::SchemaTokenForComponentType(typeId);
    if (!present.empty() && EqualsIgnoreCase(name, present))
        return true;
    const Scene::ISceneComponentSchema* schema = Scene::SceneSchemaRegistry::Find(name);
    return schema && schema->GetOwnedComponentType() == typeId;
}

std::vector<std::string> ReadComponentSettings(const ECS::World& world, ECS::EntityHandle entity,
                                               ECS::ComponentTypeId typeId, std::string_view* outReason)
{
    std::string_view reason;
    std::vector<std::string> lines;
    const Scene::ISceneComponentSchema* schema = Scene::SceneSchemaRegistry::SchemaForComponentType(typeId);
    if (!ECS::ComponentRegistry::GetHandler(typeId))
        reason = "Its module is not loaded";
    else if (schema && schema->KeepsValuesInStore())
        reason = "Settings cannot hold all the data of this component";
    else if (schema)
    {
        // A field at its empty state has a line too, so a restore clears it. A field that is no choice of the user has
        // none: a restore would take the entity's sculpt away, or give it the sculpt of another one.
        lines = LinesOfEveryField(world, entity, *schema);
        std::string_view key;
        std::string_view value;
        std::erase_if(lines, [&](const std::string& line)
                      { return !Scene::SplitComponentLine(line, schema->GetComponentName(), key, value) ||
                               !schema->IsSavedInSettings(world, entity, ToLowerAscii(key)); });
        // Without the ids of a save, a set link reads as an empty one. The line of a set link is the one that differs
        // when links are written as handles.
        Scene::SceneWriteContext context = Scene::SceneWriteContext::WithoutWorld();
        context.WriteEveryField = true;
        context.WriteReferencesAsHandles = true;
        std::vector<std::string> linesWithHandles;
        schema->Serialize(world, entity, context, linesWithHandles);
        const bool hasLines = !lines.empty();
        std::erase_if(lines, [&](const std::string& line)
                      { return std::ranges::find(linesWithHandles, line) == linesWithHandles.end(); });
        if (hasLines && lines.empty())
            reason = "Settings do not keep links to other entities";
    }
    if (lines.empty() && reason.empty())
        reason = "It has no values to save";
    if (outReason)
        *outReason = reason;
    return lines;
}

bool RestoreComponentSettings(ECS::World& world, ECS::EntityHandle entity, ECS::ComponentTypeId typeId,
                              const ComponentSettings& settings, Scene::ISceneAssetResolver* assets,
                              UndoRedoService* undo, EditorChangeNotifications* notifications, std::string& outNotice)
{
    const Scene::ISceneComponentSchema* schema = Scene::SceneSchemaRegistry::SchemaForComponentType(typeId);
    if (!schema)
    {
        outNotice = "The module of the component is not loaded. Load the module, then restore the settings again.";
        return false;
    }
    const std::vector<std::pair<std::string, std::string_view>> values = SplitLines(*schema, settings.Lines);
    std::vector<std::string> leftOut;
    std::vector<std::string> endedTexts;
    const std::string label = "Restore " + ComponentTitle(typeId) + " " + settings.Name;
    const auto apply = [&]
    {
        std::vector<std::uint8_t> before;
        (void)world.CaptureComponentBytes(entity, typeId, before);
        UnreadTexts unread(world, entity, typeId);
        Lines lines(values.begin(), values.end());
        const bool isApplied = ApplySettings(world, entity, *schema, assets, lines, leftOut);
        KeepRuntimeState(world, entity, typeId, before);
        unread.EndReplaced(endedTexts);
        return isApplied;
    };
    const bool restored =
        CommitAnnouncedComponentsEdit(world, entity, undo, notifications, label, {&typeId, 1}, apply);
    const std::string leftOutText = Join(leftOut, "; ");
    if (!restored)
    {
        outNotice = leftOut.empty() ? "The saved settings hold no values for this component. Save them again."
                                    : "The component takes none of the saved values: " + leftOutText;
        return false;
    }
    outNotice = UnreadTexts::Notice(endedTexts);
    if (!leftOut.empty())
        Logger::Log::Warning("{}: these saved values are left out: {}", label, leftOutText);
    return true;
}

bool WriteComponentSettings(ECS::World& world, ECS::EntityHandle entity, ECS::ComponentTypeId typeId,
                            const std::vector<std::uint8_t>& values, Scene::ISceneAssetResolver* assets,
                            std::string& outError, std::vector<std::pair<GUID, AssetType>>* outFilesLeftOut)
{
    std::vector<std::uint8_t> defaults;
    if (!world.HasComponent(entity, typeId) && ECS::ComponentFactory::GetDefaultBytes(typeId, defaults))
        world.ApplyComponentBytesImmediate(entity, typeId, defaults);
    std::vector<std::uint8_t> before;
    (void)world.CaptureComponentBytes(entity, typeId, before);
    std::vector<std::uint8_t> written = values;
    Scene::TakeRuntimeState(typeId, written, before);
    std::optional<Components::Terrain> terrain;
    if (typeId == ECS::GetComponentTypeId<Components::Terrain>())
        if (const auto* present = world.GetComponent<Components::Terrain>(entity))
            terrain = *present;
    const Scene::ISceneComponentSchema* schema = Scene::SceneSchemaRegistry::SchemaForComponentType(typeId);
    const std::vector<std::string> lines = schema ? LinesOfEveryField(world, entity, *schema)
                                                  : std::vector<std::string>{};
    if (!world.ApplyComponentBytesImmediate(entity, typeId, written))
    {
        outError = ComponentTitle(typeId) + " does not take the values.";
        return false;
    }
    if (!schema)
        return true;
    const std::vector<std::pair<GUID, AssetType>> named = FilesOfTheEntity(world, entity, *schema);
    std::vector<std::pair<std::string, std::string_view>> kept = SplitLines(*schema, lines);
    std::erase_if(kept, [&](const auto& field) { return schema->IsSavedInSettings(world, entity, field.first); });
    std::vector<std::string> leftOut;
    Lines keptLines(kept.begin(), kept.end());
    if (!keptLines.empty())
        ApplySettings(world, entity, *schema, assets, keptLines, leftOut);
    KeepRuntimeState(world, entity, typeId, before);
    if (terrain)
        KeepBakeOrigin(world, entity, *terrain);
    if (outFilesLeftOut)
    {
        const std::vector<std::pair<GUID, AssetType>> present = FilesOfTheEntity(world, entity, *schema);
        for (const std::pair<GUID, AssetType>& file : named)
            if (std::ranges::find(present, file) == present.end())
                outFilesLeftOut->push_back(file);
    }
    if (leftOut.empty())
        return true;
    outError = "The scene format of " + ComponentTitle(typeId) +
               " does not take back a value that it writes. This change would lose: " + Join(leftOut, "; ");
    return false;
}

bool ResetComponentValues(ECS::World& world, ECS::EntityHandle entity, ECS::ComponentTypeId typeId,
                          std::vector<std::uint8_t> values, Scene::ISceneAssetResolver* assets, UndoRedoService* undo,
                          EditorChangeNotifications* notifications, std::string& outNotice)
{
    if (!world.HasComponent(entity, typeId))
    {
        outNotice = "The entity does not have this component any more.";
        return false;
    }
    std::vector<std::string> endedTexts;
    const auto reset = [&]
    {
        UnreadTexts unread(world, entity, typeId);
        if (!WriteComponentSettings(world, entity, typeId, values, assets, outNotice))
            return false;
        if (const Scene::ISceneComponentSchema* schema = Scene::SceneSchemaRegistry::SchemaForComponentType(typeId))
            unread.EndSaved(*schema, endedTexts);
        return true;
    };
    if (!CommitAnnouncedComponentsEdit(world, entity, undo, notifications, "Reset " + ComponentTitle(typeId) + " values",
                                       {&typeId, 1}, reset))
        return false;
    outNotice = UnreadTexts::Notice(endedTexts);
    return true;
}

} // namespace GameEngine::Editor

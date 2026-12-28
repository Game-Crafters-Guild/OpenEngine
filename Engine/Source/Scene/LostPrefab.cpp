#include "Scene/LostPrefab.h"

#include "Components/SceneLostPrefab.h"
#include "ECS/ECSTemplates.h"
#include "ECS/UnresolvedComponentStore.h"
#include "Scene/PrefabOverrideWriter.h"
#include "Scene/SavedComponentSchemas.h"
#include "Scene/SceneFileIds.h"
#include "Scene/SceneIO.h"
#include "Scene/SceneIOContext.h"
#include "Scene/SceneSchemaRegistry.h"
#include "Types/PathUtils.h"
#include "Types/StringUtils.h"

#include <algorithm>
#include <span>
#include <string_view>
#include <utility>
#include <vector>

namespace GameEngine::Scene
{

namespace
{

// One line of the body of a [prefab] section. A line with a sign ("+Light", "-lid/Collider", "-entity lid") has no
// value.
struct SectionLine
{
    std::string Key;
    std::string Value;
    int Number = 0; // in the file; 0 for a line of a save

    bool HasSign() const { return Key.starts_with('+') || Key.starts_with('-'); }
};

const std::string& AsAuthored(const std::string& authored, const std::string& lowered)
{
    return authored.empty() ? lowered : authored;
}

// The lines of `section` in the order of the file. A line that the read could not take apart is not one of them, as in
// each other section.
std::vector<SectionLine> LinesOf(const SceneReadContext& ctx, const SceneDoc::PrefabInstanceSection& section)
{
    std::vector<SectionLine> lines;
    for (const auto& fields : section.changedFields)
        for (const SceneDoc::ComponentProps& component : fields.components)
            for (const auto& [property, value] : component.props)
                lines.push_back({Addressed(fields.address, AsAuthored(component.originalName, component.name) + "." +
                                                               AsAuthored(value.originalKey, property)),
                                 WithAssetReferences(ctx, value.value), value.line});
    for (const auto& added : section.addedComponents)
        lines.push_back({"+" + Addressed(added.address, added.authoredName), {}, added.line});
    for (const auto& removed : section.removedComponents)
        lines.push_back({"-" + Addressed(removed.address, removed.authoredName), {}, removed.line});
    for (const auto& removed : section.removedEntities)
        lines.push_back({"-entity " + removed.address, {}, removed.line});
    std::ranges::stable_sort(lines, {}, &SectionLine::Number);
    return lines;
}

// The name of the component of the root that the line `key` is about. Empty for a line about a part.
std::string_view RootComponentOf(std::string_view key)
{
    if (key.starts_with('+') || key.starts_with('-'))
        key.remove_prefix(1);
    // "Component", "Component.field", or "entity address"
    if (key.find_first_of("/ ") != std::string_view::npos)
        return {};
    const std::size_t dot = key.find('.');
    return key.substr(0, dot);
}

bool IsAboutRootComponent(const SectionLine& line, std::string_view component)
{
    return EqualsIgnoreCase(RootComponentOf(line.Key), component);
}

// True for a component that the root has without its prefab: its place, its name and its switch.
bool StandsWithoutPrefab(std::string_view loweredName)
{
    return IsPlacementComponent(loweredName) || loweredName == "disabled";
}

// Gives `root`, an entity of the instance `id`, its place, its name and its switch from `lines`. What they do not say,
// or say in a way that does not apply, has the value of a new entity, and the name is that of the prefab file
// `prefabPath`, else the id. A line that does not apply is kept with the others, so it has no row in a load report.
void PlaceRoot(ECS::World& world, const SceneReadContext& ctx, ECS::EntityHandle root, const std::string& id,
               std::string_view prefabPath, std::span<const SectionLine> lines)
{
    SceneDoc::ComponentProperties blocks{{"transform", "Transform", {}}};
    for (const SectionLine& line : lines)
    {
        const std::string_view component = RootComponentOf(line.Key);
        const std::string name = ToLowerAscii(component);
        if (line.Key.starts_with('-') || !StandsWithoutPrefab(name))
            continue;
        auto block = std::ranges::find(blocks, name, &SceneDoc::ComponentProps::name);
        if (block == blocks.end())
            block = blocks.insert(blocks.end(), {name, std::string(component), {}});
        if (line.HasSign())
            continue;
        const std::string property = line.Key.substr(component.size() + 1);
        block->props.emplace_back(ToLowerAscii(property), SceneDoc::PropValue{line.Value, 0, property});
    }
    for (const SceneDoc::ComponentProps& block : blocks)
        ApplyComponentBlock(world, ctx, *SceneSchemaRegistry::Find(block.name), root, block, id, {}, 0, nullptr);
    const std::string fileName = PathToUtf8(PathFromUtf8(prefabPath).stem());
    ApplyFallbackName(world, ctx, root, fileName.empty() ? LastIdOf(id) : std::string_view(fileName), id);
    for (const SectionLine& line : lines)
    {
        const std::string name = ToLowerAscii(RootComponentOf(line.Key));
        if (line.Key.starts_with('-') && StandsWithoutPrefab(name))
            SceneSchemaRegistry::Find(name)->Remove(world, root);
    }
}

// Puts "`key` = `value`" in the place of the line of `key`, else after the last line of the same component of the root,
// else at the end.
void SetLine(std::vector<SectionLine>& lines, std::string_view key, std::string_view value)
{
    if (const auto line = std::ranges::find_if(lines, [key](const SectionLine& other)
                                               { return EqualsIgnoreCase(other.Key, key); });
        line != lines.end())
    {
        line->Value = value;
        return;
    }
    const std::string_view component = RootComponentOf(key);
    const auto last = std::find_if(lines.rbegin(), lines.rend(), [component](const SectionLine& other)
                                   { return IsAboutRootComponent(other, component); });
    lines.insert(last == lines.rend() ? lines.end() : last.base(), {std::string(key), std::string(value)});
}

const ComponentText* FindText(const std::vector<ComponentText>& texts, std::string_view key)
{
    const auto text = std::ranges::find(texts, key, &ComponentText::key);
    return text == texts.end() ? nullptr : &*text;
}

// Puts into `lines` each difference between the root as the lines made it, `opened`, and the root now. `saved` has the
// lines of a component that the root got since the load.
void TakeChanges(std::vector<SectionLine>& lines, const std::vector<ComponentText>& opened,
                 const std::vector<ComponentText>& now, const std::vector<ComponentText>& saved)
{
    for (const ComponentText& text : now)
    {
        if (text.key == kLostPrefabLines)
            continue;
        const ComponentText* before = FindText(opened, text.key);
        const bool isAdded = !before && !IsPlacementComponent(text.key);
        if (isAdded)
        {
            // The section can say what this component is with the prefab. The root now has another one.
            std::erase_if(lines, [&text](const SectionLine& line) { return IsAboutRootComponent(line, text.token); });
            SetLine(lines, "+" + text.token, {});
        }
        for (const std::string& line : isAdded ? FindText(saved, text.key)->lines : text.lines)
        {
            const std::size_t equals = line.find(" = ");
            const bool isKept = before && std::ranges::find(before->lines, line) != before->lines.end();
            if (equals != std::string::npos && !isKept)
                SetLine(lines, std::string_view(line).substr(0, equals), std::string_view(line).substr(equals + 3));
        }
    }
    for (const ComponentText& text : opened)
    {
        if (FindText(now, text.key))
            continue;
        const auto isAddition = [addition = "+" + text.token](const SectionLine& line)
        { return EqualsIgnoreCase(line.Key, addition); };
        const bool isOfPrefab = std::ranges::none_of(lines, isAddition);
        std::erase_if(lines, [&text](const SectionLine& line) { return IsAboutRootComponent(line, text.token); });
        // The prefab can have the component too. The order of the siblings has no such line (WriteEntityOverrides).
        if (isOfPrefab && text.key != "hierarchyorder")
            lines.push_back({"-" + text.token, {}});
    }
}

} // namespace

Components::SceneLostPrefab MakeSceneLostPrefab(const SceneDoc::Resource& source, const SceneIOError& fault,
                                                const std::filesystem::path& projectRoot)
{
    Components::SceneLostPrefab lost;
    lost.SourcePath = Memory::ProcessLifetimeText(source.path);
    lost.SourceGuid = Memory::ProcessLifetimeText(source.guid);
    lost.Reason = Memory::ProcessLifetimeText(FaultText(fault, projectRoot));
    return lost;
}

void KeepLostPrefabLines(ECS::World& world, const SceneReadContext& ctx, ECS::EntityHandle root, const std::string& id,
                         const SceneDoc::PrefabInstanceSection& section, const std::filesystem::path& file,
                         SceneDegradation* degradation)
{
    const std::size_t firstRow = degradation ? degradation->skips.size() : 0;
    const std::string prefab(world.GetComponent<Components::SceneLostPrefab>(root)->SourcePath.View());
    std::vector<SectionLine> lines = LinesOf(ctx, section);
    PlaceRoot(world, ctx, root, id, prefab, lines);
    ECS::PreservedComponent kept;
    kept.Name = kLostPrefabLines;
    for (SectionLine& line : lines)
    {
        RecordNamedEntity(ctx, line.Value, kept.NamedEntities);
        kept.Props.emplace_back(std::move(line.Key), std::move(line.Value));
    }
    world.GetUnresolvedComponents().Add(root, std::move(kept));
    RecordUnreadLines(section.unreadLines, id, file, root, firstRow, degradation);
}

void WriteLostPrefabBody(ECS::World& world, ECS::EntityHandle root, const std::string& id, ECS::World& scratch,
                         const SceneWriteContext& context, SavedComponentSchemas& schemas, std::string& out)
{
    std::vector<SectionLine> lines;
    const ECS::UnresolvedComponentStore* store = world.TryGetUnresolvedComponents();
    if (const ECS::PreservedComponent* kept = store ? store->FindComponent(root, kLostPrefabLines) : nullptr)
        for (const auto& [key, value] : kept->Props)
            lines.push_back({key, value});
    // The file does not need the place of the instance now, so the one that the last file had must not stay.
    if (context.PlacesToWrite && !context.PlacesToWrite->contains(root))
        std::erase_if(lines, [](const SectionLine& line) { return IsAboutRootComponent(line, "HierarchyOrder"); });

    SceneLoadOptions options;
    options.Read.AssetResolver = context.Resolver;
    options.Read.AssetRootOverride = context.AssetRoot;
    const std::filesystem::path noFile;
    const SceneReadContext readContext = MakeDocumentLoadContext(scratch, noFile, SceneDoc{}, options);
    const ECS::EntityHandle opened = scratch.CreateEntity();
    PlaceRoot(scratch, readContext, opened, id,
              world.GetComponent<Components::SceneLostPrefab>(root)->SourcePath.View(), lines);

    // A field that a person set back to its default differs from the kept line too.
    SceneWriteContext everyField = context;
    everyField.WriteEveryField = true;
    everyField.LinesLeftOut = nullptr;
    SceneWriteContext openedContext = everyField;
    openedContext.PlacesToWrite = nullptr; // its handles are those of the scene
    std::vector<ComponentText> openedText;
    std::vector<ComponentText> now;
    std::vector<ComponentText> saved;
    CollectComponentText(scratch, opened, openedContext, schemas, openedText);
    CollectComponentText(world, root, everyField, schemas, now);
    CollectComponentText(world, root, context, schemas, saved);
    scratch.DestroyEntityImmediate(opened);
    TakeChanges(lines, openedText, now, saved);

    for (const SectionLine& line : lines)
        out.append(line.HasSign() ? line.Key : line.Key + " = " + line.Value).append(1, '\n');
}

std::string DescribeLostPrefab(const ECS::World& world, ECS::EntityHandle entity)
{
    const auto* lost = world.GetComponent<Components::SceneLostPrefab>(entity);
    if (!lost)
        return {};
    return "This object is an instance of a prefab that did not load, so its parts are not here. A save keeps the "
           "instance and its changes. Repair the prefab and open the scene again, or delete this object. The cause: " +
           std::string(lost->Reason.View());
}

} // namespace GameEngine::Scene

#include "VersionControl/SceneDiff/SceneDiff.h"

#include "Scene/SceneValue.h"
#include "Types/StringUtils.h"
#include "VersionControl/SceneDiff/SceneSections.h"

#include <algorithm>

namespace GameEngine::Editor
{
namespace
{
constexpr std::string_view kEntityKeyPrefix = "entity:";

struct ParsedProperty
{
    std::string_view Key;
    std::string_view Value;
};

// The "key = value" lines of one object in file order. A key that the file repeats keeps its first place and
// its last value, as a scene load does.
struct ParsedProperties
{
    std::vector<ParsedProperty> InOrder;
    FastHashMap<std::string_view, size_t, StringHash> IndexByKey;

    const std::string_view* Find(std::string_view key) const
    {
        const auto found = IndexByKey.find(key);
        return found == IndexByKey.end() ? nullptr : &InOrder[found->second].Value;
    }
};

void AddProperties(std::string_view sectionText, ParsedProperties& properties)
{
    while (!sectionText.empty())
    {
        const std::string_view line = TakeTrimmedLine(sectionText);
        const bool isHeaderOrComment = line.starts_with('[') || line.starts_with(';') || line.starts_with('#');
        if (isHeaderOrComment)
            continue;
        const size_t equals = line.find('=');
        if (equals == std::string_view::npos)
            continue;
        const std::string_view key = TrimWhitespaceView(line.substr(0, equals));
        const std::string_view value = TrimWhitespaceView(line.substr(equals + 1));
        const auto [entry, inserted] = properties.IndexByKey.try_emplace(key, properties.InOrder.size());
        if (inserted)
            properties.InOrder.push_back({key, value});
        else
            properties.InOrder[entry->second].Value = value;
    }
}

ParsedProperties ParseProperties(const SceneSection* section)
{
    ParsedProperties properties;
    if (!section)
        return properties;
    AddProperties(section->Text, properties);
    for (const std::string_view text : section->RepeatedTexts)
        AddProperties(text, properties);
    return properties;
}

std::string LabelOf(const SceneSection* section, const ParsedProperties& properties)
{
    if (!section)
        return {};
    if (const std::string_view* name = properties.Find("Name.value"))
    {
        std::string text;
        return Scene::ParseQuotedString(*name, text) ? text : std::string(*name);
    }
    return std::string(!section->Key.Identity.empty() ? section->Key.Identity : section->Key.Type);
}

// The order of the original scene, then what only the current scene holds. Ends early at an abort.
template <typename Visit>
void VisitSectionPairs(const SceneSections& original, const SceneSections& current, const std::atomic<bool>& abort,
                       Visit&& visit)
{
    for (const SceneSection& section : original.All())
    {
        if (abort.load(std::memory_order_relaxed))
            return;
        visit(&section, current.Find(section.Key));
    }
    for (const SceneSection& section : current.All())
    {
        if (abort.load(std::memory_order_relaxed))
            return;
        if (!original.Find(section.Key))
            visit(nullptr, &section);
    }
}

SceneDiffState CompareValues(const std::string_view* original, const std::string_view* current)
{
    if (!original)
        return SceneDiffState::Added;
    if (!current)
        return SceneDiffState::Removed;
    return *original == *current ? SceneDiffState::Unchanged : SceneDiffState::Modified;
}

// At least one of the two is not null.
SceneObjectDiff BuildObjectDiff(const SceneSection* original, const SceneSection* current)
{
    const SceneSection& known = original ? *original : *current;
    const ParsedProperties originalProperties = ParseProperties(original);
    const ParsedProperties currentProperties = ParseProperties(current);

    SceneObjectDiff object;
    object.StableKey = known.Key.ToStableKey();
    object.IsEntity = known.IsEntity;
    object.OriginalLabel = LabelOf(original, originalProperties);
    object.CurrentLabel = LabelOf(current, currentProperties);
    object.OriginalParent = original ? std::string(original->Parent) : std::string{};
    object.CurrentParent = current ? std::string(current->Parent) : std::string{};
    object.State = !original ? SceneDiffState::Added
                             : (!current ? SceneDiffState::Removed : SceneDiffState::Unchanged);

    const auto addProperty = [&object](std::string_view key, const std::string_view* originalValue,
                                       const std::string_view* currentValue)
    {
        const SceneDiffState state = CompareValues(originalValue, currentValue);
        object.Properties.push_back({std::string(key), std::string(originalValue ? *originalValue : std::string_view{}),
                                     std::string(currentValue ? *currentValue : std::string_view{}), state});
        if (state != SceneDiffState::Unchanged && object.State == SceneDiffState::Unchanged)
            object.State = SceneDiffState::Modified;
    };
    object.Properties.reserve(std::max(originalProperties.InOrder.size(), currentProperties.InOrder.size()));
    for (const ParsedProperty& property : originalProperties.InOrder)
        addProperty(property.Key, &property.Value, currentProperties.Find(property.Key));
    for (const ParsedProperty& property : currentProperties.InOrder)
        if (!originalProperties.Find(property.Key))
            addProperty(property.Key, nullptr, &property.Value);

    if (object.State == SceneDiffState::Unchanged &&
        (object.OriginalLabel != object.CurrentLabel || object.WasReparented()))
        object.State = SceneDiffState::Modified;
    return object;
}

// True when the two sections cannot differ, so their properties are not read. A section that the file repeats
// always goes through the full comparison.
bool HaveSameText(const SceneSection& original, const SceneSection& current)
{
    return original.RepeatedTexts.empty() && current.RepeatedTexts.empty() &&
           HaveSameLines(original.Text, current.Text);
}

// Adds the entity to the changes when the two sections differ. At least one of the two is not null.
void AddEntityChange(const SceneSection* original, const SceneSection* current, SceneChanges& changes)
{
    const SceneSection& known = original ? *original : *current;
    if (!known.IsEntity || (original && current && HaveSameText(*original, *current)))
        return;
    SceneObjectDiff object = BuildObjectDiff(original, current);
    if (object.State == SceneDiffState::Unchanged)
        return;
    if (object.State == SceneDiffState::Removed)
        changes.RemovedKeys.push_back(object.StableKey);
    std::string stableKey = object.StableKey;
    changes.Entities.emplace(std::move(stableKey), std::move(object));
}

// The index of `state` in SceneChangeCounts. Unchanged has none.
size_t CountIndex(SceneDiffState state)
{
    switch (state)
    {
        case SceneDiffState::Added: return 0;
        case SceneDiffState::Removed: return 2;
        case SceneDiffState::Modified:
        case SceneDiffState::Unchanged: break;
    }
    return 1;
}

// What holds the prefab member `sceneId`: "lamp.bulb" gives the instance "lamp". The file has no section for a member,
// so its id is the only link to the instance. Empty for an id that is no member.
std::string_view OwnerOfPrefabMember(std::string_view sceneId)
{
    const size_t dot = sceneId.rfind('.');
    return dot == std::string_view::npos ? std::string_view{} : sceneId.substr(0, dot);
}

// Counts each added and modified entity at every entity above it in the current file. Ends early at an abort.
void CountDescendants(const SceneSections& current, const std::atomic<bool>& abort, SceneChanges& changes)
{
    FastHashMap<std::string_view, std::string_view, StringHash> parentById;
    parentById.reserve(current.All().size());
    for (const SceneSection& section : current.All())
    {
        if (abort.load(std::memory_order_relaxed))
            return;
        if (section.IsEntity)
            parentById.try_emplace(section.Key.Identity, section.Parent);
    }

    // A file that names an entity below itself ends the walk.
    FastHashSet<std::string_view, StringHash> visited;
    for (const auto& [stableKey, object] : changes.Entities)
    {
        if (abort.load(std::memory_order_relaxed))
            return;
        if (object.State == SceneDiffState::Removed || !stableKey.starts_with(kEntityKeyPrefix))
            continue;
        visited.clear();
        std::string_view above = object.CurrentParent;
        while (!above.empty() && visited.insert(above).second)
        {
            ++changes.DescendantCounts.try_emplace(std::string(above)).first->second[CountIndex(object.State)];
            const auto parent = parentById.find(above);
            above = parent != parentById.end() ? parent->second : OwnerOfPrefabMember(above);
        }
    }
}
} // namespace

uint32_t SceneDiffStateColorArgb(SceneDiffState state)
{
    switch (state)
    {
        case SceneDiffState::Added: return 0xFF9DFF00u;
        case SceneDiffState::Removed: return 0xFFFF9500u;
        case SceneDiffState::Modified: return 0xFF549BFFu;
        case SceneDiffState::Unchanged: break;
    }
    return 0xFF888888u;
}

const char* SceneDiffStateLabel(SceneDiffState state)
{
    switch (state)
    {
        case SceneDiffState::Added: return "Added";
        case SceneDiffState::Removed: return "Removed";
        case SceneDiffState::Modified: return "Modified";
        case SceneDiffState::Unchanged: break;
    }
    return "Unchanged";
}

std::string EntityStableKey(std::string_view sceneId)
{
    return std::string(kEntityKeyPrefix).append(sceneId);
}

std::string_view SceneIdOfKey(std::string_view stableKey)
{
    if (stableKey.starts_with(kEntityKeyPrefix))
        stableKey.remove_prefix(kEntityKeyPrefix.size());
    return stableKey;
}

std::vector<SceneObjectDiff> BuildSceneDiff(std::string_view originalContent,
                                            std::string_view currentContent)
{
    const std::atomic<bool> kNeverAborted{false};
    const SceneSections original(originalContent, kNeverAborted);
    const SceneSections current(currentContent, kNeverAborted);
    std::vector<SceneObjectDiff> result;
    result.reserve(std::max(original.All().size(), current.All().size()));
    VisitSectionPairs(original, current, kNeverAborted,
                      [&result](const SceneSection* originalSection, const SceneSection* currentSection)
                      { result.push_back(BuildObjectDiff(originalSection, currentSection)); });
    return result;
}

SceneChanges FindSceneChanges(std::string_view originalContent, std::string_view currentContent,
                              const std::atomic<bool>& abort)
{
    SceneChanges changes;
    changes.HasBase = true;
    if (HaveSameLines(originalContent, currentContent))
        return changes;

    const SceneSections original(originalContent, abort);
    const SceneSections current(currentContent, abort);
    changes.ParsedSections = original.All().size() + current.All().size();
    VisitSectionPairs(original, current, abort,
                      [&changes](const SceneSection* originalSection, const SceneSection* currentSection)
                      { AddEntityChange(originalSection, currentSection, changes); });
    std::sort(changes.RemovedKeys.begin(), changes.RemovedKeys.end());
    if (changes.Entities.size() > changes.RemovedKeys.size())
        CountDescendants(current, abort, changes);
    return changes;
}

} // namespace GameEngine::Editor

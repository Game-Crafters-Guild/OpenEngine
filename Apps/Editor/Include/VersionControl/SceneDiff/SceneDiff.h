#pragma once

#include "Types/StringHash.h"
#include "Types/Types.h"

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

namespace GameEngine::Editor
{

enum class SceneDiffState
{
    Unchanged,
    Added,
    Removed,
    Modified,
};

// Runtime tint for a diff marker, in ARGB. Mirrors the --ui_color_vcs_*
// tokens in theme/tokens.css, which style the same markers wherever CSS can
// reach them; keep the two in step.
uint32_t SceneDiffStateColorArgb(SceneDiffState state);

// Human-readable state name used in marker tooltips.
const char* SceneDiffStateLabel(SceneDiffState state);

struct ScenePropertyDiff
{
    std::string Key; // "Component.field", in the letter case of the file
    std::string OriginalValue;
    std::string CurrentValue;
    SceneDiffState State = SceneDiffState::Unchanged;
};

struct SceneObjectDiff
{
    std::string StableKey;
    std::string OriginalLabel;
    std::string CurrentLabel;
    // Scene parenting is a section-header attribute, not a reflected component
    // field — Components::Parent is explicitly [DoNotSerialize] so SceneIO can
    // own the link. A reparent therefore reaches neither Properties nor the
    // label, and has to be compared separately.
    std::string OriginalParent;
    std::string CurrentParent;
    bool IsEntity = false;
    SceneDiffState State = SceneDiffState::Unchanged;
    std::vector<ScenePropertyDiff> Properties;

    // Empty on either side means "root"; moving to or from the root counts.
    bool WasReparented() const { return OriginalParent != CurrentParent; }
};

// The stable key of the entity with the scene id `sceneId` (its SceneEntityTag).
std::string EntityStableKey(std::string_view sceneId);
// The scene id in the stable key of an entity. The key of another object has no scene id, so it stays whole.
std::string_view SceneIdOfKey(std::string_view stableKey);

// How many entities changed, by state: added, modified, removed.
using SceneChangeCounts = std::array<uint32_t, 3>;

// What differs between a scene file and its base revision, as the editor panels read it for each row. An entity
// that it does not name is the same in both files.
struct SceneChanges
{
    template <typename Value>
    using ByString = FastHashMap<std::string, Value, StringHash, std::equal_to<>>;

    // The added, modified and removed entities, by stable key.
    ByString<SceneObjectDiff> Entities;
    // The stable keys of the removed entities, in ascending order.
    std::vector<std::string> RemovedKeys;
    // The added and modified entities below each entity of the current file, by the scene id of the upper one.
    ByString<SceneChangeCounts> DescendantCounts;
    // False when version control gave no base revision, so there is nothing to compare the file with.
    bool HasBase = false;
    // The sections that the comparison parsed. Zero for a file that holds the lines of its base.
    size_t ParsedSections = 0;
};

// Compares every object of the two scenes, the unchanged ones too. Parses the stable, human-readable scene schema and
// aligns sections and properties by identity rather than by line number. This keeps a reordered entity from turning
// the rest of a scene into a noisy text diff.
std::vector<SceneObjectDiff> BuildSceneDiff(std::string_view originalContent,
                                            std::string_view currentContent);

// The entities that differ between the two scenes. Two texts with the same lines are not parsed; a line end of CR LF
// equals LF, because version control can check a file out with other line ends than its base. `abort` ends the
// comparison at the next section; what it gives then is void.
SceneChanges FindSceneChanges(std::string_view originalContent, std::string_view currentContent,
                              const std::atomic<bool>& abort);

} // namespace GameEngine::Editor

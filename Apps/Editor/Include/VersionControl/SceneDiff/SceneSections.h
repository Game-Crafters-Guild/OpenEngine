#pragma once

#include "Types/Types.h"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace GameEngine::Editor
{

// What names one section of a scene text, whatever its place in the text.
struct SceneSectionKey
{
    std::string_view Type;     // "entity", "prefab", "resource", ...
    std::string_view Identity; // the id, else the path; empty for a section with neither
    // The place of a section with no identity among those of its type. Stable for the singleton sections that the
    // scene writer emits ([editor_camera], [hierarchy_ui]).
    uint32_t Ordinal = 0;

    bool operator==(const SceneSectionKey&) const = default;

    // "entity:lamp_3", or "editor_camera:0" for a section with no identity.
    std::string ToStableKey() const;
};

struct SceneSectionKeyHash
{
    using is_avalanching = void;
    uint64_t operator()(const SceneSectionKey& key) const noexcept;
};

// One "[type id=... path=... parent=...]" header with the lines below it. The views point into the scene text.
struct SceneSection
{
    SceneSectionKey Key;
    std::string_view Parent; // the scene id of the parent entity; empty at the root
    std::string_view Text;   // the header line and the lines up to the next header
    // The texts of later sections with the same key, whose lines add to this one.
    std::vector<std::string_view> RepeatedTexts;
    bool IsEntity = false; // an entity, a prefab instance or a subscene
};

// The sections of a scene text, found by key. The text must outlive it.
class SceneSections final
{
  public:
    // `abort` ends the parse at the next section, so an owner that waits for the job does not wait for the whole text.
    SceneSections(std::string_view content, const std::atomic<bool>& abort);

    // In the order of the text. The [scene] header is metadata, not a section.
    std::span<const SceneSection> All() const { return m_Sections; }
    // Null when the text has no such section.
    const SceneSection* Find(const SceneSectionKey& key) const;

  private:
    std::vector<SceneSection> m_Sections;
    FastHashMap<SceneSectionKey, size_t, SceneSectionKeyHash> m_IndexByKey;
};

// Takes the first line off `text` and returns it without its line end and the whitespace around it.
std::string_view TakeTrimmedLine(std::string_view& text);

// True when the two texts have the same lines, without the whitespace around each line: CR LF equals LF.
bool HaveSameLines(std::string_view first, std::string_view second);

} // namespace GameEngine::Editor

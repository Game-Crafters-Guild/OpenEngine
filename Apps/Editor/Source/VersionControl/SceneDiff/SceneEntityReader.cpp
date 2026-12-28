#include "VersionControl/SceneDiff/SceneEntityReader.h"

#include "FileSystem/FileIdentity.h"
#include "FileSystem/SharedFileRead.h"
#include "Types/StringHash.h"
#include "VersionControl/SceneDiff/SceneSections.h"

#include <algorithm>
#include <tuple>
#include <utility>

namespace GameEngine::Editor
{
namespace
{
constexpr std::string_view kEntitySectionType = "entity";

std::string ReadRanges(const SharedFileReader& file, const std::vector<SceneEntityIndex::Range>& ranges)
{
    std::string text;
    for (const SceneEntityIndex::Range& range : ranges)
    {
        const size_t start = text.size();
        text.resize(start + range.Size);
        const int64_t read = file.ReadAt(range.Offset, text.data() + start, range.Size);
        text.resize(start + static_cast<size_t>(std::max<int64_t>(read, 0)));
    }
    return text;
}

std::optional<SceneObjectDiff> FindObject(std::string_view text, std::string_view sceneId)
{
    const std::string stableKey = EntityStableKey(sceneId);
    for (SceneObjectDiff& object : BuildSceneDiff(text, text))
        if (object.StableKey == stableKey)
            return std::move(object);
    return std::nullopt;
}
} // namespace

SceneEntityIndex::SceneEntityIndex(std::string_view content, const std::atomic<bool>& abort)
{
    const SceneSections sections(content, abort);
    m_Entries.reserve(sections.All().size());
    for (const SceneSection& section : sections.All())
    {
        if (section.Key.Type != kEntitySectionType)
            continue;
        const uint64_t idHash = StringHash{}(section.Key.Identity);
        const auto add = [this, idHash, content](std::string_view text)
        { m_Entries.push_back({idHash, {static_cast<uint64_t>(text.data() - content.data()), text.size()}}); };
        add(section.Text);
        for (const std::string_view text : section.RepeatedTexts)
            add(text);
    }
    std::sort(m_Entries.begin(), m_Entries.end(), [](const Entry& a, const Entry& b)
              { return std::tie(a.IdHash, a.Where.Offset) < std::tie(b.IdHash, b.Where.Offset); });
}

std::vector<SceneEntityIndex::Range> SceneEntityIndex::Find(std::string_view sceneId) const
{
    const uint64_t idHash = StringHash{}(sceneId);
    std::vector<Range> ranges;
    for (auto entry = std::lower_bound(m_Entries.begin(), m_Entries.end(), idHash,
                                       [](const Entry& candidate, uint64_t wanted) { return candidate.IdHash < wanted; });
         entry != m_Entries.end() && entry->IdHash == idHash; ++entry)
        ranges.push_back(entry->Where);
    return ranges;
}

SceneEntityReadResult ReadUnchangedSceneEntities(const SceneEntityReadInputs& inputs, const std::atomic<bool>& abort)
{
    SceneEntityReadResult result;
    result.Index = inputs.Index;
    const SharedFileReader file(inputs.FilePath);
    // The facts come from the open handle, so they are those of the bytes that the reads below get.
    const std::optional<FileSystem::FileFacts> facts = file.IsOpen() ? file.Facts() : std::nullopt;
    result.FileMoved = !facts || *facts != inputs.Facts;
    if (result.FileMoved)
        return result;

    if (!result.Index)
    {
        const std::string content = ReadRanges(file, {{0, static_cast<uint64_t>(std::max<int64_t>(file.Size(), 0))}});
        result.Index = std::make_shared<const SceneEntityIndex>(content, abort);
    }
    result.Entities.reserve(inputs.SceneIds.size());
    for (const std::string& sceneId : inputs.SceneIds)
        result.Entities.push_back({sceneId, FindObject(ReadRanges(file, result.Index->Find(sceneId)), sceneId)});
    return result;
}

} // namespace GameEngine::Editor

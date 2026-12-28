#include "UndoRedo/History/HistoryReplayScope.h"

#include "AssetCore/PathNormalization.h"
#include "Types/PathUtils.h"

#include <algorithm>
#include <cstddef>
#include <iterator>
#include <utility>

namespace GameEngine::Editor
{
namespace
{
// Here and not in the header, so that the editor and a package share one.
thread_local HistoryReplayScope* s_Innermost = nullptr;

AssetFileContent ContentOf(const std::optional<std::string_view>& text)
{
    return text ? AssetFileContentOf(*text) : kMissingAssetFile;
}

// The name of `file` with the last `folders` folders of its path.
std::filesystem::path NameWithFolders(std::filesystem::path file, std::ptrdiff_t folders)
{
    std::filesystem::path name = file.filename();
    for (; folders > 0; --folders)
    {
        file = file.parent_path();
        name = file.filename() / name;
    }
    return name;
}

// True when `changes` has another file with that name.
bool IsNameOfAnotherFile(const std::filesystem::path& file, std::ptrdiff_t folders,
                         const std::vector<ChangedSinceStep>& changes)
{
    const auto nameOf = [folders](const std::filesystem::path& path)
    { return AssetPaths::NormalizeForRegistryMap(NameWithFolders(path, folders)); };
    const std::filesystem::path key = AssetPaths::NormalizePathForMap(file);
    const std::filesystem::path name = nameOf(file);
    return std::ranges::any_of(changes,
                               [&](const ChangedSinceStep& change)
                               {
                                   return nameOf(change.File) == name &&
                                          AssetPaths::NormalizePathForMap(change.File) != key;
                               });
}
} // namespace

bool ChangedSinceStep::operator==(const ChangedSinceStep& other) const
{
    return Content == other.Content &&
           AssetPaths::NormalizePathForMap(File) == AssetPaths::NormalizePathForMap(other.File);
}

HistoryReplayScope::HistoryReplayScope(ReplayConsent consent)
    : m_Outer(std::exchange(s_Innermost, this)), m_Consent(std::move(consent))
{
}

HistoryReplayScope::~HistoryReplayScope()
{
    s_Innermost = m_Outer;
}

bool HistoryReplayScope::IsActive()
{
    return s_Innermost != nullptr;
}

TextReplayAnswer HistoryReplayScope::Ask(const TextReplay& replay)
{
    // A replay comes to a step for the second time only to take it back.
    if (s_Innermost && std::erase(s_Innermost->m_StepsWithoutWrite, replay.Step) > 0)
        return TextReplayAnswer::Nothing;

    ChangedSinceStep change{.File = replay.File, .Content = ContentOf(replay.Current)};
    // A step can have changed the line ends only, or a thing beside the text, such as a selection. So Expected comes first.
    const bool isExpected = replay.Current == replay.Expected || change.Content == ContentOf(replay.Expected);
    if (replay.Current != replay.Expected &&
        (replay.Current == replay.Shown || (!isExpected && change.Content == AssetFileContentOf(replay.Shown))))
    {
        if (s_Innermost)
            s_Innermost->m_StepsWithoutWrite.push_back(replay.Step);
        return TextReplayAnswer::Nothing;
    }
    return isExpected || MayTakeAway(std::move(change)) ? TextReplayAnswer::Write : TextReplayAnswer::Refuse;
}

bool HistoryReplayScope::MayTakeAway(ChangedSinceStep change)
{
    if (!s_Innermost)
        return false;
    const ReplayConsent& consent = s_Innermost->m_Consent;
    if (consent.TakesEachChange || std::ranges::find(consent.Changes, change) != consent.Changes.end())
        return true;
    s_Innermost->m_StoppingChanges.push_back(std::move(change));
    return false;
}

std::vector<ChangedSinceStep> HistoryReplayScope::GetStoppingChanges() const
{
    std::vector<ChangedSinceStep> stopping = m_StoppingChanges;
    for (ChangedSinceStep& change : stopping)
    {
        const std::ptrdiff_t depth = std::distance(change.File.begin(), change.File.end());
        std::ptrdiff_t folders = 0;
        while (folders < depth && (IsNameOfAnotherFile(change.File, folders, m_StoppingChanges) ||
                                   IsNameOfAnotherFile(change.File, folders, m_Consent.Changes)))
            ++folders;
        change.Name = PathToNativeUtf8(NameWithFolders(change.File, folders));
    }
    return stopping;
}

void HistoryReplayScope::ExplainRefusal(std::string reason)
{
    if (s_Innermost && s_Innermost->m_Reason.empty())
        s_Innermost->m_Reason = std::move(reason);
}
} // namespace GameEngine::Editor

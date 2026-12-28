#include "FileWatcher/ChangeRecords.h"

#include <utility>

namespace GameEngine
{

std::vector<FileChangeEvent> EventsOfRecords(std::span<const ChangeRecord> records,
                                             FunctionRef<bool(const std::filesystem::path&)> isWatched)
{
    std::vector<FileChangeEvent> events;
    events.reserve(records.size());
    const auto now = std::filesystem::file_time_type::clock::now();
    std::filesystem::path waitingOldName;
    const auto reportWaitingAsGone = [&]
    {
        if (!waitingOldName.empty())
            events.push_back({std::exchange(waitingOldName, {}), {}, FileChangeType::Deleted, now});
    };
    for (const ChangeRecord& record : records)
    {
        const bool isWatchedPath = isWatched(record.Path);
        if (!isWatchedPath || record.Action != ChangeRecordAction::RenamedNewName)
            reportWaitingAsGone();
        if (!isWatchedPath)
            continue;
        switch (record.Action)
        {
        case ChangeRecordAction::Added:
            events.push_back({record.Path, {}, FileChangeType::Created, now});
            break;
        case ChangeRecordAction::Removed:
            events.push_back({record.Path, {}, FileChangeType::Deleted, now});
            break;
        case ChangeRecordAction::Modified:
            events.push_back({record.Path, {}, FileChangeType::Modified, now});
            break;
        case ChangeRecordAction::RenamedOldName:
            waitingOldName = record.Path;
            break;
        case ChangeRecordAction::RenamedNewName:
            events.push_back({record.Path, std::exchange(waitingOldName, {}), FileChangeType::Renamed, now});
            break;
        }
    }
    reportWaitingAsGone();
    return events;
}

} // namespace GameEngine

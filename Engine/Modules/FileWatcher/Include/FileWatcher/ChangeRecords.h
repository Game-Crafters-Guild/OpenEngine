#pragma once

#include "FileWatcher/FileWatcher.h"
#include "Types/FunctionRef.h"
#include "Types/Types.h"

#include <filesystem>
#include <span>
#include <vector>

namespace GameEngine
{

/**
 * @brief What a record of ReadDirectoryChangesW says. A rename has two records: the old name, then the new one.
 */
enum class ChangeRecordAction : uint8
{
    Added,
    Removed,
    Modified,
    RenamedOldName,
    RenamedNewName
};

/**
 * @brief A record of ReadDirectoryChangesW without Windows types, so its handling is tested on every platform.
 */
struct ChangeRecord
{
    ChangeRecordAction Action;
    std::filesystem::path Path;
};

/**
 * @brief The events of the records that one request brought, in their order.
 *
 * A path that is not watched has no event. The old and the new name of a rename are paired only when both are watched
 * and their records follow each other. Every other old name is a Deleted, and every other new name is a Renamed with
 * no old path. FileWatcher finds the pairs among those by the identity of the file.
 */
std::vector<FileChangeEvent> EventsOfRecords(std::span<const ChangeRecord> records,
                                             FunctionRef<bool(const std::filesystem::path&)> isWatched);

} // namespace GameEngine

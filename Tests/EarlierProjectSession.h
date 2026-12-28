#pragma once

#include <gtest/gtest.h>

#include <filesystem>
#include <fstream>
#include <system_error>

namespace GameEngine::TestUtils
{

/// Leaves the asset database file `database` of a project as an earlier session does. The registry opens the cache of
/// a project only when that file is there, and without the cache it keeps the row of each deleted file. Call this
/// before the project opens, so that the test runs as in the editor. A file that is there stays as it is.
inline void LeaveDatabaseOfEarlierSession(const std::filesystem::path& database)
{
    std::error_code error;
    std::filesystem::create_directories(database.parent_path(), error);
    if (!std::filesystem::exists(database, error))
        EXPECT_TRUE(std::ofstream(database).is_open()) << database;
}

} // namespace GameEngine::TestUtils

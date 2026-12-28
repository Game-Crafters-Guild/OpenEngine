#pragma once

// Writes a file in a watched folder and reports whether a NativeScriptManager took the write as a change of a
// module source, for the tests of the manager's watcher.

#include "NativeScripting/NativeScriptManager.h"
#include "Types/PathUtils.h"

#include "../WatchedFileEvents.h"

#include <gtest/gtest.h>

#include <chrono>
#include <filesystem>
#include <fstream>
#include <system_error>
#include <thread>

namespace GameEngine::NativeScripting::Testing
{

// How long a test waits for the watcher to report a write.
inline constexpr std::chrono::seconds kWatchEventTimeout{10};

// Writes `file` under `watchedFolder` and returns whether `manager` took the write as a change of
// a module source. The witness runs after the manager's subscriptions (priority 0), so once it saw
// the write the manager has seen it too: false means the manager dropped it.
inline bool ManagerTakesTheWrite(const NativeScriptManager& manager, const std::filesystem::path& watchedFolder,
                                 const std::filesystem::path& file)
{
    // The witness subscribes before the arming, so the folder keeps its watcher until the write.
    ::TestUtils::FileEventWitness witness(watchedFolder, file.lexically_normal(), /*priority=*/-1);
    if (!::TestUtils::WaitUntilWatchingIsArmed(watchedFolder))
    {
        ADD_FAILURE() << "no watcher delivers events under " << PathToUtf8(watchedFolder);
        return false;
    }
    std::error_code ec;
    std::filesystem::create_directories(file.parent_path(), ec);
    std::ofstream(file, std::ios::binary | std::ios::trunc) << "// an edit\n";
    const auto deadline = std::chrono::steady_clock::now() + kWatchEventTimeout;
    while (witness.Count() == 0 && std::chrono::steady_clock::now() < deadline)
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    EXPECT_GT(witness.Count(), 0) << "the watcher never reported " << PathToUtf8(file);
    return manager.AreShippedModuleBuildsPending();
}

} // namespace GameEngine::NativeScripting::Testing

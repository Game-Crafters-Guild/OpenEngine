#pragma once

#include "FileSystem/FileSystem.h"
#include "Types/PathUtils.h"

#include <atomic>
#include <cstdio>
#include <filesystem>
#include <functional>
#include <string>
#include <system_error>
#include <thread>
#include <utility>

namespace GameEngine::TestUtils
{

/// Makes the file `path` with `text`. False when an item has that name.
inline bool MakeNewFile(const std::filesystem::path& path, const std::string& text)
{
    std::FILE* const file = std::fopen(path.string().c_str(), "wbx");
    if (!file)
        return false;
    std::fputs(text.c_str(), file);
    return std::fclose(file) == 0;
}

/// Another program that acts while a copy is on its way. A thread of its own runs `act` one time, when a copy has its
/// first temporary file in `folder`, at any depth, and gives it the path of that file. `act` says whether it came in
/// time. A copy of some ten megabytes is long enough for that on most disks, but not each time: try again.
class ActDuringCopy
{
  public:
    static constexpr int kMostTries = 10;

    using Act = std::function<bool(const std::filesystem::path& temporary)>;

    ActDuringCopy(std::filesystem::path folder, Act act)
        : m_Thread([this, folder = std::move(folder), act = std::move(act)] { Watch(folder, act); })
    {
    }
    ~ActDuringCopy() { End(); }
    ActDuringCopy(const ActDuringCopy&) = delete;
    ActDuringCopy& operator=(const ActDuringCopy&) = delete;

    /// Call it after the copy. True when `act` came in time.
    bool End()
    {
        m_IsOver = true;
        if (m_Thread.joinable())
            m_Thread.join();
        return m_IsDone;
    }

  private:
    void Watch(const std::filesystem::path& folder, const Act& act)
    {
        while (!m_IsOver)
        {
            const std::filesystem::path temporary = TemporaryFileIn(folder);
            if (temporary.empty())
                continue;
            m_IsDone = act(temporary);
            return;
        }
    }

    // Empty when there is none, also when the folder is not there yet.
    static std::filesystem::path TemporaryFileIn(const std::filesystem::path& folder)
    {
        std::error_code error;
        for (std::filesystem::recursive_directory_iterator entry(folder, error), end; !error && entry != end;
             entry.increment(error))
            if (FileSystem::IsTemporarySiblingName(PathToUtf8(entry->path().filename())))
                return entry->path();
        return {};
    }

    std::atomic<bool> m_IsOver = false;
    std::atomic<bool> m_IsDone = false;
    std::thread m_Thread; // the last member: it uses the others
};

} // namespace GameEngine::TestUtils

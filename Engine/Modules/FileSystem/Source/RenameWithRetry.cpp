#include "FileSystem/RenameWithRetry.h"
#include "FileSystem/NoFileIoScope.h"
#include "PublishFileInternal.h"

#include <cassert>
#include <chrono>
#include <thread>

namespace GameEngine::FileSystem
{
bool CanClearByWaiting(const std::error_code& refusal)
{
    return refusal == std::errc::permission_denied || refusal == std::errc::device_or_resource_busy;
}

void WaitForAHeldFile()
{
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
}

bool AttemptRename(FunctionRef<std::error_code()> rename, const std::function<bool()>& shouldCancel,
                   std::error_code& error)
{
    for (int attempt = 0; attempt < kAttemptsOnAHeldFile; ++attempt)
    {
        if (shouldCancel && shouldCancel())
            return false;
        if (attempt > 0)
            WaitForAHeldFile();
        error = rename();
        if (!error)
            return true;
        if (!CanClearByWaiting(error))
            return false;
    }
    return false;
}

bool RenameWithRetry(const std::filesystem::path& from, const std::filesystem::path& to,
                     const std::function<bool()>& shouldCancel, std::error_code& error)
{
    assert(!NoFileIoScope::IsOn() && "RenameWithRetry renames a file inside a NoFileIoScope mark");
    return AttemptRename(
        [&from, &to]
        {
            std::error_code attempt;
            std::filesystem::rename(from, to, attempt);
            return attempt;
        },
        shouldCancel, error);
}
} // namespace GameEngine::FileSystem

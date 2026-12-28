#pragma once

#include "Types/FunctionRef.h"

#include <filesystem>
#include <functional>
#include <string>
#include <system_error>

namespace GameEngine::FileSystem
{

/// How often a rename over a file is tried while another program holds the file. A read with HeldFileWait::AsARename
/// waits as long.
inline constexpr int kAttemptsOnAHeldFile = 5;
/// The time between two of these attempts: 200 ms.
void WaitForAHeldFile();

/// True when a refused rename can go through later, because another program holds one of its files. A missing source and
/// a move across volumes cannot clear by waiting.
bool CanClearByWaiting(const std::error_code& refusal);

/// RenameWithRetry for a rename that `rename` does: calls it until it gives no error or an error that waiting cannot
/// clear, with the attempts and the delay of RenameWithRetry.
bool AttemptRename(FunctionRef<std::error_code()> rename, const std::function<bool()>& shouldCancel,
                   std::error_code& error);

#ifdef _WIN32
/// PublishFile for a file that the caller holds: `handle` is an open handle (a HANDLE) with DELETE access on `temp`, and
/// the system has every byte. The caller closes the handle.
bool PublishOpenFile(const std::filesystem::path& temp, void* handle, const std::filesystem::path& target,
                     std::string* reason);
#endif

} // namespace GameEngine::FileSystem

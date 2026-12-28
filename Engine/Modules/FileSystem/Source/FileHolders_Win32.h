#pragma once

#include <chrono>
#include <filesystem>
#include <string>

namespace GameEngine::FileSystem
{

/// How long a refused save waits for the names. Windows answers within some 100 ms, but beside large builds it needs
/// seconds, and the user waits for the message.
inline constexpr std::chrono::milliseconds kMostHolderWait{1000};

/// The programs that have `file` open, for the user: "the file is open in 'mspaint.exe' (process 4120)". This program
/// is named too when it has the file open. Empty when nobody has it open, when Windows does not say so within `limit`,
/// while an earlier question still runs, or when the memory ends. Call it once, after a rename has failed for good.
std::string DescribeFileHolders(const std::filesystem::path& file, std::chrono::milliseconds limit);

} // namespace GameEngine::FileSystem

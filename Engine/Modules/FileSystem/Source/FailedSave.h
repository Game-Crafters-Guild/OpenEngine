#pragma once

#include <filesystem>
#include <string>

#ifdef __EMSCRIPTEN__
#include <sys/stat.h>
#endif

namespace GameEngine::FileSystem
{

/// The reason of a save of `target` that failed because of `cause`: the cause, and what the file holds now.
std::string FailedSaveReason(std::string cause, const std::filesystem::path& target);

/// FailedSaveReason of a save that changed nothing: the old file is whole, or there was none.
std::string KeptFileReason(std::string cause, const std::filesystem::path& target);

#ifdef __EMSCRIPTEN__
/// Moves the newest contents of `target` back to its name, when a failed PublishFile of this page left them in its
/// temporary file. The move needs no free space.
void PutBackLostFile(const std::filesystem::path& target);

/// PutBackLostFile for each lost file directly in `folder`, whose list does not have the name. The result is a file that
/// stays lost, or empty.
std::filesystem::path PutBackLostFilesIn(const std::filesystem::path& folder);

/// The descriptor of `path`, open for reading after PutBackLostFile, or -1. No save of this page moves a file between
/// the two. Opens run together; one can wait while a save moves its file.
int OpenWholeFile(const std::filesystem::path& path);

/// ::stat of `path` into `status`, in the same way as OpenWholeFile.
int StatWholeFile(const std::filesystem::path& path, struct stat& status);
#endif

} // namespace GameEngine::FileSystem

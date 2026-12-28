#pragma once

#include <filesystem>
#include <optional>
#include <string>

namespace GameEngine::FileSystem
{

/// Copies the bytes of the file `from` into the new file `to`. Both paths are in the form of SystemPathOf. False, with
/// the cause in `reason`, when the copy is not whole; a part of it can then be at `to`.
bool CopyBytes(const std::filesystem::path& from, const std::filesystem::path& to, std::string& reason);

/// Makes the whole file `temp` the new file `target`. False when `target` has an entry, which stays as it is, and on
/// any other failure, with one line in the Log and the cause in `reason`; `temp` is removed then, if the system lets
/// it.
bool PublishNewFile(const std::filesystem::path& temp, const std::filesystem::path& target, std::string& reason);

/// The cause of a PublishNewFile whose `target` has an entry.
std::string NameTakenCause(const std::filesystem::path& target);

/// Makes `to`, which must be free, a link with the target of the link `from`. Both paths are in the form of
/// ExtendedLengthPath. False, with the cause in `reason`, when the system makes no link.
bool CopyLink(const std::filesystem::path& from, const std::filesystem::path& to, std::string& reason);

/// The first link in `folder`, at any depth, that leads back to a folder that holds it: a copy that follows links has
/// no end there.
std::optional<std::filesystem::path> FindLinkCircle(const std::filesystem::path& folder);

} // namespace GameEngine::FileSystem

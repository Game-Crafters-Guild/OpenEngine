#pragma once

namespace GameEngine::Platform
{

/// The file that is in a folder while a project is copied into it: a copy writes it first and removes it last. A
/// folder that has it, with its whole text, is an unfinished copy, for example one that a closed page stopped.
/// FileSystem::CopyTreeMarked writes it, and FileSystem::ReadCopyMarker reads it.
inline constexpr const char* kUnfinishedCopyMarker = ".unfinished-copy";

/// The whole text of that file. A copy begins only after the file has it, so an empty or a cut file marks nothing. Do
/// not change this text: a marker with another text marks nothing.
inline constexpr const char* kUnfinishedCopyText =
    "The copy of a project into this folder did not finish, so files can be missing. Delete the folder, then copy the "
    "project again.\n";

} // namespace GameEngine::Platform

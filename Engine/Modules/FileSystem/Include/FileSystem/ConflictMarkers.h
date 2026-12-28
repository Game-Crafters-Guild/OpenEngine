#pragma once

#include <cstddef>
#include <optional>
#include <string>
#include <string_view>

namespace GameEngine
{

/// True when `line` starts with a marker that version control writes around the sides of a merge conflict.
bool IsConflictMarker(std::string_view line);

/// The number of the first line of `text` that is a merge marker, counted from 1. 0 when there is none.
std::size_t FirstConflictMarkerLine(std::string_view text);

/// `text` with the first side of each merge conflict and without the markers: the file as it was here before the merge,
/// with the changes that did not conflict. nullopt when a conflict in it has no end.
std::optional<std::string> FirstSideOfConflicts(std::string_view text);

} // namespace GameEngine

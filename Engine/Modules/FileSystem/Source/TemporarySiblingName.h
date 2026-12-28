#pragma once

#include <cstdint>
#include <optional>
#include <string_view>

namespace GameEngine::FileSystem
{

/// What the name of a temporary sibling (MakeTemporarySiblingPath) says.
struct TemporarySiblingName
{
    std::string_view Target;   // the file name of the target, a view into the name that was read
    std::uint32_t Process = 0; // the process that writes the file
};

/// Reads the file name `fileName`; empty when it has not the whole form that MakeTemporarySiblingPath gives. A sweep
/// deletes by this answer, so a name that has the mark of the engine and anything else beside its numbers is not one.
std::optional<TemporarySiblingName> ReadTemporarySiblingName(std::string_view fileName);

} // namespace GameEngine::FileSystem

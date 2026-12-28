#pragma once

#include <mach-o/loader.h>

#include <cstddef>
#include <cstdint>

namespace GameEngine
{
namespace NativeScripting
{

// Calls `visit` with each load command of a 64-bit Mach-O header, until it returns false. `commands` holds the header's
// `count` commands, `size` bytes of them. A command that does not fit in the bytes ends the walk.
template <class Visitor>
void ForEachLoadCommand(const unsigned char* commands, std::uint32_t count, std::size_t size, Visitor&& visit)
{
    std::size_t offset = 0;
    for (std::uint32_t i = 0; i < count && size - offset >= sizeof(load_command); ++i)
    {
        const auto& command = *reinterpret_cast<const load_command*>(commands + offset);
        if (command.cmdsize < sizeof(load_command) || command.cmdsize > size - offset || !visit(command))
            return;
        offset += command.cmdsize;
    }
}

} // namespace NativeScripting
} // namespace GameEngine

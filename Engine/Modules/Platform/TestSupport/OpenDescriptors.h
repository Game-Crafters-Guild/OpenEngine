#pragma once

#ifndef _WIN32
#include <filesystem>
#include <system_error>

namespace GameEngine::Testing
{

// The open file descriptors of this process, one entry each in /dev/fd (the listing's own included).
// A test compares two counts, so a descriptor that a call leaves open shows as a difference.
inline int OpenDescriptorCount()
{
    int count = 0;
    std::error_code error;
    for (std::filesystem::directory_iterator entry("/dev/fd", error); !error && entry != std::filesystem::directory_iterator();
         entry.increment(error))
        ++count;
    return count;
}

} // namespace GameEngine::Testing
#endif

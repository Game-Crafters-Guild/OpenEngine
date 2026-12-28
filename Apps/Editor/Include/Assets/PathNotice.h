#pragma once

#include <cstddef>
#include <cstdint>
#include <format>
#include <string>
#include <string_view>
#include <utility>

namespace GameEngine::Editor
{

/// What a text of a PathNotice says about its path. The last one is the most important.
enum class NoticeWeight : std::uint8_t
{
    Unchanged,
    WithoutCopy, // it can be deleted without an undo
    Changed,     // the path is not as it was before
};

/// One notice about several paths: the first text of the most important weight, and how many the Log names.
struct PathNotice
{
    void Add(std::string text, NoticeWeight weight = NoticeWeight::Unchanged)
    {
        if (++Count > 1 && weight <= Weight)
            return;
        Shown = std::move(text);
        Weight = weight;
    }
    /// `what` says what the paths have in common, as in "were not deleted".
    std::string Text(std::string_view what) const
    {
        if (Count == 1)
            return Shown;
        return std::format("{} The Log names {} paths that {}.", Shown,
                           Count == 2 ? "both" : std::format("all {}", Count), what);
    }

    std::string Shown;
    std::size_t Count = 0;
    NoticeWeight Weight = NoticeWeight::Unchanged;
};

} // namespace GameEngine::Editor

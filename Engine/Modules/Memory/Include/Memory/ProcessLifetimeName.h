#pragma once

#include <string_view>

namespace GameEngine::Memory
{

/// A null-terminated copy of `name` that stays valid for the life of the process; equal names give one copy.
/// For a name that outlives its owner, such as a CPU profiler scope. The first call for a name allocates: call
/// it when the owner is installed, not each frame. Thread safe.
const char* ProcessLifetimeName(std::string_view name);

/// A text of any length as one pointer, for a component: a copy of the component's bytes has the whole text, in another
/// world too. The bytes mean nothing in another process, so no file and no clipboard text holds them.
class ProcessLifetimeText
{
public:
    ProcessLifetimeText() = default;
    explicit ProcessLifetimeText(std::string_view text)
        : m_Text(text.empty() ? nullptr : ProcessLifetimeName(text))
    {
    }

    [[nodiscard]] std::string_view View() const { return m_Text ? std::string_view(m_Text) : std::string_view(); }

private:
    const char* m_Text = nullptr; // from ProcessLifetimeName; null for no text
};

} // namespace GameEngine::Memory

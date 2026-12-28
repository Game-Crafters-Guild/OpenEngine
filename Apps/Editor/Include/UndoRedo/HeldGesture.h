#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <utility>

namespace GameEngine::Editor
{
class UndoRedoService;

/// Whether the user holds a gesture in the hand, as a pressed mouse button, or its tool only stays open.
enum class GestureHold : uint8_t
{
    Hand,
    OpenTool,
};

/// The open gesture of a tool that records its undo step when the gesture ends, such as a held brush stroke
/// (UndoRedoService::OpenHeldGesture). Undo, Redo, Checkout, DetachHistory and a save of the scene end the open gesture
/// first, so its step is in the history before the history moves or is marked as saved. The handle and the service can
/// be destroyed in either order.
class HeldGesture
{
public:
    HeldGesture() = default;
    HeldGesture(const HeldGesture&) = delete;
    HeldGesture& operator=(const HeldGesture&) = delete;
    HeldGesture(HeldGesture&& other) noexcept = default;
    HeldGesture& operator=(HeldGesture&& other) noexcept
    {
        if (this != &other)
        {
            Close();
            m_State = std::move(other.m_State);
        }
        return *this;
    }
    ~HeldGesture() { Close(); }

    /// Closes the gesture and does not call its end function: the tool recorded its step itself.
    void Close()
    {
        if (m_State)
            m_State->Open = false;
        m_State.reset();
    }

private:
    friend class UndoRedoService;
    struct State
    {
        std::function<void()> End;
        GestureHold Hold = GestureHold::Hand;
        bool Open = true;
    };
    explicit HeldGesture(std::shared_ptr<State> state) : m_State(std::move(state)) {}

    std::shared_ptr<State> m_State;
};

} // namespace GameEngine::Editor

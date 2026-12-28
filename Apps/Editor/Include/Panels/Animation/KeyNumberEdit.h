#pragma once

#include "Panels/Animation/KeyDrag.h"

#include <optional>

namespace GameEngine::Editor
{
/// One edit of the time or of one value of a key by numbers, from the first number to the last. It is a drag of one key, so a
/// half-typed number leaves nothing behind.
class KeyNumberEdit
{
public:
    enum class Number
    {
        Time,
        Value
    };

    /// The edit of the key of `channel` at `keyTime`. Nullopt when `clip` has no such key.
    static std::optional<KeyNumberEdit> Find(const Animation::AnimationClip& clip, Number number, int channel,
                                             uint32 component, float keyTime);

    Number GetNumber() const { return m_Number; }
    int GetChannel() const { return m_Key.Channel; }
    /// The number at the start of the edit.
    float GetStart() const { return m_Start; }
    std::optional<float> GetStartDuration() const { return m_Drag.GetStartDuration(); }
    /// Gives the key `number`. Returns the time of the key.
    float Apply(Animation::AnimationClip& clip, float number);
    /// Gives the key and the clip what they had at the start. Returns the time of the key.
    float Restore(Animation::AnimationClip& clip);

private:
    KeyNumberEdit() = default;

    Number m_Number = Number::Time;
    DraggedKey m_Key; // with its time at the start
    uint32 m_Component = 0u;
    float m_Start = 0.0f;
    KeyDrag m_Drag;
};
} // namespace GameEngine::Editor

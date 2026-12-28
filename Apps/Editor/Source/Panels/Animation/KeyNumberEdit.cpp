#include "Panels/Animation/KeyNumberEdit.h"

#include <algorithm>

namespace GameEngine::Editor
{
using namespace Animation;

std::optional<KeyNumberEdit> KeyNumberEdit::Find(const AnimationClip& clip, Number number, int channel, uint32 component,
                                                 float keyTime)
{
    const std::optional<DraggedKey> key = FindKeyToDrag(clip, channel, keyTime);
    if (!key)
        return std::nullopt;

    const AnimChannel& shown = clip.GetChannels()[static_cast<std::size_t>(channel)];
    KeyNumberEdit edit;
    edit.m_Number = number;
    edit.m_Key = *key;
    edit.m_Component = component;
    edit.m_Start = number == Number::Time ? key->Time : GetKeyComponentValue(shown.keys[key->Index], shown.path, component);
    return edit;
}

float KeyNumberEdit::Apply(AnimationClip& clip, float number)
{
    DraggedKey key = m_Key;
    if (m_Number == Number::Time)
        key.Time = std::max(0.0f, number);
    else
        key.Value = number;
    m_Drag.Apply(clip, m_Component, {&key, 1u});
    return key.Time;
}

float KeyNumberEdit::Restore(AnimationClip& clip)
{
    m_Drag.Restore(clip);
    return m_Key.Time;
}
} // namespace GameEngine::Editor

#pragma once

#include "Assets/AnimationClip.h"
#include "Types/Types.h"

#include <cstddef>
#include <optional>
#include <span>
#include <vector>

namespace GameEngine::Editor
{
/// A key that a drag moves, and where it goes.
struct DraggedKey
{
    int Channel = -1;
    std::size_t Index = 0u; // in the channel when the drag began
    float Time = 0.0f;
    std::optional<float> Value; // of the component that the drag edits; nullopt keeps it
};

/// The key of `channel` that a selection names by its time, with that time. Of two keys at one time it is the first one that
/// `taken` does not hold, so a selection of both names both. Nullopt when `clip` has no such key.
std::optional<DraggedKey> FindKeyToDrag(const Animation::AnimationClip& clip, int channel, float keyTime,
                                        std::span<const DraggedKey> taken = {});

/// One drag of keys, from the press to the release. A key is named once, by its place at the press, and each move starts from
/// the keys as they were then. So keys that meet, pass each other or come back during the drag stay the same keys.
class KeyDrag
{
public:
    /// Gives `keys` their new times and values; the other keys of their channels are as at the press. When two keys meet, a
    /// key of the drag stands before one that is not in it, so a search by its time finds it again.
    void Apply(Animation::AnimationClip& clip, uint32 component, std::span<const DraggedKey> keys);
    /// Gives the clip what it had at the press.
    void Restore(Animation::AnimationClip& clip) const;
    /// The duration of the clip at the press; nullopt while no key has moved.
    std::optional<float> GetStartDuration() const
    {
        return m_Start.empty() ? std::nullopt : std::optional<float>(m_StartDuration);
    }

private:
    struct StartChannel
    {
        int Channel = -1;
        std::vector<Animation::AnimKeyframe> Keys;
        std::vector<const DraggedKey*> Moves; // where each key goes, null for one that stays; only inside Apply
    };
    StartChannel* FindOrTakeStart(const Animation::AnimationClip& clip, int channel);

    std::vector<StartChannel> m_Start; // the channels that the drag changed, as they were before
    float m_StartDuration = 0.0f;
};
} // namespace GameEngine::Editor

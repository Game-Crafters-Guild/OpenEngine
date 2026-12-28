#include "Panels/Animation/KeyDrag.h"

#include "Panels/Animation/KeyTimeMatch.h"

#include <algorithm>
#include <cmath>
#include <iterator>
#include <utility>

namespace GameEngine::Editor
{
using namespace Animation;

std::optional<DraggedKey> FindKeyToDrag(const AnimationClip& clip, int channel, float keyTime,
                                        std::span<const DraggedKey> taken)
{
    const std::vector<AnimChannel>& channels = clip.GetChannels();
    if (channel < 0 || static_cast<std::size_t>(channel) >= channels.size())
        return std::nullopt;
    const std::vector<AnimKeyframe>& keys = channels[static_cast<std::size_t>(channel)].keys;
    auto key = std::ranges::min_element(keys, {}, [keyTime](const AnimKeyframe& k) { return std::abs(k.time - keyTime); });
    if (key == keys.end() || !KeyTimesMatch(key->time, keyTime))
        return std::nullopt;
    const auto isTaken = [&](auto candidate)
    {
        const std::size_t index = static_cast<std::size_t>(candidate - keys.begin());
        return std::ranges::any_of(taken, [&](const DraggedKey& k) { return k.Channel == channel && k.Index == index; });
    };
    while (std::next(key) != keys.end() && std::next(key)->time == key->time && isTaken(key))
        ++key;
    return DraggedKey{channel, static_cast<std::size_t>(key - keys.begin()), key->time, std::nullopt};
}

KeyDrag::StartChannel* KeyDrag::FindOrTakeStart(const AnimationClip& clip, int channel)
{
    const auto held = std::ranges::find(m_Start, channel, &StartChannel::Channel);
    if (held != m_Start.end())
        return &*held;
    const std::vector<AnimChannel>& channels = clip.GetChannels();
    if (channel < 0 || static_cast<std::size_t>(channel) >= channels.size())
        return nullptr;
    if (m_Start.empty())
        m_StartDuration = clip.GetDuration();
    return &m_Start.emplace_back(StartChannel{channel, channels[static_cast<std::size_t>(channel)].keys, {}});
}

void KeyDrag::Apply(AnimationClip& clip, uint32 component, std::span<const DraggedKey> keys)
{
    // Each move counts from the start: a key that went past the end of the clip and came back leaves the end as it was.
    Restore(clip);
    for (StartChannel& start : m_Start)
        start.Moves.assign(start.Keys.size(), nullptr);
    StartChannel* start = nullptr;
    for (const DraggedKey& key : keys)
    {
        // The keys of one channel mostly stand together.
        if (!start || start->Channel != key.Channel)
            start = FindOrTakeStart(clip, key.Channel);
        if (!start)
            continue;
        start->Moves.resize(start->Keys.size(), nullptr);
        if (key.Index < start->Moves.size())
            start->Moves[key.Index] = &key;
    }

    for (StartChannel& channel : m_Start)
    {
        const std::size_t channelIndex = static_cast<std::size_t>(channel.Channel);
        const AnimPath path = clip.GetChannels()[channelIndex].path;
        std::vector<AnimKeyframe> moved;
        moved.reserve(channel.Keys.size());
        for (std::size_t index = 0; index < channel.Keys.size(); ++index)
        {
            const DraggedKey* move = channel.Moves[index];
            if (!move)
                continue;
            AnimKeyframe& key = moved.emplace_back(channel.Keys[index]);
            key.time = std::max(0.0f, move->Time);
            if (move->Value)
                SetKeyComponentValue(key, path, component, *move->Value);
        }
        // The keys that stay come last, so the stable sort of the clip puts a key of the drag before one at the same time.
        for (std::size_t index = 0; index < channel.Keys.size(); ++index)
            if (!channel.Moves[index])
                moved.push_back(channel.Keys[index]);
        (void)clip.SetChannelKeys(channelIndex, std::move(moved));
    }
}

void KeyDrag::Restore(AnimationClip& clip) const
{
    for (const StartChannel& start : m_Start)
        (void)clip.SetChannelKeys(static_cast<std::size_t>(start.Channel), start.Keys);
    if (!m_Start.empty())
        clip.SetDuration(m_StartDuration);
}
} // namespace GameEngine::Editor

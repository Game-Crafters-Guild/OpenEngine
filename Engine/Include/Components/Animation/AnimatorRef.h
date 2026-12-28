#pragma once

#include "Types/Types.h"

namespace GameEngine { namespace Components {

// Refers to a clip by index in an Engine-owned store, with an optional crossfade from PrevClipIndex. The times are
// anchors from the last play, seek or pause. The current times come from the world's clocks (Playback::ClipTimeOf).
struct AnimatorRef {
    // The playback state the Animator drives, not a feature: it has no off state of its own.
    static constexpr bool NotToggleable = true;

    uint32 ClipIndex = 0;   // [DoNotSerialize] @ge-readonly ClipStore handle resolved from Animator.clipGuid at load; 0 = invalid
    // The anchors are read-only, not hidden: a hidden field is not saved. They are not the current time.
    float32 AnchorTime = 0.0f; // @ge-readonly clip seconds of the incoming clip at the last re-anchor
    float32 Speed = 1.0f;   // playback speed (>=0)
    float32 BlendAnchor = 0.0f; // @ge-readonly seconds of the fade at the last re-anchor
    float32 BlendDuration = 0.0f;
    float32 SectionStart = 0.0f;
    float32 SectionEnd = 0.0f;
    uint32 Flags = 0;       // bit0: loop, bit1: paused, bit2: section, bit3: outgoing clip loops
    uint32 PrevClipIndex = 0; // [DoNotSerialize] @ge-readonly outgoing clip while the fade runs
    float32 PrevAnchorTime = 0.0f; // @ge-readonly clip seconds of the outgoing clip at the last re-anchor
    uint32 PlaybackSerial = 0; // [DoNotSerialize] @ge-hidden counts the re-anchors of this part (Playback::Reanchor)
    bool PosedByGraph = false; // [DoNotSerialize] @ge-hidden an animation graph poses this part (AnimationGraphSystem)

    static constexpr uint32 kFlag_Loop = 1u << 0;
    static constexpr uint32 kFlag_Paused = 1u << 1;
    static constexpr uint32 kFlag_Section = 1u << 2;
    // The loop flag of the outgoing clip of a fade. kFlag_Loop is the incoming clip's.
    static constexpr uint32 kFlag_PrevLoop = 1u << 3;

    // A bit of PlaybackSerial: a Play, a Pause or a Stop of an Animator above the part, or the start of the nearest one,
    // gave it its state. A Seek of the nearest one clears it on a part with no clip. A copy keeps it, and a re-anchor
    // takes it from its state.
    static constexpr uint32 kPlaybackSerial_Decided = 1u << 31;

    /// True when a clip or an animation graph computes the pose of this part. Without it, the part draws its bind pose.
    bool HasComputedPose() const { return ClipIndex != 0 || PosedByGraph; }

    bool IsLooping() const { return (Flags & kFlag_Loop) != 0; }
    bool IsPrevLooping() const { return (Flags & kFlag_PrevLoop) != 0; }
    bool IsPaused() const { return (Flags & kFlag_Paused) != 0; }
    bool IsSectionPlayback() const { return (Flags & kFlag_Section) != 0; }

    /// True when a command or a start gave the part its state (kPlaybackSerial_Decided), so the reveal, or the start of
    /// an Animator above, leaves it.
    bool IsDecided() const { return (PlaybackSerial & kPlaybackSerial_Decided) != 0; }

    void ClearBlend()
    {
        PrevClipIndex = 0;
        PrevAnchorTime = 0.0f;
        BlendAnchor = 0.0f;
        BlendDuration = 0.0f;
        Flags &= ~kFlag_PrevLoop;
    }
};

} } // namespace GameEngine::Components

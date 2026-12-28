#pragma once

#include "Animation/AnimationEvent.h"
#include "AssetCore/Asset.h"
#include "AssetCore/AssetRegistry.h"
#include "Types/Types.h"
#include "Types/StringId.h"
#include <algorithm>
#include <atomic>
#include <optional>
#include <string>
#include <memory>
#include <span>
#include <string_view>
#include <vector>

struct cgltf_data;
struct ufbx_scene;

namespace GameEngine
{
class ModelAsset;
struct FbxLoaderOptions;

namespace Animation
{

enum class AnimPath
{
    Translation,
    Rotation,
    Scale,
    MorphWeight
};

enum class AnimInterp
{
    Linear,
    Step,
    CubicSpline
};

// Per-tangent-handle type. Auto=0 so a value-initialized keyframe defaults to Auto.
enum class AnimTangentType : uint8
{
    Auto,      // smooth Catmull-Rom slope, anti-overshoot
    Plateau,   // same but zero at local extrema (peaks/valleys)
    Clamped,   // spline slope, but linear when adjacent values are very close
    Fixed,     // preserves world-space angle when key moves; only weight adjusts
    Linear,    // straight slope to the adjacent key
    Flat,      // zero slope
    Custom,    // user-edited; never auto-recomputed
};

// Keyframe data layout (compact); real impl may use SoA for perf
struct AnimKeyframe
{
    float32 time; // seconds
    float32 translation[3];
    float32 rotation[4]; // quaternion
    float32 scale[3];
    float32 inTangent[4];
    float32 outTangent[4];
    float32 inWeight[4];
    float32 outWeight[4];
    // Per-component tangent types; Auto=0 so a value-initialized keyframe gets Auto by default.
    AnimTangentType inTangentType[4];
    AnimTangentType outTangentType[4];
    // Bitmask: bit i set means component i has independent in/out tangents (broken tangent).
    uint8 tangentBroken;
    // Per-key segment interpolation override (controls the segment from this key to the next).
    AnimInterp segmentInterp = AnimInterp::Linear;
    bool hasSegmentInterpOverride = false;
};

/// One component of what `path` animates: x, y, z or, for a rotation, w. A component past the last reads the last one.
inline float32 GetKeyComponentValue(const AnimKeyframe& key, AnimPath path, uint32 component)
{
    switch (path)
    {
    case AnimPath::Translation:
        return key.translation[std::min(component, 2u)];
    case AnimPath::Rotation:
        return key.rotation[std::min(component, 3u)];
    case AnimPath::Scale:
        return key.scale[std::min(component, 2u)];
    case AnimPath::MorphWeight:
        return key.translation[0];
    }
    return 0.0f;
}

/// Gives one component of what `path` animates `value`, and a rotation its length of 1 again. Nothing for no such component.
void SetKeyComponentValue(AnimKeyframe& key, AnimPath path, uint32 component, float32 value);

struct AnimChannel
{
    uint32 boneIndex;                       // the bone of the source skeleton; SkeletonData::BoneOfChannel
                                            // uses it when that bone has the channel's name
    StringId targetNameId = 0;              // hashed name; 0 = no name
    String targetName;                     // editor display + JSON round-trip
    String nodeName;                        // MorphWeight only: the name of the node that draws the mesh; empty = none
    AnimPath path;                          // which TRS component this channel animates
    AnimInterp interp = AnimInterp::Linear; // glTF sampler interpolation
    std::vector<AnimKeyframe> keys;         // sorted by time; before the first and after the last key, that key holds
};

/// How a clip's translation keys apply to the skeleton that plays it.
enum class ClipTranslationMode : uint8
{
    Absolute,     ///< A key is the bone's local translation.
    RestRelative, ///< A key moves the bone from the skeleton's rest by the key's offset from the clip's rest.
};

/// The bone whose motion a clip hands to the entity that plays it, and which parts of that motion.
struct ClipRootMotion
{
    String Bone;
    bool Translation = true;
    bool Rotation = true;
};

/**
 * @brief The playback settings a clip's source file declares.
 *
 * glTF clips read them from the animation's `extras.clip` block (schemaVersion 1); a value the file does not
 * declare stays empty. Loop and speed have the lowest precedence: the Animator, an animation library entry, a
 * controller state's motion, a graph's clip player node and a montage's play rate each carry their own, and theirs
 * is the one playback uses.
 */
struct AnimationClipSettings
{
    std::optional<bool> Loop;
    std::optional<float32> Speed;
    std::optional<ClipRootMotion> RootMotion;
    ClipTranslationMode Translations = ClipTranslationMode::Absolute;
};

class AnimationClip : public ::GameEngine::Asset
{
  public:
    AnimationClip(const ::GameEngine::GUID& guid, const std::filesystem::path& path)
        : ::GameEngine::Asset(guid, ::GameEngine::AssetType::Animation, path) {}

    bool Load() override; // parse clip from file/container (gltf/fbx)
    bool LoadFromData(std::span<const uint8> data) override;
    void Unload() override;
    /// The bytes of the allocated channel list and keys.
    size_t GetMemoryUsage() const override;

    /// Clears and loads every clip from one parse of the FBX bytes, on the caller's thread, without a lock: the caller
    /// owns the clips until the call returns. Each clip reads the stack at its selected index with the import options
    /// of its own path; its state tells if it loaded. A null entry refuses the call with an error, and no clip loads.
    static void LoadFbxClipsFromData(std::span<const uint8> data, std::span<const std::shared_ptr<AnimationClip>> clips);

    float32 GetDuration() const
    {
        return m_Duration;
    }
    void SetDuration(float32 duration)
    {
        const float32 length = std::max(0.0f, duration);
        if (length == m_Duration)
            return;
        m_Duration = length;
        KeysWritten();
    }
    const std::vector<AnimChannel>& GetChannels() const
    {
        return m_Channels;
    }
    /// Differs after each write of the channel list: a load, an unload, a copy, a restore, a channel added or named.
    /// Key edits do not set it. No two writes of any two clips get the same stamp, so a new clip in a slot never matches.
    uint64 GetChannelsStamp() const
    {
        return m_ChannelsStamp.load(std::memory_order_acquire);
    }
    /// Differs after each write of the keys, an interpolation or the length, and after each write
    /// that sets the channels stamp. A copy of the keys made at one stamp is stale when the stamp differs.
    uint64 GetKeysStamp() const
    {
        return m_KeysStamp.load(std::memory_order_acquire);
    }
    /// True when the clip has no length and no key: it has nothing to play.
    /// A clip of length 0 with keys is a pose: it holds its keys at every time.
    bool IsEmpty() const
    {
        return m_Duration <= 0.0f && std::none_of(m_Channels.begin(), m_Channels.end(),
                                                  [](const AnimChannel& channel) { return !channel.keys.empty(); });
    }
    uint32 GetSelectedAnimationIndex() const
    {
        return m_SelectedAnimation;
    }
    /// The model the clip was made for, as the clip file names it: a GUID and a path. Empty when it names none.
    const ::GameEngine::AssetReference& GetSourceModel() const
    {
        return m_SourceModel;
    }
    bool NamesSourceModel() const
    {
        return !m_SourceModel.guid.IsNull() || !m_SourceModel.path.empty();
    }
    uint32 GetSourceAnimationIndex() const
    {
        return m_SourceAnimationIndex;
    }
    /// The settings the source file declares; empty for a format that declares none (every format but glTF).
    const AnimationClipSettings& GetSettings() const
    {
        return m_Settings;
    }
    /// The events the source file declares, sorted by time in seconds; empty for every format but glTF.
    const AnimationEventTrack& GetEventTrack() const
    {
        return m_EventTrack;
    }
    bool IsEditable() const;

    // Select which animation index to parse from a container (e.g., glTF)
    void SetSelectedAnimationIndex(uint32 idx)
    {
        m_SelectedAnimation = idx;
    }
    void SetSource(const ::GameEngine::AssetReference& model, uint32 animationIndex);
    // Copies the keys, duration and source of `other` into this editable clip. The settings and events are left
    // empty: the editable format (.anim) does not hold them.
    void CopyFrom(const AnimationClip& other);

    // Test-only helper: allow injecting channels/duration without parsing
    void SetChannelsAndDurationForTest(const std::vector<AnimChannel>& channels, float32 duration);
    // Test-only helper: sets the settings that a source file declares.
    void SetSettingsForTest(const AnimationClipSettings& settings)
    {
        m_Settings = settings;
    }

    /// Editor: gives the channel `keys`, put in the order of time. Two keys can have one time and then keep their order in
    /// `keys`. When the times are not the ones before, the duration follows the last key, unless the clip ends behind it.
    bool SetChannelKeys(size_t channelIndex, std::vector<AnimKeyframe> keys);
    bool SetKeyframeComponentValue(size_t channelIndex, float currentTime, uint32 componentIndex, float value);
    bool SetKeyframeTangent(size_t channelIndex, float currentTime, uint32 componentIndex, bool incoming, float tangent, float weight);
    bool AddKeyframe(size_t channelIndex, float time);
    bool AddKeyframeWithData(size_t channelIndex, const AnimKeyframe& keyframe);
    bool DuplicateKeyframe(size_t channelIndex, float currentTime, float newTime);
    bool RemoveKeyframe(size_t channelIndex, float currentTime);
    bool SetChannelInterpolation(size_t channelIndex, AnimInterp interpolation);
    bool SetKeyframeTangentType(size_t channelIndex, float keyTime, uint32 componentIndex, bool incoming, AnimTangentType type);
    bool SetKeyframeTangentBroken(size_t channelIndex, float keyTime, uint32 componentIndex, bool broken);
    bool SetKeyframeSegmentInterp(size_t channelIndex, float keyTime, AnimInterp interp);
    // Converts baked-style keys to curves: Step or Linear → CubicSpline (+ tangents) for Translation/Scale; Step → Linear for Rotation (quaternion-safe).
    bool ResampleBakedChannelToCurve(size_t channelIndex);
    size_t FindOrAddChannel(uint32 boneIndex, const String& targetName, AnimPath path);
    bool SaveToData(Vector<uint8>& outData) const;
    // On a failure, `reason` (when not null) gets the cause and what the file holds now, in words for the user.
    bool SaveToPath(const std::filesystem::path& path, std::string* reason = nullptr) const;
    bool RestoreFromData(const Vector<uint8>& data);

    // Returns the names of all animations in the glTF file that the last Load() read; a single entry for .anim files.
    // Empty for other formats, for a clip loaded by a model or from bytes its caller holds (LoadFromData), and after
    // Unload().
    std::vector<std::string> EnumerateAnimationNames() const;

  private:
    friend class ::GameEngine::ModelAsset;

    // Clears the keys, the duration, the settings and the events, and marks the clip as loading.
    void BeginLoad();
    // Loads from `data`. When `animationNames` is not null, it receives the names of the glTF file's animations.
    bool LoadFromBytes(std::span<const uint8> data, std::vector<std::string>* animationNames);
    // Reads the stack at the selected index of a scene parsed without geometry; returns whether the clip has channels.
    bool LoadFbxStack(const ufbx_scene& scene);
    // Clears the clip and loads the animation at its selected index, or the first one when there is none, from the
    // document that a model load opened with OpenGltfDocument: the load opens its file once for all of its clips.
    // `options` are those of the model. Returns whether the clip has channels; it keeps nothing of the document.
    bool LoadFromGltf(const cgltf_data& document, const FbxLoaderOptions& options);
    // Reads the animation at the selected index, or the first one when there is none; returns whether the clip has
    // channels.
    bool LoadGltfAnimation(const cgltf_data& document, const FbxLoaderOptions& options);
    bool LoadEditableData(std::span<const uint8> data);
    // Logs that the .anim file is not loaded and why, and clears the channels; returns false.
    bool RefuseEditableData(std::string_view reason);
    // The time of the last key of all channels. Empty for a clip without a key.
    std::optional<float32> FindLastKeyTime() const;
    // True when the clip ends behind its last key, so it holds its last pose until its end.
    bool HoldsLastPose() const;
    // The length after a load or an edit of the keys. A clip that held its last pose keeps its end, and only a key past that end
    // makes it longer. Any other clip ends at its last key. A clip without a key has no length.
    void FitDurationToKeys(bool heldLastPose);
    // Sets a new channels stamp from the process counter. Call after the write of the channel list.
    void ChannelsWritten();
    // Sets a new keys stamp from the process counter. Call after a write of keys, interpolation or length.
    void KeysWritten();

    uint32 m_SelectedAnimation = 0u;
    ::GameEngine::AssetReference m_SourceModel;
    uint32 m_SourceAnimationIndex = 0u;

    float32 m_Duration = 0.0f;
    std::vector<AnimChannel> m_Channels;
    std::atomic<uint64> m_ChannelsStamp{0}; // set with release order by ChannelsWritten
    std::atomic<uint64> m_KeysStamp{0};     // set with release order by KeysWritten and ChannelsWritten
    AnimationClipSettings m_Settings;
    AnimationEventTrack m_EventTrack;

    // The animation names of the glTF file that Load() read. The clip keeps no copy of the file.
    std::vector<std::string> m_SourceAnimationNames;
};

} // namespace Animation
} // namespace GameEngine

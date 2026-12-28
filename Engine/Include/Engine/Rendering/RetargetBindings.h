#pragma once

#include "Animation/AnimationPose.h"
#include "AssetCore/GUID.h"
#include "Engine/Rendering/RetargetSourceResolver.h"
#include "Types/Types.h"

#include <memory>
#include <span>
#include <vector>

namespace GameEngine
{
namespace Animation
{
class HumanoidRig;
class PoseStack;
class RetargetMap;
class RetargetNode;
struct PoseSampleWorkspace;
struct SkeletonData;
} // namespace Animation

namespace Engine::Renderer
{

/// The retarget bindings of one character: one binding for each source whose clips the character played, kept after
/// their last use, so a character that goes back to a source builds nothing again. Not thread safe: the
/// HumanoidRetargetSystem update that owns the character calls it.
class RetargetBindings
{
public:
    /// The idle bindings kept for one character. A binding used in this frame or in the frame before is never
    /// replaced; the others are idle. When a new source needs a binding and this many are idle, it replaces the idle
    /// binding used least recently, and a new frame drops the idle bindings beyond this many.
    static constexpr size_t kRetainedSources = 8;

    /// The retarget of the clips of one source: the map chosen for the clip's animation model, the map's two rigs,
    /// and the evaluator built for the source and target skeletons. Asset pointers clear when a hot-reload event
    /// fires for their GUID.
    struct Binding
    {
        // The inputs the map was chosen for: the component's map and the clip's animation model.
        ::GameEngine::GUID ComponentMap;
        ::GameEngine::GUID SourceModel;
        ::GameEngine::GUID MapGUID;
        // Holds the map that the node was built from, also after the asset manager replaces it.
        std::shared_ptr<const Animation::RetargetMap> Map;
        const Animation::HumanoidRig* SourceRig = nullptr;
        const Animation::HumanoidRig* TargetRig = nullptr;
        // The content hash of the two rigs that the node was built from (HumanoidRig::ContentHash). Read this, not
        // the rig pointers: they can dangle until the next Invalidate.
        uint64 RigsHash = 0;
        // The skeleton the clip is sampled onto.
        uint32 SourceSkeletonId = 0;
        std::unique_ptr<Animation::RetargetNode> Node;
        bool Built = false;
        bool Dirty = true; // build the node again on the next tick
        // The target pose this source gives, reused across frames.
        Animation::AnimationPose OutLocalPose;
        // The update that used this binding last.
        uint64 LastUseFrame = 0;

        Binding();
        ~Binding();
        Binding(Binding&&) noexcept;
        Binding& operator=(Binding&&) noexcept;

        bool IsFor(const ::GameEngine::GUID& componentMap, const RetargetSourceResolver::ClipSource& source) const
        {
            return ComponentMap == componentMap && SourceModel == source.Model &&
                   SourceSkeletonId == source.SkeletonId;
        }
    };

    /// The binding of `source` on a character whose component names `componentMap`, stamped with `frame`: the kept one,
    /// or a new one that Prepare builds. Frames count up. A reference stays valid until the next Acquire.
    Binding& Acquire(const ::GameEngine::GUID& componentMap, const RetargetSourceResolver::ClipSource& source,
                     uint64 frame);

    /// Chooses the map and the rigs of `binding` for `source` when they change, and builds its node when its inputs
    /// change. False while the binding cannot evaluate.
    bool Prepare(Binding& binding, RetargetSourceResolver& resolver, const ::GameEngine::GUID& componentMap,
                 const RetargetSourceResolver::ClipSource& source, const Animation::SkeletonData& sourceSkeleton,
                 const Animation::SkeletonData& targetSkeleton, uint32 targetSkeletonId, uint32 runtimeId);

    /// Evaluates the node of `binding` on the source pose in `sample` into the binding's target pose. `sourcePose` and
    /// `scratch` are scratch that the caller keeps across frames, so a warm evaluation asks for no heap memory.
    static void Evaluate(Binding& binding, const Animation::PoseSampleWorkspace& sample,
                         const Animation::SkeletonData& sourceSkeleton, const Animation::SkeletonData& targetSkeleton,
                         float32 deltaTime, Animation::AnimationPose& sourcePose, Animation::PoseStack& scratch);

    /// Clears the map of each binding whose map is in `droppedMaps`, and makes each binding that uses a dropped map
    /// or rig resolve its rigs and build again. The addresses of the rigs are compared, never read.
    void Invalidate(std::span<const Animation::HumanoidRig* const> droppedRigs,
                    std::span<const ::GameEngine::GUID> droppedMaps);
    /// Makes every binding resolve its rigs and build again.
    void InvalidateAll();

    /// The kept bindings, in no order.
    std::span<const Binding> Entries() const { return m_Bindings; }

    /// Advances on every RetargetNode build (new map, rig or source skeleton, hot reload): the evaluated pose can
    /// differ for unchanged clip inputs, so it is part of the palette input record.
    uint32 BuildGeneration() const { return m_BuildGeneration; }

private:
    // The resolver writes the character's one-shot source warnings.
    friend class RetargetSourceResolver;

    // True when `binding` was not used in `frame` or in the frame before.
    static bool IsIdle(const Binding& binding, uint64 frame) { return binding.LastUseFrame + 1 < frame; }
    // The idle binding used least recently in `frame`, and the count of idle bindings.
    Binding* LeastRecentlyUsedIdle(uint64 frame, size_t& idleCount);

    std::vector<Binding> m_Bindings;
    // The frame of the last Acquire.
    uint64 m_Frame = 0;
    uint32 m_BuildGeneration = 0;
    // GE_RETARGET_DIAG=1 guard: one build line after each build, not one for each frame.
    bool m_DiagBuildLogged = false;
    // One-shot guard for the unresolvable-source warning. Cleared as soon
    // as the clip's source model resolves, so a later failure reports again.
    bool m_SourceUnusableLogged = false;
    // The animation model of the last warning that a clip's model has no humanoid rig: one line for each model.
    ::GameEngine::GUID m_NoRigModel;
};

} // namespace Engine::Renderer
} // namespace GameEngine

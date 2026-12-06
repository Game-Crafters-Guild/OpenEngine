#pragma once

#include "AssetCore/GUID.h"
#include "Engine/Rendering/ParallaxReliefDepth.h"
#include "Engine/Rendering/MeshGPURegistry.h"
#include "Rendering/Core/Pipeline/PipelineIdentifiers.h"
#include "Rendering/Materials/Shader/ShaderVariantKey.h"
#include "Types/FlatSet.h"
#include "Types/Types.h"

#include <chrono>
#include <cstdint>
#include <utility>
#include <vector>

namespace GameEngine::Engine::Renderer
{
class Material;
class RenderServices;

/// One colour variant a world pass draws a scene mesh with: the layout the mesh binds, the
/// keywords of the draw (WorldEntityColorKeywords, plus LodCrossfade for the tail of a mesh with
/// an LOD chain) and its depth test.
struct SceneColorDrawKey
{
    Rendering::VertexAttributeFlags VertexFlags = Rendering::VertexAttributeFlags::None;
    Rendering::MaterialKeyword PassKeywords = Rendering::MaterialKeyword::None;
    ColorDepthTest DepthTest = ColorDepthTest::Material;

    bool operator==(const SceneColorDrawKey&) const = default;
};

/// The color variants a world pass whose keywords are `worldPassKeywords` and whose relief depth
/// comes from `relief` draws `material` with on a mesh that binds `boundVertexFlags`: the head, the head
/// that tests the prepass's coverage (ColorTestsPrepassCoverage), and, when the mesh row `fades` (more
/// than one level, or far terms), the crossfading tail. The same keys the world pass's entity draws look
/// their variants up by.
std::vector<SceneColorDrawKey> EnumerateSceneColorDrawKeys(const Material& material,
                                                           Rendering::VertexAttributeFlags boundVertexFlags,
                                                           bool fades,
                                                           Rendering::MaterialKeyword worldPassKeywords,
                                                           ReliefDepthSource relief);

/// The scene warm, one per material system (MaterialSystem::SceneWarm): every scene resolve (the
/// runtime's and the editor's scene-open build) notes each (mesh, material) its entities draw as the
/// models land, and each frame begin steps it. A step requests, for each noted draw whose material
/// has published its base pipeline, the colour variants every world view draws it with
/// (EnumerateSceneColorDrawKeys): the variant compiles on the compile workers and the device then
/// builds its pipeline for the view's world-pass formats on a worker
/// (PipelineVariantCache::WarmColorVariant). No frame waits on it. A view's keywords and formats are
/// known once it has declared a world pass, so a draw noted before the first frame is requested at
/// the next frame begin. For views that run a camera prepass, a step also requests each per-material
/// camera-prepass head (ChooseEntityDepthHead, PipelineVariantCache::WarmPrepassVariant) for the
/// view's prepass formats (on the native profile: Mask materials, vertex-modified or relief-depth
/// materials, and SKINNED_8 meshes). Heads on the shared depth pipeline stay unwarmed here, and so do
/// shadow passes (including Mask and deforming-modifier shadow casters). Under the compatibility
/// profile no head uses the shared pipeline, so every prepass head warms. A warm episode runs from
/// the first draw noted while the warm is idle until every requested draw's material has no pipeline
/// build in flight. The end of an episode that waited at least one frame logs one line ("Scene draw
/// warm: ... ready"), the time from that frame to the first frame with the pipelines of every noted
/// mesh ready.
class SceneDrawWarm
{
public:
    /// Notes that `mesh` draws with the material `materialGuid` in the scene. A pair noted again
    /// while it waits is requested once; noted again after its request (a scene opened again), it
    /// is requested again, which finds its variant cached.
    void Note(Rendering::MeshGPUHandle mesh, const GUID& materialGuid);

    /// Requests the colour variants and per-material camera-prepass heads of noted draws whose base
    /// pipeline is published, for every view with a world pass, and drops those draws and unregistered
    /// meshes. Returns how many draws it requested. Serial frame-begin thread.
    size_t Step(RenderServices& renderServices);

    /// Noted draws not requested yet.
    size_t PendingCount() const { return m_Pending.size(); }

private:
    struct NotedDraw
    {
        Rendering::MeshGPUHandle Mesh{};
        GUID Material;
    };
    // What a view's last world pass declared: keywords, relief depth source, color formats and
    // camera-prepass formats (empty when the view runs no camera prepass).
    struct WorldView
    {
        Rendering::MaterialKeyword Keywords = Rendering::MaterialKeyword::None;
        ReliefDepthSource Relief = ReliefDepthSource::NoPrepass;
        Rendering::PipelineFormatKey Formats{};
        Rendering::PipelineFormatKey PrepassFormats{};
    };

    // Requests `draw`'s colour variants and, when the camera prepass draws it with a per-material
    // head, its prepass head for every view in `views`. True when requested or unregistered; false
    // while its mesh or base pipeline is not ready yet.
    static bool WarmDraw(const NotedDraw& draw, RenderServices& renderServices, const std::vector<WorldView>& views);
    struct NotedDrawHash
    {
        size_t operator()(const std::pair<uint64_t, GUID>& draw) const noexcept;
    };

    // Forgets the materials whose pipelines are built, and ends the episode once nothing is noted or
    // awaited, logging it when it waited at least one frame.
    void SettleEpisode(RenderServices& renderServices);

    std::vector<NotedDraw> m_Pending;
    // Materials of requested draws whose pipelines still build (PipelineVariantCache::HasPipelineBuildsInFlight).
    FlatSet<GUID> m_Awaiting;
    std::chrono::steady_clock::time_point m_EpisodeStart{};
    uint32_t m_EpisodeFrames = 0;
    uint32_t m_EpisodeDraws = 0;
    bool m_EpisodeOpen = false;
    // The pairs in m_Pending, so a pair noted again while it waits is not queued twice.
    FastHashSet<std::pair<uint64_t, GUID>, NotedDrawHash> m_Noted;
};
} // namespace GameEngine::Engine::Renderer

#pragma once

#include "Ocean/OceanQuery.h"
#include "Ocean/OceanTypes.h"
#include "Rendering/Core/Device.h"
#include "Rendering/Core/Handle.h"
#include "Rendering/Core/Pipeline/PipelineIdentifiers.h"
#include "Rendering/Core/RenderGraph/RGReadbackRing.h"
#include "Types/InlineVector.h"
#include "Types/Types.h"

#include <atomic>
#include <deque>
#include <mutex>
#include <vector>

namespace GameEngine::Rendering
{
class CommandList;
}

namespace GameEngine::Ocean
{

struct OceanAnchor;

inline constexpr uint32 kMaxOceanGPUQueryPointsPerDispatch = 256u;
using OceanGPUQueryToken = uint64;

struct OceanGPUQueryParamsGPU
{
    uint32 PointCount = 0u;
    uint32 FFTCascadeCount = 0u;
    uint32 CombinedAvailable = 0u;
    uint32 _Pad0 = 0u;

    float32 SeaLevel = 0.0f;
    float32 Weight = 1.0f;
    float32 MaxHorizontal = 15.0f;
    float32 MaxVertical = 10.0f;

    // The FFT pattern offset of the request's reference sector: that sector's origin modulo the pattern period.
    // The reference is the sector of the combined layout's origin when the query reads that layout, else the
    // sector of the first point. A point adds its own sector step to the offset in the shader.
    float32 PatternOffsetX = 0.0f;
    float32 PatternOffsetZ = 0.0f;
    float32 NormalStep = 0.25f;
    float32 MinimumSpatialLength = 0.0f;

    // In the reference sector's frame: X and Z relative to that sector's origin.
    OceanCascadeLayoutGPU CombinedCascade;
    // Per point: X and Z relative to the origin of its own sector, then that sector minus the reference sector, in
    // sectors. All zero offsets and steps for a request within 512 m of the origin.
    Mathematics::Vector4 Points[kMaxOceanGPUQueryPointsPerDispatch];
};
static_assert(sizeof(OceanGPUQueryParamsGPU) ==
                  48 + sizeof(OceanCascadeLayoutGPU) +
                      kMaxOceanGPUQueryPointsPerDispatch * 16u,
              "OceanGPUQueryParamsGPU must match ocean_gpu_query.comp");

// Queries of the FFT and combined cascades at any world points. The render node dispatches one queued request in
// each frame, and a readback ring returns its result with no stall. A result is kept only for a token that a
// caller waits for: from Enqueue to TryTake or Cancel.
class OceanGPUQuery
{
public:
    ~OceanGPUQuery() { m_Readback.Destroy(m_Device); }

    bool Initialize(::GameEngine::Rendering::IDevice* device);
    bool IsReady() const { return m_Ready; }

    OceanGPUQueryToken Enqueue(const Mathematics::WorldPosition* points, uint32 count,
                               float32 minimumSpatialLength = 0.0f);
    bool HasPending() const;
    // `combinedLayout` is in the frame of `combinedAnchor`, as the combine cascade wrote it.
    bool PrepareNext(const OceanParamsGPU& oceanParams,
                     const OceanCascadeLayoutGPU& combinedLayout,
                     const OceanAnchor& combinedAnchor,
                     bool combinedAvailable);
    void FillParams(OceanGPUQueryParamsGPU& out) const { out = m_Params; }

    void SetFrameInputs(::GameEngine::Rendering::TextureHandle fft,
                        ::GameEngine::Rendering::SamplerHandle fftSampler,
                        ::GameEngine::Rendering::TextureHandle combined,
                        ::GameEngine::Rendering::SamplerHandle combinedSampler);
    void RecordDispatch(::GameEngine::Rendering::IDevice* device,
                        ::GameEngine::Rendering::CommandList* commandList,
                        const ::GameEngine::Rendering::RenderGraph::RGFrame& frame,
                        ::GameEngine::Rendering::BufferHandle paramsBuffer,
                        uint64 paramsOffset);
    void PollCompleted(::GameEngine::Rendering::IDevice* device);
    bool TryTake(OceanGPUQueryToken token, std::vector<OceanSurfaceSample>& out);

    void OnFrameSubmitted(const ::GameEngine::Rendering::RenderGraph::RGFrame& frame,
                          const ::GameEngine::Rendering::IDevice::GpuSyncToken& token)
    {
        m_Readback.OnFrameSubmitted(frame, token);
    }
    void OnFrameStreamRetired(const ::GameEngine::Rendering::RenderGraph::RGFrame& frame)
    {
        m_Readback.OnFrameStreamRetired(frame);
    }

private:
    friend class OceanFeatureCollisionProvider;
    friend struct OceanGPUQueryTestAccess;

    struct Request
    {
        OceanGPUQueryToken Token = 0u;
        float32 MinimumSpatialLength = 0.0f;
        std::vector<Mathematics::WorldPosition> Points;
        // The count of frames with a poll when PrepareNext took the request.
        uint64 PolledFrames = 0u;
    };
    // The points travel with their results, so the readback composes each surface point in its own sector.
    // Held inline: a dispatch and a poll copy the metadata and allocate nothing.
    struct ReadbackMeta
    {
        OceanGPUQueryToken Token = 0u;
        InlineVector<Mathematics::WorldPosition, kMaxOceanGPUQueryPointsPerDispatch> Points;
        uint64 PolledFrames = 0u;
    };
    struct ResultGPU
    {
        Mathematics::Vector4 Position;
        Mathematics::Vector4 Normal;
        Mathematics::Vector4 Displacement;
    };
    // The result slot of a token that a caller waits for. Returned is set when the poll stores the result.
    struct AwaitedResult
    {
        std::vector<OceanSurfaceSample> Samples;
        bool Returned = false;
    };

    // Ends the wait for `token`, from any thread: a waiting request leaves the queue, and the poll drops its result.
    // A request that PrepareNext took is still dispatched. A token that is not awaited is ignored.
    void Cancel(OceanGPUQueryToken token);
    // The frames from an Enqueue now to the first update that can take its result: one frame for each waiting
    // request, the fewest frames from a dispatch to its result, and one frame for the update. From any thread.
    uint64 PredictRoundTripFrames() const;
    // The collision provider calls this in each update, so the next poll counts a frame.
    void MarkProviderUpdate();
    // Counts a frame at the first poll after an update of the collision provider, so the polls of all windows between
    // two updates count one frame. The device frame index is no key: it changes at the present of each window.
    void CountPoll();
    // The poll's last step: keeps the fewest frames from a dispatch to its result, keeps the result of an awaited
    // token and drops the result of any other token.
    void StoreResult(OceanGPUQueryToken token, uint64 polledFramesAtDispatch, std::vector<OceanSurfaceSample> samples);

    ::GameEngine::Rendering::IDevice* m_Device = nullptr;
    bool m_Ready = false;
    ::GameEngine::Rendering::ComputePipelineId m_Pipeline{};
    ::GameEngine::Rendering::DescriptorSetLayoutDesc m_Layout;
    ::GameEngine::Rendering::RenderGraph::RGReadbackRing<ReadbackMeta> m_Readback;

    mutable std::mutex m_Mutex;
    std::deque<Request> m_Pending;
    // Each token from Enqueue until TryTake or Cancel.
    FastHashMap<OceanGPUQueryToken, AwaitedResult> m_Awaited;
    // The count of frames with a poll. A frame is counted at the first poll after an update of the collision provider.
    uint64 m_PolledFrames = 0u;
    // True before the first poll, and from an update of the collision provider to the next poll.
    bool m_UpdatedSincePoll = true;
    // The fewest frames from a dispatch to the poll that returns its result. It is 0 until a result returns and at
    // least 1 after that; a prediction uses 1 while it is 0.
    uint64 m_FewestReturnFrames = 0u;
    std::atomic<OceanGPUQueryToken> m_NextToken{1u};
    Request m_Active;
    OceanGPUQueryParamsGPU m_Params{};

    ::GameEngine::Rendering::TextureHandle m_FFT;
    ::GameEngine::Rendering::SamplerHandle m_FFTSampler;
    ::GameEngine::Rendering::TextureHandle m_Combined;
    ::GameEngine::Rendering::SamplerHandle m_CombinedSampler;
};

} // namespace GameEngine::Ocean

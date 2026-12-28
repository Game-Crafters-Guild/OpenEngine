#include "Ocean/OceanCollisionProvider.h"

#include "Ocean/OceanFFTCollisionAsset.h"
#include "Ocean/OceanRenderFeature.h"
#include "OceanWaterVelocity.h"
#include "Types/Types.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <mutex>
#include <span>
#include <utility>
#include <vector>

namespace GameEngine::Ocean
{

namespace
{
constexpr uint32 kDefaultMaxCollisionQueryPoints = 8192u;
// The later submits that a completed result outlives while none of them has a result: 0.1 s at 60 steps per second.
// Uneven step intervals can give one GPU result per five submits.
constexpr uint32 kMaxLaterSubmitsOfAResult = 6u;

bool IsGPUCollisionSample(const OceanSurfaceSample& sample)
{
    return sample.Valid &&
           (sample.Source == OceanQuerySource::GPUQuery ||
            sample.Source == OceanQuerySource::CombinedCascade);
}
}

struct OceanFeatureCollisionProvider::Impl
{
    struct Batch
    {
        OceanCollisionQueryHandle Handle = 0;
        OceanCollisionOwnerId Owner = 0;
        float32 MinimumSpatialLength = 0.0f;
        OceanQueryField Fields = OceanQueryField::AllSurface;
        std::vector<Mathematics::WorldPosition> Points;
        std::vector<OceanSurfaceSample> Surface;
        std::vector<OceanCurrentSample> Flow;
        OceanReadbackHistory ReadbackHistory;
        bool HasCompleted = false;
        bool Pending = true;
        OceanGPUQueryToken GPURequest = 0u;
        // The update that took the last submit, or 0 before the first submit, and the updates from the submit before it
        // to the last submit, or 0 before the second submit. A later submit reads both to decide on a GPU request.
        uint64 LastSubmitUpdate = 0u;
        uint64 LastSubmitInterval = 0u;
        // The submits that an update took after the submit of the completed result.
        uint32 SubmitsSinceResult = 0u;
        OceanQueryStatus Status = OceanQueryStatus::NotReady;
        OceanQueryStatus CompletedStatus = OceanQueryStatus::NotReady;
    };

    // One batch's share of an update. The update copies the points under Mutex and samples them without it,
    // so a Submit, Cancel or Clear on another thread can change or remove the batch in that time.
    struct Work
    {
        OceanCollisionQueryHandle Handle = 0u;
        OceanQueryField Fields = OceanQueryField::AllSurface;
        std::vector<Mathematics::WorldPosition> Points;
        std::vector<OceanSurfaceSample> Surface;
        std::vector<OceanCurrentSample> Flow;
        OceanReadbackHistory ReadbackHistory;
        float32 MinimumSpatialLength = 0.0f;
        OceanGPUQueryToken GPURequest = 0u;
        uint64 LastSubmitUpdate = 0u;
        uint64 LastSubmitInterval = 0u;
        bool HasNewRequest = false;
    };

    explicit Impl(OceanRenderFeature& inFeature) : Feature(inFeature) {}

    OceanRenderFeature& Feature;
    // When a call holds Mutex and the GPU query's lock, it takes Mutex first.
    mutable std::mutex Mutex;
    FastHashMap<OceanCollisionQueryHandle, Batch> Batches;
    FastHashMap<OceanCollisionOwnerId, OceanCollisionQueryHandle> OwnerHandles;
    // The number of the last update. An update takes its number under Mutex.
    uint64 UpdateCount = 0u;
    std::atomic<OceanCollisionQueryHandle> NextHandle{1u};
    std::atomic<OceanCollisionProviderMode> Mode{OceanCollisionProviderMode::Auto};
    std::atomic<uint32> MaxQueryPoints{kDefaultMaxCollisionQueryPoints};
    std::atomic<bool> AllowGPUQueries{true};
    std::atomic<bool> AllowBakedFFT{true};
    std::atomic<bool> AllowGerstnerFallback{true};
    std::atomic<float32> DefaultMinimumSpatialLength{0.0f};
    std::atomic<float32> TimeRate{1.0f};
    std::shared_ptr<const OceanFFTCollisionAsset> BakedFFT;
    uint64 ExpectedSpectrumHash = 0u;
    // Set while one Update uses the update storage below. An Update that finds it set uses
    // storage of its own, so an Update never waits for another Update.
    std::atomic<bool> UpdateStorageClaimed{false};
    // The update storage, kept with its capacity. An update uses the first items of WorkItems.
    std::vector<Work> WorkItems;
    std::vector<Mathematics::Vector3> WaveFactors;
};

OceanFeatureCollisionProvider::OceanFeatureCollisionProvider(OceanRenderFeature& feature)
    : m_Impl(new Impl(feature))
{
}

OceanFeatureCollisionProvider::~OceanFeatureCollisionProvider()
{
    delete m_Impl;
}

OceanCollisionProviderMode OceanFeatureCollisionProvider::GetMode() const
{
    return m_Impl->Mode.load(std::memory_order_acquire);
}

void OceanFeatureCollisionProvider::SetMode(OceanCollisionProviderMode mode)
{
    m_Impl->Mode.store(mode, std::memory_order_release);
}

void OceanFeatureCollisionProvider::SetBakedFFTAsset(
    std::shared_ptr<const OceanFFTCollisionAsset> asset)
{
    std::lock_guard<std::mutex> lock(m_Impl->Mutex);
    m_Impl->BakedFFT = std::move(asset);
}

std::shared_ptr<const OceanFFTCollisionAsset>
OceanFeatureCollisionProvider::GetBakedFFTAsset() const
{
    std::lock_guard<std::mutex> lock(m_Impl->Mutex);
    return m_Impl->BakedFFT;
}

void OceanFeatureCollisionProvider::SetExpectedSpectrumHash(uint64 hash)
{
    std::lock_guard<std::mutex> lock(m_Impl->Mutex);
    m_Impl->ExpectedSpectrumHash = hash;
}

uint64 OceanFeatureCollisionProvider::GetExpectedSpectrumHash() const
{
    std::lock_guard<std::mutex> lock(m_Impl->Mutex);
    return m_Impl->ExpectedSpectrumHash;
}

void OceanFeatureCollisionProvider::SetMaxQueryPoints(uint32 count)
{
    m_Impl->MaxQueryPoints.store(std::max(count, 1u), std::memory_order_release);
}

uint32 OceanFeatureCollisionProvider::GetMaxQueryPoints() const
{
    return m_Impl->MaxQueryPoints.load(std::memory_order_acquire);
}

void OceanFeatureCollisionProvider::SetFallbackPolicy(bool allowGPUQueries,
                                                       bool allowBakedFFT,
                                                       bool allowGerstnerFallback,
                                                       float32 defaultMinimumSpatialLength)
{
    m_Impl->AllowGPUQueries.store(allowGPUQueries, std::memory_order_release);
    m_Impl->AllowBakedFFT.store(allowBakedFFT, std::memory_order_release);
    m_Impl->AllowGerstnerFallback.store(allowGerstnerFallback, std::memory_order_release);
    m_Impl->DefaultMinimumSpatialLength.store(
        std::max(defaultMinimumSpatialLength, 0.0f), std::memory_order_release);
}

void OceanFeatureCollisionProvider::SetTimeRate(float32 oceanSecondsPerWorldSecond)
{
    const float32 rate = std::isfinite(oceanSecondsPerWorldSecond)
                             ? std::max(oceanSecondsPerWorldSecond, 0.0f)
                             : 0.0f;
    m_Impl->TimeRate.store(rate, std::memory_order_release);
}

OceanCollisionQueryHandle OceanFeatureCollisionProvider::Submit(
    const OceanCollisionQueryDesc& query)
{
    if (query.Owner == 0u || !query.Points || query.Count == 0u ||
        query.Count > GetMaxQueryPoints())
    {
        return 0u;
    }

    OceanCollisionQueryHandle handle = 0u;
    {
        std::lock_guard<std::mutex> lock(m_Impl->Mutex);
        if (const auto existing = m_Impl->OwnerHandles.find(query.Owner); existing != m_Impl->OwnerHandles.end())
        {
            handle = existing->second;
        }
        else
        {
            handle = m_Impl->NextHandle.fetch_add(1u, std::memory_order_relaxed);
            if (handle == 0u)
                handle = m_Impl->NextHandle.fetch_add(1u, std::memory_order_relaxed);
            m_Impl->OwnerHandles.insert_or_assign(query.Owner, handle);
        }

        Impl::Batch& batch = m_Impl->Batches.try_emplace(handle).first->second;
        batch.Handle = handle;
        batch.Owner = query.Owner;
        batch.MinimumSpatialLength = query.MinimumSpatialLength > 0.0f
                                         ? query.MinimumSpatialLength
                                         : m_Impl->DefaultMinimumSpatialLength.load(
                                               std::memory_order_acquire);
        batch.Fields = query.Fields;
        batch.Points.assign(query.Points, query.Points + query.Count);
        batch.Pending = true;
        batch.Status = OceanQueryStatus::NotReady;
    }
    // With no ocean the extraction system does not advance the provider, so advance it now. Test
    // after the store: a query that races the frame the water leaves is served by that frame or here.
    if (!m_Impl->Feature.HasOcean())
        Update();
    return handle;
}

OceanQueryStatus OceanFeatureCollisionProvider::GetStatus(
    OceanCollisionQueryHandle handle) const
{
    if (handle == 0u)
        return OceanQueryStatus::InvalidArgument;
    std::lock_guard<std::mutex> lock(m_Impl->Mutex);
    const auto batch = m_Impl->Batches.find(handle);
    return batch != m_Impl->Batches.end() ? batch->second.Status : OceanQueryStatus::InvalidArgument;
}

bool OceanFeatureCollisionProvider::CopyResults(OceanCollisionQueryHandle handle,
                                                OceanSurfaceSample* outSurface,
                                                OceanCurrentSample* outFlow,
                                                uint32 capacity,
                                                uint32* outCount) const
{
    if (outCount)
        *outCount = 0u;
    if (handle == 0u)
        return false;

    std::lock_guard<std::mutex> lock(m_Impl->Mutex);
    const auto found = m_Impl->Batches.find(handle);
    if (found == m_Impl->Batches.end())
        return false;
    const Impl::Batch* batch = &found->second;
    if (!batch->HasCompleted || !OceanQuerySucceeded(batch->CompletedStatus))
        return false;

    const uint32 count = static_cast<uint32>(batch->Surface.size());
    if (outCount)
        *outCount = count;
    if (capacity < count)
        return false;
    if (outSurface)
        std::copy(batch->Surface.begin(), batch->Surface.end(), outSurface);
    if (outFlow && batch->Flow.size() == count)
        std::copy(batch->Flow.begin(), batch->Flow.end(), outFlow);
    return true;
}

void OceanFeatureCollisionProvider::Update(uint32 maxBatches)
{
    const bool ownsKeptStorage = !m_Impl->UpdateStorageClaimed.exchange(true, std::memory_order_acquire);
    std::vector<Impl::Work> callWork;
    std::vector<Mathematics::Vector3> callWaveFactors;
    std::vector<Impl::Work>& work = ownsKeptStorage ? m_Impl->WorkItems : callWork;
    std::vector<Mathematics::Vector3>& waveFactors = ownsKeptStorage ? m_Impl->WaveFactors : callWaveFactors;
    size_t workCount = 0u;
    uint64 update = 0u;
    {
        std::lock_guard<std::mutex> lock(m_Impl->Mutex);
        update = ++m_Impl->UpdateCount;
        // With no ocean, the update also takes each batch that holds a result, so the result goes with the water.
        const bool dropsResults = !m_Impl->Feature.HasOcean();
        for (auto& [handle, batch] : m_Impl->Batches)
        {
            if (!batch.Pending && batch.GPURequest == 0u && !(dropsResults && batch.HasCompleted))
                continue;
            if (workCount == work.size())
                work.emplace_back();
            Impl::Work& item = work[workCount++];
            item.Handle = handle;
            item.Fields = batch.Fields;
            item.Points.assign(batch.Points.begin(), batch.Points.end());
            // The work item holds the history until the write-back below returns it to the batch.
            std::swap(item.ReadbackHistory, batch.ReadbackHistory);
            item.MinimumSpatialLength = batch.MinimumSpatialLength;
            item.GPURequest = batch.GPURequest;
            item.LastSubmitUpdate = batch.LastSubmitUpdate;
            item.LastSubmitInterval = batch.LastSubmitInterval;
            item.HasNewRequest = batch.Pending;
            batch.Pending = false;
            if (maxBatches != 0u && workCount >= maxBatches)
                break;
        }
    }

    const OceanCollisionProviderMode mode = GetMode();
    const bool deterministicCpuOnly = m_Impl->Feature.IsDeterministicCpuOnly();
    const bool allowGPU = !deterministicCpuOnly && m_Impl->AllowGPUQueries.load(std::memory_order_acquire);
    const bool allowBaked = m_Impl->AllowBakedFFT.load(std::memory_order_acquire);
    const bool allowGerstner =
        m_Impl->AllowGerstnerFallback.load(std::memory_order_acquire);
    const OceanParamsGPU params = m_Impl->Feature.GetParams();
    const float32 currentTime = params.Time;
    const float32 timeRate = m_Impl->TimeRate.load(std::memory_order_acquire);
    std::shared_ptr<const OceanFFTCollisionAsset> baked;
    uint64 expectedSpectrumHash = 0u;
    {
        std::lock_guard<std::mutex> lock(m_Impl->Mutex);
        baked = m_Impl->BakedFFT;
        expectedSpectrumHash = m_Impl->ExpectedSpectrumHash;
    }
    // The frames from a submit now to the first update that can take its GPU result. The GPU query counts a frame at the
    // first poll after an update, so these frames are updates. Each request that this update queues adds one frame.
    uint64 predictedRoundTrip = 0u;
    if (allowGPU && m_Impl->Feature.IsGPUQueryReady())
    {
        OceanGPUQuery& query = m_Impl->Feature.GetGPUQuery();
        query.MarkProviderUpdate();
        predictedRoundTrip = query.PredictRoundTripFrames();
    }
    for (Impl::Work& item : std::span(work).first(workCount))
    {
        // The item's lists hold the values of a former update until they are reset here.
        std::vector<OceanSurfaceSample>& surface = item.Surface;
        surface.assign(item.Points.size(), OceanSurfaceSample{});
        waveFactors.assign(item.Points.size(), Mathematics::Vector3(1.0f, 1.0f, 1.0f));
        std::vector<OceanCurrentSample>& flow = item.Flow;
        flow.clear();
        OceanQueryStatus status = OceanQueryStatus::Success;
        OceanGPUQueryToken nextGPURequest = item.GPURequest;
        std::vector<OceanSurfaceSample> completedGPU;
        const bool tookGPURequest = !deterministicCpuOnly && item.GPURequest != 0u && m_Impl->Feature.IsGPUQueryReady() &&
                                    m_Impl->Feature.GetGPUQuery().TryTake(item.GPURequest, completedGPU);
        const bool haveCompletedGPU = tookGPURequest && completedGPU.size() == item.Points.size();
        if (tookGPURequest)
            nextGPURequest = 0u;

        const bool hasOcean = m_Impl->Feature.HasOcean();
        // A request that has not returned ends when new points replace its points, when deterministic CPU-only
        // mode disables GPU queries, or when the water leaves. No result of it can serve the batch.
        if (nextGPURequest != 0u && (deterministicCpuOnly || item.HasNewRequest || !hasOcean))
        {
            m_Impl->Feature.GetGPUQuery().Cancel(nextGPURequest);
            nextGPURequest = 0u;
        }
        // A request serves the batch when its result returns before the next submit. A later submit queues when the
        // larger of its last two submit intervals reaches the round trip: the last interval alone predicts the next
        // interval wrongly when the intervals alternate around the round trip.
        const bool firstSubmit = item.LastSubmitUpdate == 0u;
        const uint64 submitInterval = firstSubmit ? 0u : update - item.LastSubmitUpdate;
        const bool queuesGPURequest = item.HasNewRequest &&
                                      (firstSubmit ||
                                       std::max(submitInterval, item.LastSubmitInterval) >= predictedRoundTrip) &&
                                      allowGPU && m_Impl->Feature.IsGPUQueryReady() &&
                                      item.Points.size() <= kMaxOceanGPUQueryPointsPerDispatch;
        if (!hasOcean || mode == OceanCollisionProviderMode::None)
        {
            status = OceanQueryStatus::ProviderUnavailable;
        }
        else if (mode == OceanCollisionProviderMode::BakedFFTCPU)
        {
            if (!allowBaked || !baked)
            {
                status = OceanQueryStatus::ProviderUnavailable;
            }
            else if (!baked->IsCompatible(expectedSpectrumHash) ||
                     (item.MinimumSpatialLength > 0.0f &&
                      baked->GetDesc().SmallestWavelength > item.MinimumSpatialLength))
            {
                status = OceanQueryStatus::AssetMismatch;
            }
            else
            {
                for (size_t i = 0u; i < item.Points.size(); ++i)
                {
                    if (!baked->SampleSurface(item.Points[i], currentTime, surface[i]))
                    {
                        status = OceanQueryStatus::ProviderUnavailable;
                        break;
                    }
                }
            }
        }
        else if (mode == OceanCollisionProviderMode::AnalyticGerstner)
        {
            if (!allowGerstner)
            {
                status = OceanQueryStatus::ProviderUnavailable;
            }
            else
            {
                SampleOceanSurfaceAnalyticBatch(params, item.Points.data(),
                                                static_cast<uint32>(item.Points.size()),
                                                surface.data());
            }
        }
        else if (mode == OceanCollisionProviderMode::GPUQueries && !deterministicCpuOnly)
        {
            if (!allowGPU || !m_Impl->Feature.IsGPUQueryReady())
            {
                status = OceanQueryStatus::ProviderUnavailable;
            }
            else if (haveCompletedGPU)
            {
                surface = std::move(completedGPU);
            }
            else if (item.Points.size() > kMaxOceanGPUQueryPointsPerDispatch)
            {
                status = OceanQueryStatus::CapacityExceeded;
            }
            else
            {
                status = OceanQueryStatus::NotReady;
            }
            if (queuesGPURequest)
                nextGPURequest = m_Impl->Feature.GetGPUQuery().Enqueue(
                    item.Points.data(), static_cast<uint32>(item.Points.size()),
                    item.MinimumSpatialLength);
        }
        else // Auto: newest GPU result, compatible bake, deterministic Gerstner.
        {
            if (haveCompletedGPU)
            {
                surface = std::move(completedGPU);
            }
            const bool bakedCompatible = allowBaked && baked &&
                baked->IsCompatible(expectedSpectrumHash) &&
                (item.MinimumSpatialLength <= 0.0f ||
                 baked->GetDesc().SmallestWavelength <= item.MinimumSpatialLength);
            for (size_t i = 0u; i < surface.size(); ++i)
            {
                if (IsGPUCollisionSample(surface[i]))
                    continue;
                if (bakedCompatible &&
                    baked->SampleSurface(item.Points[i], currentTime, surface[i]))
                {
                    continue;
                }
                if (allowGerstner)
                {
                    // The feature's sample layers water bodies and typed shape inputs on the
                    // analytic waves, or reads the baked height field. Only a consumed GPU
                    // result counts as a GPU sample, so a GPU source here falls back to analytic.
                    surface[i] = m_Impl->Feature.SampleSurfaceWithWaveFactor(item.Points[i], waveFactors[i]);
                    if (surface[i].Valid && IsGPUCollisionSample(surface[i]))
                    {
                        surface[i] = SampleOceanSurfaceAnalytic(params, item.Points[i]);
                    }
                }
                if (!surface[i].Valid)
                    status = OceanQueryStatus::ProviderUnavailable;
            }
            if (queuesGPURequest)
                nextGPURequest = m_Impl->Feature.GetGPUQuery().Enqueue(
                    item.Points.data(), static_cast<uint32>(item.Points.size()),
                    item.MinimumSpatialLength);
        }
        if (queuesGPURequest && nextGPURequest != 0u)
            ++predictedRoundTrip;

        if (OceanQuerySucceeded(status) &&
            OceanQueryHasField(item.Fields, OceanQueryField::Velocity))
        {
            FillWaterVelocities(surface, waveFactors, item.Points, params, timeRate,
                                item.ReadbackHistory);
        }
        else if (OceanQuerySucceeded(status))
        {
            item.ReadbackHistory.Points.clear();
        }

        if (OceanQuerySucceeded(status) &&
            OceanQueryHasField(item.Fields, OceanQueryField::Flow))
        {
            flow.resize(item.Points.size());
            for (size_t i = 0u; i < item.Points.size(); ++i)
                flow[i] = m_Impl->Feature.SampleFlow(item.Points[i]);
        }

        std::lock_guard<std::mutex> lock(m_Impl->Mutex);
        const auto found = m_Impl->Batches.find(item.Handle);
        if (found == m_Impl->Batches.end())
        {
            // The batch was removed: no batch waits for its request. A kept item holds no history of a batch
            // after the update.
            if (nextGPURequest != 0u)
                m_Impl->Feature.GetGPUQuery().Cancel(nextGPURequest);
            item.ReadbackHistory.Points.clear();
            continue;
        }
        Impl::Batch& batch = found->second;
        if (nextGPURequest != item.GPURequest)
            batch.GPURequest = nextGPURequest;
        if (item.HasNewRequest)
        {
            batch.LastSubmitInterval = submitInterval;
            batch.LastSubmitUpdate = update;
            ++batch.SubmitsSinceResult;
        }
        batch.Status = status;
        batch.ReadbackHistory = std::move(item.ReadbackHistory);
        if (OceanQuerySucceeded(status))
        {
            // The batch takes the new lists. The item keeps the former lists for their capacity.
            batch.Surface.swap(surface);
            batch.Flow.swap(flow);
            batch.CompletedStatus = status;
            batch.SubmitsSinceResult = 0u;
            batch.HasCompleted = true;
        }
        else if (status != OceanQueryStatus::NotReady || batch.SubmitsSinceResult > kMaxLaterSubmitsOfAResult)
        {
            // A failed query keeps no former result, and a query that stays not ready keeps none of a place that
            // its owner left.
            batch.HasCompleted = false;
            batch.ReadbackHistory.Points.clear();
        }
    }
    if (ownsKeptStorage)
        m_Impl->UpdateStorageClaimed.store(false, std::memory_order_release);
}

bool OceanFeatureCollisionProvider::Cancel(OceanCollisionQueryHandle handle)
{
    std::lock_guard<std::mutex> lock(m_Impl->Mutex);
    const auto found = m_Impl->Batches.find(handle);
    if (found == m_Impl->Batches.end())
        return false;
    if (found->second.GPURequest != 0u)
        m_Impl->Feature.GetGPUQuery().Cancel(found->second.GPURequest);
    m_Impl->OwnerHandles.erase(found->second.Owner);
    m_Impl->Batches.erase(found);
    return true;
}

void OceanFeatureCollisionProvider::Clear()
{
    std::lock_guard<std::mutex> lock(m_Impl->Mutex);
    for (const auto& [handle, batch] : m_Impl->Batches)
    {
        if (batch.GPURequest != 0u)
            m_Impl->Feature.GetGPUQuery().Cancel(batch.GPURequest);
    }
    m_Impl->Batches.clear();
    m_Impl->OwnerHandles.clear();
}

} // namespace GameEngine::Ocean

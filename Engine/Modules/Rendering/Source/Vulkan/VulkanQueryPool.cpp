/**
 * @file VulkanQueryPool.cpp
 * @brief Vulkan implementation of GPU query system for performance profiling
 */

#include "VulkanQueryPool.h"

#include "Logger/Logger.h"
#include "VulkanCommandList.h"

#include <algorithm>
#include <cstring>
#include <utility>

namespace GameEngine {
namespace Rendering {

    VulkanQueryPool::TimestampSupport VulkanQueryPool::TimestampSupport::FromQueueFamilies(
        std::span<const VkQueueFamilyProperties> queueFamilies, double periodNs)
    {
        TimestampSupport support;
        support.PeriodNs = periodNs;
        support.QueueFamilyValidBits.reserve(queueFamilies.size());
        for (const VkQueueFamilyProperties& family : queueFamilies)
            support.QueueFamilyValidBits.push_back(family.timestampValidBits);
        return support;
    }

    bool VulkanQueryPool::TimestampSupport::AnyFamilySupported() const
    {
        if (!(PeriodNs > 0.0))
            return false;
        return std::any_of(QueueFamilyValidBits.begin(), QueueFamilyValidBits.end(),
                           [](uint32_t validBits) { return validBits > 0; });
    }

    bool VulkanQueryPool::TimestampSupport::SupportsQueueFamily(uint32_t queueFamilyIndex) const
    {
        return (PeriodNs > 0.0) && (ValidBitsForQueueFamily(queueFamilyIndex) > 0);
    }

    uint32_t VulkanQueryPool::TimestampSupport::ValidBitsForQueueFamily(uint32_t queueFamilyIndex) const
    {
        if (queueFamilyIndex >= QueueFamilyValidBits.size())
            return 0;
        return QueueFamilyValidBits[queueFamilyIndex];
    }

    namespace
    {
        uint64_t DifferenceTicksForValidBits(uint64_t beginTick, uint64_t endTick, uint32_t validBits)
        {
            if (validBits == 0)
                return 0;
            if (validBits >= 64)
                return endTick - beginTick;
            const uint64_t mask = (uint64_t{1} << validBits) - 1;
            return (endTick - beginTick) & mask;
        }
    } // namespace

    bool VulkanQueryPool::TimestampSupport::TrySpanTicks(uint64_t beginTick, uint64_t endTick,
                                                         uint32_t queueFamilyIndex, uint64_t& outTicks) const
    {
        if (!SupportsQueueFamily(queueFamilyIndex))
            return false;
        return TrySpanTicksForValidBits(beginTick, endTick, ValidBitsForQueueFamily(queueFamilyIndex), outTicks);
    }

    bool VulkanQueryPool::TimestampSupport::TrySpanTicksForValidBits(uint64_t beginTick, uint64_t endTick,
                                                                     uint32_t validBits, uint64_t& outTicks)
    {
        if (validBits == 0)
            return false;
        const uint64_t delta = DifferenceTicksForValidBits(beginTick, endTick, validBits);
        const uint64_t halfRange = uint64_t{1} << (std::min(validBits, 64u) - 1u);
        if (delta > halfRange)
            return false;
        outTicks = delta;
        return true;
    }

    VulkanQueryPool::VulkanQueryPool(VkDevice device, VkPhysicalDevice physicalDevice,
                                     TimestampSupport timestampSupport, const Config& config)
        : m_Device(device)
        , m_PhysicalDevice(physicalDevice)
        , m_Config(config)
        , m_FramesInFlight(config.FramesInFlight)
        , m_TimestampSupport(std::move(timestampSupport))
    {
        // Initialize per-frame query tracking
        m_TimestampQueries.resize(m_FramesInFlight);
        m_OcclusionQueries.resize(m_FramesInFlight);
        m_PipelineStatsQueries.resize(m_FramesInFlight);
        m_CachedTimestampValues.resize(m_FramesInFlight);
        m_CachedTimestampQueueFamilies.resize(m_FramesInFlight);
        m_CachedTimestampValuesValid.assign(m_FramesInFlight, false);
        m_CachedPipelineStatsValues.resize(m_FramesInFlight);

        for (uint32_t frameSlot = 0; frameSlot < m_FramesInFlight; ++frameSlot) {
            m_TimestampQueries[frameSlot].reserve(m_Config.MaxTimestampQueries);
            m_OcclusionQueries[frameSlot].reserve(m_Config.MaxOcclusionQueries);
            m_PipelineStatsQueries[frameSlot].reserve(m_Config.MaxPipelineStatsQueries);
        }
    }

    VulkanQueryPool::~VulkanQueryPool() {
        Shutdown();
    }

    bool VulkanQueryPool::Initialize() {


        // Check device support for different query types
        if (!CheckQuerySupport()) {
            Logger::Log::Error("QueryPool: failed to check query support");
            return false;
        }

        // Create query pools
        if (!CreateQueryPools()) {
            Logger::Log::Error("QueryPool: failed to create query pools");
            return false;
        }





        return true;
    }

    void VulkanQueryPool::Shutdown() {
        DestroyQueryPools();
    }

    void VulkanQueryPool::BeginFrame(uint32_t frameIndex) {
        if (frameIndex >= m_FramesInFlight)
            frameIndex %= m_FramesInFlight;
        // Read completed timestamps for the slot we are about to reuse. The caller
        // must have already waited this slot's fence, so the read does not stall. A
        // query that never executed still reads VK_NOT_READY, and the slot loses its samples.
        CollectResults(frameIndex);

        m_CurrentFrame = frameIndex;

        // Reset query counters for current frame
        m_CurrentTimestampQuery = 0;
        m_CurrentOcclusionQuery = 0;
        m_CurrentPipelineStatsQuery = 0;

        // Clear query info for current frame (track high-water to avoid churn)
        auto& ts = m_TimestampQueries[m_CurrentFrame];
        m_MaxTimestampQueriesSeen = std::max(m_MaxTimestampQueriesSeen, (uint32_t)ts.size());
        ts.clear();
        const uint32_t tsTarget = std::max(m_Config.MaxTimestampQueries, m_MaxTimestampQueriesSeen);
        if (ts.capacity() < tsTarget)
            ts.reserve(tsTarget);

        auto& occ = m_OcclusionQueries[m_CurrentFrame];
        m_MaxOcclusionQueriesSeen = std::max(m_MaxOcclusionQueriesSeen, (uint32_t)occ.size());
        occ.clear();
        const uint32_t occTarget = std::max(m_Config.MaxOcclusionQueries, m_MaxOcclusionQueriesSeen);
        if (occ.capacity() < occTarget)
            occ.reserve(occTarget);

        auto& ps = m_PipelineStatsQueries[m_CurrentFrame];
        m_MaxPipelineStatsQueriesSeen = std::max(m_MaxPipelineStatsQueriesSeen, (uint32_t)ps.size());
        ps.clear();
        const uint32_t psTarget = std::max(m_Config.MaxPipelineStatsQueries, m_MaxPipelineStatsQueriesSeen);
        if (ps.capacity() < psTarget)
            ps.reserve(psTarget);

        // Keep the cached values populated by CollectResults() above — RenderGraph
        // reads them in BeginFrame() before this slot is recorded again. The first
        // timestamp and the first statistics query of the frame clear their cache.

        // Prefer host reset after the fence wait. Devices without hostQueryReset use
        // the command-buffer fallback in ResetQueries().
        if (m_Config.SupportsHostQueryReset)
            ResetTimestampPoolSlice(m_CurrentFrame);
    }

    void VulkanQueryPool::InvalidateCachedTimestampResults(uint32_t frameIndex) {
        if (frameIndex >= m_FramesInFlight)
            return;

        m_CachedTimestampValuesValid[frameIndex] = false;
        m_CachedTimestampValues[frameIndex].clear();
        m_CachedTimestampQueueFamilies[frameIndex].clear();
    }

    void VulkanQueryPool::ResetTimestampPoolSlice(uint32_t frameIndex) {
        if (frameIndex >= m_FramesInFlight)
            return;

        if (m_TimestampSupported && m_TimestampPool != VK_NULL_HANDLE) {
            const uint32_t frameOffset = frameIndex * m_Config.MaxTimestampQueries;
            vkResetQueryPool(m_Device, m_TimestampPool, frameOffset, m_Config.MaxTimestampQueries);
        }

        if (m_OcclusionSupported && m_OcclusionPool != VK_NULL_HANDLE) {
            const uint32_t frameOffset = frameIndex * m_Config.MaxOcclusionQueries;
            vkResetQueryPool(m_Device, m_OcclusionPool, frameOffset, m_Config.MaxOcclusionQueries);
        }

        if (m_PipelineStatsSupported && m_PipelineStatsPool != VK_NULL_HANDLE) {
            const uint32_t frameOffset = frameIndex * m_Config.MaxPipelineStatsQueries;
            vkResetQueryPool(m_Device, m_PipelineStatsPool, frameOffset, m_Config.MaxPipelineStatsQueries);
        }
    }

    void VulkanQueryPool::EndFrame() {
        // Results are read in BeginFrame() after the slot's fence wait.
    }

    bool VulkanQueryPool::SupportsTimestamps(const CommandList* commandList) const {
        if (!m_TimestampSupported || m_TimestampPool == VK_NULL_HANDLE || !commandList)
            return false;

        const auto* vkCommandList = static_cast<const VulkanCommandList*>(commandList);
        return m_TimestampSupport.SupportsQueueFamily(vkCommandList->GetQueueFamilyIndex());
    }

    uint32_t VulkanQueryPool::WriteTimestamp(CommandList* commandList, TimestampPoint,
                                             const std::string& name) {
        if (!commandList)
            return UINT32_MAX;

        auto* vkCommandList = static_cast<VulkanCommandList*>(commandList);
        if (!vkCommandList->IsRecording())
            return UINT32_MAX;

        return WriteTimestampRaw(vkCommandList->GetVkCommandBuffer(),
                                 vkCommandList->GetQueueFamilyIndex(), name);
    }

    uint32_t VulkanQueryPool::ReserveTimestamp(const CommandList* commandList) {
        if (!commandList)
            return UINT32_MAX;
        const auto* vkCommandList = static_cast<const VulkanCommandList*>(commandList);
        return TakeTimestampQuery(vkCommandList->GetQueueFamilyIndex(), {});
    }

    void VulkanQueryPool::WriteReservedTimestamp(CommandList* commandList, uint32_t queryIndex) {
        if (!commandList || queryIndex == UINT32_MAX || m_TimestampPool == VK_NULL_HANDLE)
            return;
        auto* vkCommandList = static_cast<VulkanCommandList*>(commandList);
        if (!vkCommandList->IsRecording())
            return;
        vkCmdWriteTimestamp(vkCommandList->GetVkCommandBuffer(), VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                            m_TimestampPool, queryIndex);
    }

    uint32_t VulkanQueryPool::WriteTimestampRaw(VkCommandBuffer commandBuffer, uint32_t queueFamilyIndex,
                                                const std::string& name) {
        if (commandBuffer == VK_NULL_HANDLE)
            return UINT32_MAX;

        const uint32_t queryIndex = TakeTimestampQuery(queueFamilyIndex, name);
        if (queryIndex == UINT32_MAX)
            return UINT32_MAX;

        vkCmdWriteTimestamp(commandBuffer, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                            m_TimestampPool, queryIndex);
        return queryIndex;
    }

    uint32_t VulkanQueryPool::TakeTimestampQuery(uint32_t queueFamilyIndex, const std::string& name) {
        if (!m_TimestampSupported || m_TimestampPool == VK_NULL_HANDLE)
            return UINT32_MAX;

        if (!m_TimestampSupport.SupportsQueueFamily(queueFamilyIndex))
            return UINT32_MAX;

        if (m_CurrentTimestampQuery >= m_Config.MaxTimestampQueries)
            return UINT32_MAX;

        if (m_CurrentTimestampQuery == 0)
            InvalidateCachedTimestampResults(m_CurrentFrame);

        const uint32_t queryIndex = GetFrameQueryIndex(m_CurrentTimestampQuery, m_Config.MaxTimestampQueries);

        QueryInfo info;
        info.NameId = name.empty() ? 0 : HashStringId(name);
        info.Type = QueryType::Timestamp;
        info.FrameIndex = m_CurrentFrame;
        info.QueueFamilyIndex = queueFamilyIndex;
        info.Active = true;

        m_TimestampQueries[m_CurrentFrame].push_back(info);
        ++m_CurrentTimestampQuery;
        return queryIndex;
    }

    bool VulkanQueryPool::GetTimestampSpanTicks(uint32_t beginQuery, uint32_t endQuery,
                                                uint64_t& outTicks) const {
        if (!m_TimestampSupported || m_TimestampPool == VK_NULL_HANDLE ||
            beginQuery == UINT32_MAX || endQuery == UINT32_MAX)
            return false;

        const uint32_t beginFrame = beginQuery / m_Config.MaxTimestampQueries;
        const uint32_t endFrame = endQuery / m_Config.MaxTimestampQueries;
        if (beginFrame != endFrame || beginFrame >= m_FramesInFlight)
            return false;

        const uint32_t beginIndex = beginQuery % m_Config.MaxTimestampQueries;
        const uint32_t endIndex = endQuery % m_Config.MaxTimestampQueries;

        if (m_CachedTimestampValuesValid[beginFrame]) {
            const auto& cachedValues = m_CachedTimestampValues[beginFrame];
            const auto& cachedFamilies = m_CachedTimestampQueueFamilies[beginFrame];
            if (beginIndex >= cachedValues.size() || endIndex >= cachedValues.size() ||
                beginIndex >= cachedFamilies.size() || endIndex >= cachedFamilies.size())
                return false;

            const uint32_t queueFamilyIndex = cachedFamilies[beginIndex];
            if (queueFamilyIndex != cachedFamilies[endIndex])
                return false;

            return m_TimestampSupport.TrySpanTicks(cachedValues[beginIndex], cachedValues[endIndex],
                                                   queueFamilyIndex, outTicks);
        }

        const auto& frameQueries = m_TimestampQueries[beginFrame];
        if (beginIndex >= frameQueries.size() || endIndex >= frameQueries.size())
            return false;

        const uint32_t queueFamilyIndex = frameQueries[beginIndex].QueueFamilyIndex;
        if (queueFamilyIndex != frameQueries[endIndex].QueueFamilyIndex ||
            !m_TimestampSupport.SupportsQueueFamily(queueFamilyIndex))
            return false;

        uint64_t beginTick = 0;
        uint64_t endTick = 0;
        const VkResult beginResult = vkGetQueryPoolResults(
            m_Device, m_TimestampPool, beginQuery, 1, sizeof(beginTick), &beginTick,
            sizeof(uint64_t), VK_QUERY_RESULT_64_BIT);
        const VkResult endResult = vkGetQueryPoolResults(
            m_Device, m_TimestampPool, endQuery, 1, sizeof(endTick), &endTick,
            sizeof(uint64_t), VK_QUERY_RESULT_64_BIT);
        if (beginResult != VK_SUCCESS || endResult != VK_SUCCESS)
            return false;

        return m_TimestampSupport.TrySpanTicks(beginTick, endTick, queueFamilyIndex, outTicks);
    }

    uint32_t VulkanQueryPool::BeginOcclusionQuery(CommandList* commandList, const std::string& name) {
        if (!m_OcclusionSupported || m_OcclusionPool == VK_NULL_HANDLE || !commandList) {
            return UINT32_MAX;
        }

        if (m_CurrentOcclusionQuery >= m_Config.MaxOcclusionQueries) {
            return UINT32_MAX;
        }
        uint32_t queryIndex = GetFrameQueryIndex(m_CurrentOcclusionQuery, m_Config.MaxOcclusionQueries);

        // Begin occlusion query (only if command buffer is valid and recording)
        VulkanCommandList* vkCL = dynamic_cast<VulkanCommandList*>(commandList);
        if (!vkCL || !vkCL->IsRecording()) {
            return UINT32_MAX;
        }
        VkCommandBuffer commandBuffer = vkCL->GetVkCommandBuffer();
        if (commandBuffer == VK_NULL_HANDLE) {
            return UINT32_MAX;
        }

        vkCmdBeginQuery(commandBuffer, m_OcclusionPool, queryIndex, 0);

        // Track query info
        QueryInfo info;
        info.NameId = name.empty() ? 0 : HashStringId(name);
        info.Type = QueryType::Occlusion;
        info.FrameIndex = m_CurrentFrame;
        info.Active = true;

        m_OcclusionQueries[m_CurrentFrame].push_back(info);
        return m_CurrentOcclusionQuery++;
    }

    void VulkanQueryPool::EndOcclusionQuery(CommandList* commandList, uint32_t queryIndex) {
        if (!m_OcclusionSupported || m_OcclusionPool == VK_NULL_HANDLE || queryIndex == UINT32_MAX || !commandList) {
            return;
        }

        uint32_t frameQueryIndex = GetFrameQueryIndex(queryIndex, m_Config.MaxOcclusionQueries);
        VulkanCommandList* vkCL = dynamic_cast<VulkanCommandList*>(commandList);
        if (!vkCL || !vkCL->IsRecording()) {
            return;
        }
        VkCommandBuffer commandBuffer = vkCL->GetVkCommandBuffer();
        if (commandBuffer == VK_NULL_HANDLE) {
            return;
        }

        vkCmdEndQuery(commandBuffer, m_OcclusionPool, frameQueryIndex);
    }

    uint32_t VulkanQueryPool::BeginPipelineStats(CommandList* commandList, const std::string& name) {
        if (!m_PipelineStatsSupported || m_PipelineStatsPool == VK_NULL_HANDLE || !commandList) {
            return UINT32_MAX;
        }

        if (m_CurrentPipelineStatsQuery >= m_Config.MaxPipelineStatsQueries) {
            return UINT32_MAX;
        }
        if (m_CurrentPipelineStatsQuery == 0) {
            m_CachedPipelineStatsValues[m_CurrentFrame].clear();
        }
        uint32_t queryIndex = GetFrameQueryIndex(m_CurrentPipelineStatsQuery, m_Config.MaxPipelineStatsQueries);

        // Begin pipeline statistics query (only if command buffer is valid and recording)
        VulkanCommandList* vkCL = dynamic_cast<VulkanCommandList*>(commandList);
        if (!vkCL || !vkCL->IsRecording()) {
            return UINT32_MAX;
        }
        VkCommandBuffer commandBuffer = vkCL->GetVkCommandBuffer();
        if (commandBuffer == VK_NULL_HANDLE) {
            return UINT32_MAX;
        }

        vkCmdBeginQuery(commandBuffer, m_PipelineStatsPool, queryIndex, 0);

        // Track query info
        QueryInfo info;
        info.NameId = name.empty() ? 0 : HashStringId(name);
        info.Type = QueryType::PipelineStats;
        info.FrameIndex = m_CurrentFrame;
        info.Active = true;

        m_PipelineStatsQueries[m_CurrentFrame].push_back(info);
        ++m_CurrentPipelineStatsQuery;
        // The frame-global index, like WriteTimestamp, so the result is found after the frame moves on.
        return queryIndex;
    }

    void VulkanQueryPool::EndPipelineStats(CommandList* commandList, uint32_t queryIndex) {
        if (!m_PipelineStatsSupported || m_PipelineStatsPool == VK_NULL_HANDLE || queryIndex == UINT32_MAX || !commandList) {
            return;
        }

        VulkanCommandList* vkCL = dynamic_cast<VulkanCommandList*>(commandList);
        if (!vkCL || !vkCL->IsRecording()) {
            return;
        }
        VkCommandBuffer commandBuffer = vkCL->GetVkCommandBuffer();
        if (commandBuffer == VK_NULL_HANDLE) {
            return;
        }

        vkCmdEndQuery(commandBuffer, m_PipelineStatsPool, queryIndex);
    }



    double VulkanQueryPool::TimestampToMs(uint64_t timestamp) const {
        return (static_cast<double>(timestamp) * m_TimestampSupport.PeriodNs) / 1000000.0; // Convert ns to ms
    }

    std::vector<QueryResult> VulkanQueryPool::GetAllTimestampResults() const {
        std::vector<QueryResult> results;
        // Implementation would collect all available timestamp results
        return results;
    }

    void VulkanQueryPool::ResetQueries(CommandList* commandList) {
        if (m_Config.SupportsHostQueryReset) {
            // Query slices were reset on the host in BeginFrame() after the
            // per-frame fence signaled.
            return;
        }
        if (!commandList) {
            return;
        }

        auto* vkCL = dynamic_cast<VulkanCommandList*>(commandList);
        if (!vkCL || !vkCL->IsRecording()) {
            return;
        }
        VkCommandBuffer commandBuffer = vkCL->GetVkCommandBuffer();
        if (commandBuffer == VK_NULL_HANDLE) {
            return;
        }

        uint32_t frameOffset = m_CurrentFrame * m_Config.MaxTimestampQueries;

        if (m_TimestampSupported && m_TimestampPool != VK_NULL_HANDLE) {
            vkCmdResetQueryPool(commandBuffer, m_TimestampPool, frameOffset, m_Config.MaxTimestampQueries);
            m_CurrentTimestampQuery = 0;
        }

        if (m_OcclusionSupported && m_OcclusionPool != VK_NULL_HANDLE) {
            frameOffset = m_CurrentFrame * m_Config.MaxOcclusionQueries;
            vkCmdResetQueryPool(commandBuffer, m_OcclusionPool, frameOffset, m_Config.MaxOcclusionQueries);
            m_CurrentOcclusionQuery = 0;
        }

        if (m_PipelineStatsSupported && m_PipelineStatsPool != VK_NULL_HANDLE) {
            frameOffset = m_CurrentFrame * m_Config.MaxPipelineStatsQueries;
            vkCmdResetQueryPool(commandBuffer, m_PipelineStatsPool, frameOffset, m_Config.MaxPipelineStatsQueries);
            m_CurrentPipelineStatsQuery = 0;
        }
    }

    bool VulkanQueryPool::IsValid() const {
        return (m_TimestampSupported && m_TimestampPool != VK_NULL_HANDLE) ||
               (m_OcclusionSupported && m_OcclusionPool != VK_NULL_HANDLE) ||
               (m_PipelineStatsSupported && m_PipelineStatsPool != VK_NULL_HANDLE);
    }

    void VulkanQueryPool::DebugPrintResults() const {
        // Quiet mode: no stdout debug dump in release/CI runs
    }

    bool VulkanQueryPool::CreateQueryPools() {
        bool success = true;

        // Create timestamp query pool
        if (m_TimestampSupported) {
            VkQueryPoolCreateInfo timestampPoolInfo{};
            timestampPoolInfo.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO;
            timestampPoolInfo.queryType = VK_QUERY_TYPE_TIMESTAMP;
            timestampPoolInfo.queryCount = m_Config.MaxTimestampQueries * m_FramesInFlight;

            VkResult result = vkCreateQueryPool(m_Device, &timestampPoolInfo, nullptr, &m_TimestampPool);
            if (result != VK_SUCCESS) {
                Logger::Log::Error("QueryPool: failed to create the timestamp query pool: {}", static_cast<int>(result));
                success = false;
            }
        }

        // Create occlusion query pool
        if (m_OcclusionSupported) {
            VkQueryPoolCreateInfo occlusionPoolInfo{};
            occlusionPoolInfo.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO;
            occlusionPoolInfo.queryType = VK_QUERY_TYPE_OCCLUSION;
            occlusionPoolInfo.queryCount = m_Config.MaxOcclusionQueries * m_FramesInFlight;

            VkResult result = vkCreateQueryPool(m_Device, &occlusionPoolInfo, nullptr, &m_OcclusionPool);
            if (result != VK_SUCCESS) {
                Logger::Log::Error("QueryPool: failed to create the occlusion query pool: {}", static_cast<int>(result));
                success = false;
            }
        }

        // Create pipeline statistics query pool
        if (m_PipelineStatsSupported) {
            VkQueryPoolCreateInfo pipelineStatsPoolInfo{};
            pipelineStatsPoolInfo.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO;
            pipelineStatsPoolInfo.queryType = VK_QUERY_TYPE_PIPELINE_STATISTICS;
            pipelineStatsPoolInfo.queryCount = m_Config.MaxPipelineStatsQueries * m_FramesInFlight;
            pipelineStatsPoolInfo.pipelineStatistics =
                VK_QUERY_PIPELINE_STATISTIC_INPUT_ASSEMBLY_VERTICES_BIT |
                VK_QUERY_PIPELINE_STATISTIC_INPUT_ASSEMBLY_PRIMITIVES_BIT |
                VK_QUERY_PIPELINE_STATISTIC_VERTEX_SHADER_INVOCATIONS_BIT |
                VK_QUERY_PIPELINE_STATISTIC_CLIPPING_INVOCATIONS_BIT |
                VK_QUERY_PIPELINE_STATISTIC_CLIPPING_PRIMITIVES_BIT |
                VK_QUERY_PIPELINE_STATISTIC_FRAGMENT_SHADER_INVOCATIONS_BIT |
                VK_QUERY_PIPELINE_STATISTIC_COMPUTE_SHADER_INVOCATIONS_BIT;

            VkResult result = vkCreateQueryPool(m_Device, &pipelineStatsPoolInfo, nullptr, &m_PipelineStatsPool);
            if (result != VK_SUCCESS) {
                Logger::Log::Error("QueryPool: failed to create the pipeline statistics query pool: {}",
                                   static_cast<int>(result));
                success = false;
            }
        }

        return success;
    }

    void VulkanQueryPool::DestroyQueryPools() {
        if (m_TimestampPool != VK_NULL_HANDLE) {
            vkDestroyQueryPool(m_Device, m_TimestampPool, nullptr);
            m_TimestampPool = VK_NULL_HANDLE;
        }

        if (m_OcclusionPool != VK_NULL_HANDLE) {
            vkDestroyQueryPool(m_Device, m_OcclusionPool, nullptr);
            m_OcclusionPool = VK_NULL_HANDLE;
        }

        if (m_PipelineStatsPool != VK_NULL_HANDLE) {
            vkDestroyQueryPool(m_Device, m_PipelineStatsPool, nullptr);
            m_PipelineStatsPool = VK_NULL_HANDLE;
        }
    }

    bool VulkanQueryPool::CheckQuerySupport() {
        m_TimestampSupported = m_TimestampSupport.AnyFamilySupported();
        m_OcclusionSupported = true;
        m_PipelineStatsSupported = true;

        VkPhysicalDeviceFeatures deviceFeatures{};
        vkGetPhysicalDeviceFeatures(m_PhysicalDevice, &deviceFeatures);

        if (!deviceFeatures.occlusionQueryPrecise) {
            m_OcclusionSupported = false;
        }

        if (!deviceFeatures.pipelineStatisticsQuery) {
            m_PipelineStatsSupported = false;
        }

        return true;
    }

    void VulkanQueryPool::CollectResults(uint32_t frameIndex) {
        if (frameIndex >= m_FramesInFlight)
            return;

        if (m_TimestampSupported && !m_TimestampQueries[frameIndex].empty()) {
            const auto& frameQueries = m_TimestampQueries[frameIndex];
            auto& timestampResults = m_CachedTimestampValues[frameIndex];
            timestampResults.resize(frameQueries.size());
            const uint32_t frameOffset = frameIndex * m_Config.MaxTimestampQueries;

            // No wait bit: a query that never executed makes the read VK_NOT_READY instead of
            // blocking. The slot then has no cache, and its queries read as unavailable this frame.
            const VkResult result = vkGetQueryPoolResults(
                m_Device, m_TimestampPool, frameOffset,
                static_cast<uint32_t>(timestampResults.size()),
                timestampResults.size() * sizeof(uint64_t), timestampResults.data(),
                sizeof(uint64_t), VK_QUERY_RESULT_64_BIT);

            if (result == VK_SUCCESS) {
                auto& cachedFamilies = m_CachedTimestampQueueFamilies[frameIndex];
                cachedFamilies.resize(frameQueries.size());
                for (size_t querySlot = 0; querySlot < frameQueries.size(); ++querySlot)
                    cachedFamilies[querySlot] = frameQueries[querySlot].QueueFamilyIndex;
                m_CachedTimestampValuesValid[frameIndex] = true;
            } else {
                InvalidateCachedTimestampResults(frameIndex);
                if (result == VK_NOT_READY && !m_ReportedUnavailableSlot) {
                    // The fence was waited, so a recorded query never executed: a list that was not
                    // submitted, or a GPU fault.
                    m_ReportedUnavailableSlot = true;
                    Logger::Log::Warning("QueryPool: a recorded timestamp query of frame slot {} never executed; "
                                         "the slot's GPU timings read as unavailable",
                                         frameIndex);
                }
            }
        }

        CollectPipelineStatsResults(frameIndex);
    }

    void VulkanQueryPool::CollectPipelineStatsResults(uint32_t frameIndex) {
        auto& values = m_CachedPipelineStatsValues[frameIndex];
        values.clear();
        const auto queryCount = static_cast<uint32_t>(m_PipelineStatsQueries[frameIndex].size());
        if (!m_PipelineStatsSupported || queryCount == 0)
            return;

        // No wait bit: a query that never executed reads unavailable instead of blocking.
        values.resize(static_cast<size_t>(queryCount) * kPipelineStatsResultWords);
        constexpr VkDeviceSize kStride = kPipelineStatsResultWords * sizeof(uint64_t);
        const VkResult result = vkGetQueryPoolResults(
            m_Device, m_PipelineStatsPool, frameIndex * m_Config.MaxPipelineStatsQueries, queryCount,
            values.size() * sizeof(uint64_t), values.data(), kStride,
            VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WITH_AVAILABILITY_BIT);
        if (result != VK_SUCCESS && result != VK_NOT_READY) {
            Logger::Log::Warning("QueryPool: pipeline statistics readback failed: {}", static_cast<int>(result));
            values.clear();
        }
    }

    uint32_t VulkanQueryPool::GetFrameQueryIndex(uint32_t baseIndex, uint32_t perFrameMax) const {
        return m_CurrentFrame * perFrameMax + baseIndex;
    }

    VkCommandBuffer VulkanQueryPool::GetVkCommandBuffer(CommandList* commandList) const {
        // Cast to VulkanCommandList to get the underlying VkCommandBuffer
        auto* vulkanCommandList = static_cast<VulkanCommandList*>(commandList);
        return vulkanCommandList->GetVkCommandBuffer();
    }

    // Missing interface methods implementation
    bool VulkanQueryPool::GetTimestampResult(uint32_t queryIndex, QueryResult& outResult) {
        outResult = QueryResult{};
        outResult.Type = QueryType::Timestamp;

        if (!m_TimestampSupported || m_TimestampPool == VK_NULL_HANDLE || queryIndex == UINT32_MAX) {
            return false;
        }

        // Fast-path: if this query belongs to a cached completed frame slice, serve it from cache.
        const uint32_t frame = queryIndex / m_Config.MaxTimestampQueries;
        const uint32_t idxInFrame = queryIndex % m_Config.MaxTimestampQueries;
        if (frame < m_FramesInFlight && m_CachedTimestampValuesValid[frame])
        {
            const auto& cached = m_CachedTimestampValues[frame];
            if (idxInFrame < cached.size())
            {
                outResult.Value = cached[idxInFrame];
                outResult.Available = true;
                return true;
            }
        }

        // Query one timestamp (non-blocking; returns VK_NOT_READY until available).
        uint64_t timestamp = 0;
        VkResult result = vkGetQueryPoolResults(
            m_Device,
            m_TimestampPool,
            queryIndex,
            1,
            sizeof(timestamp),
            &timestamp,
            sizeof(uint64_t),
            VK_QUERY_RESULT_64_BIT);

        if (result != VK_SUCCESS) {
            outResult.Available = false;
            return false;
        }

        outResult.Value = timestamp;
        outResult.Available = true;
        return true;
    }

    bool VulkanQueryPool::GetOcclusionResult(uint32_t queryIndex, QueryResult& outResult) {
        // Implementation would retrieve occlusion query result
        outResult.Available = false;
        return false;
    }

    bool VulkanQueryPool::GetPipelineStatsResult(uint32_t queryIndex, PipelineStatistics& outStatistics) const {
        outStatistics = PipelineStatistics{};
        if (queryIndex == UINT32_MAX)
            return false;
        const uint32_t frame = queryIndex / m_Config.MaxPipelineStatsQueries;
        const uint32_t indexInFrame = queryIndex % m_Config.MaxPipelineStatsQueries;
        if (frame >= m_FramesInFlight)
            return false;
        const auto& values = m_CachedPipelineStatsValues[frame];
        const size_t first = static_cast<size_t>(indexInFrame) * kPipelineStatsResultWords;
        if (first + kPipelineStatsResultWords > values.size())
            return false;
        const uint64_t* words = values.data() + first;
        if (words[kPipelineStatsResultWords - 1] == 0) // the availability word
            return false;
        outStatistics.InputAssemblyVertices = words[0];
        outStatistics.InputAssemblyPrimitives = words[1];
        outStatistics.VertexShaderInvocations = words[2];
        outStatistics.ClippingInvocations = words[3];
        outStatistics.ClippingPrimitives = words[4];
        outStatistics.FragmentShaderInvocations = words[5];
        outStatistics.ComputeShaderInvocations = words[6];
        return true;
    }

    double VulkanQueryPool::GetTimestampPeriod() const {
        return m_TimestampSupport.PeriodNs;
    }

} // namespace Rendering
} // namespace GameEngine

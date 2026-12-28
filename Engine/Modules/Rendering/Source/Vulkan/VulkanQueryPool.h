/**
 * @file VulkanQueryPool.h
 * @brief Vulkan implementation of GPU query system for performance profiling
 */

#pragma once

#include "Rendering/Core/QueryPool.h"
#include "Types/StringId.h"

#include <cstdint>
#include <span>
#include <string>
#include <vector>

#include <vulkan/vulkan.h>

namespace GameEngine {
namespace Rendering {

    // Forward declarations
    class VulkanCommandList;

    /// @brief Vulkan implementation of GPU profiling and query management.
    class VulkanQueryPool : public IQueryPool {
    public:
        /// @brief Per-queue-family timestamp width and wrap-safe tick arithmetic.
        struct TimestampSupport
        {
            double PeriodNs = 0.0;
            std::vector<uint32_t> QueueFamilyValidBits;

            static TimestampSupport FromQueueFamilies(std::span<const VkQueueFamilyProperties> queueFamilies,
                                                      double periodNs);

            bool AnyFamilySupported() const;
            bool SupportsQueueFamily(uint32_t queueFamilyIndex) const;
            uint32_t ValidBitsForQueueFamily(uint32_t queueFamilyIndex) const;
            bool TrySpanTicks(uint64_t beginTick, uint64_t endTick, uint32_t queueFamilyIndex,
                              uint64_t& outTicks) const;
            static bool TrySpanTicksForValidBits(uint64_t beginTick, uint64_t endTick, uint32_t validBits,
                                                 uint64_t& outTicks);
        };

        VulkanQueryPool(VkDevice device, VkPhysicalDevice physicalDevice,
                        TimestampSupport timestampSupport, const Config& config = {});
        ~VulkanQueryPool() override;

        // Non-copyable, non-movable
        VulkanQueryPool(const VulkanQueryPool&) = delete;
        VulkanQueryPool& operator=(const VulkanQueryPool&) = delete;
        VulkanQueryPool(VulkanQueryPool&&) = delete;
        VulkanQueryPool& operator=(VulkanQueryPool&&) = delete;

        // IQueryPool interface implementation
        bool Initialize() override;
        void Shutdown() override;

        // Frame management
        void BeginFrame(uint32_t frameIndex) override;
        void InvalidateCachedTimestampResults(uint32_t frameIndex) override;
        void EndFrame() override;

        // Query operations
        bool SupportsTimestamps(const CommandList* commandList) const override;
        uint32_t WriteTimestamp(CommandList* commandList, TimestampPoint point,
                                const std::string& name = "") override;
        uint32_t ReserveTimestamp(const CommandList* commandList) override;
        void WriteReservedTimestamp(CommandList* commandList, uint32_t queryIndex) override;
        // vkCmdWriteTimestamp is a pipeline point, so TimestampPoint is unused here.
        TimestampSemantics GetTimestampSemantics() const override
        {
            return TimestampSemantics::PipelinePoint;
        }
        uint32_t GetTimestampUnitId(uint32_t) const override { return kInvalidTimestampUnit; }
        bool GetTimestampSpanTicks(uint32_t beginQuery, uint32_t endQuery,
                                   uint64_t& outTicks) const override;
        /// @brief Records a timestamp on a raw command buffer if `queueFamilyIndex` supports timestamps.
        uint32_t WriteTimestampRaw(VkCommandBuffer commandBuffer, uint32_t queueFamilyIndex,
                                   const std::string& name = "");
        uint32_t BeginOcclusionQuery(CommandList* commandList, const std::string& name = "") override;
        void EndOcclusionQuery(CommandList* commandList, uint32_t queryIndex) override;
        bool SupportsPipelineStatistics() const override { return m_PipelineStatsSupported; }
        uint32_t BeginPipelineStats(CommandList* commandList, const std::string& name = "") override;
        void EndPipelineStats(CommandList* commandList, uint32_t queryIndex) override;

        // Result retrieval
        bool GetTimestampResult(uint32_t queryIndex, QueryResult& outResult) override;
        bool GetOcclusionResult(uint32_t queryIndex, QueryResult& outResult) override;
        bool GetPipelineStatsResult(uint32_t queryIndex, PipelineStatistics& outStatistics) const override;

        // Statistics and utilities
        double GetTimestampPeriod() const override;
        double TimestampToMs(uint64_t timestamp) const override;
        std::vector<QueryResult> GetAllTimestampResults() const override;
        void ResetQueries(CommandList* commandList) override;
        bool IsValid() const override;
        void DebugPrintResults() const override;

    private:
        VkDevice m_Device;
        VkPhysicalDevice m_PhysicalDevice;
        Config m_Config;

        // Query pools for different types
        VkQueryPool m_TimestampPool = VK_NULL_HANDLE;
        VkQueryPool m_OcclusionPool = VK_NULL_HANDLE;
        VkQueryPool m_PipelineStatsPool = VK_NULL_HANDLE;

        // Frame management
        uint32_t m_CurrentFrame = 0;
        uint32_t m_FramesInFlight;

        // Query tracking
        struct QueryInfo {
            StringId NameId = 0;
            QueryType Type;
            uint32_t FrameIndex;
            uint32_t QueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            bool Active = false;
        };

        std::vector<std::vector<QueryInfo>> m_TimestampQueries;  // Per frame
        std::vector<std::vector<QueryInfo>> m_OcclusionQueries;  // Per frame
        std::vector<std::vector<QueryInfo>> m_PipelineStatsQueries;  // Per frame

        // Cached raw GPU ticks and writing queue family per completed frame slot.
        std::vector<std::vector<uint64_t>> m_CachedTimestampValues; // Per frame
        std::vector<std::vector<uint32_t>> m_CachedTimestampQueueFamilies; // Per frame
        std::vector<bool> m_CachedTimestampValuesValid;             // Per frame

        // The counters of each slot's queries as of that slot's last collection,
        // kPipelineStatsResultWords words per query: the seven counters, then availability.
        static constexpr uint32_t kPipelineStatsResultWords = 8;
        std::vector<std::vector<uint64_t>> m_CachedPipelineStatsValues; // Per frame

        // Current frame query counters
        uint32_t m_CurrentTimestampQuery = 0;
        uint32_t m_CurrentOcclusionQuery = 0;
        uint32_t m_CurrentPipelineStatsQuery = 0;

        // Device properties
        TimestampSupport m_TimestampSupport;
        bool m_TimestampSupported = false;
        bool m_OcclusionSupported = false;
        bool m_PipelineStatsSupported = false;
        // One warning for a slot whose recorded query never executed; later ones are silent.
        bool m_ReportedUnavailableSlot = false;

        // Private implementation methods
        bool CreateQueryPools();
        void DestroyQueryPools();
        bool CheckQuerySupport();
        void CollectResults(uint32_t frameIndex);
        void CollectPipelineStatsResults(uint32_t frameIndex);
        void ResetTimestampPoolSlice(uint32_t frameIndex);
        uint32_t GetFrameQueryIndex(uint32_t baseIndex, uint32_t perFrameMax) const;
        // Takes the frame's next timestamp query for `queueFamilyIndex` and returns its index, or
        // UINT32_MAX when the family has no timestamps or the frame's queries are used up.
        uint32_t TakeTimestampQuery(uint32_t queueFamilyIndex, const std::string& name);

        // Helper method to get VkCommandBuffer from CommandList
        VkCommandBuffer GetVkCommandBuffer(CommandList* commandList) const;

        // High-water marks to avoid per-frame reallocation churn
        uint32_t m_MaxTimestampQueriesSeen = 0;
        uint32_t m_MaxOcclusionQueriesSeen = 0;
        uint32_t m_MaxPipelineStatsQueriesSeen = 0;
    };

} // namespace Rendering
} // namespace GameEngine

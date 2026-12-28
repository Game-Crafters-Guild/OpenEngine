#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace GameEngine {
namespace Rendering {

    // Forward declarations
    class CommandList;

    /**
     * @brief Query types supported by the system
     */
    enum class QueryType {
        Timestamp,      // GPU timestamp queries
        Occlusion,      // Occlusion queries
        PipelineStats   // Pipeline statistics
    };

    /**
     * @brief Which end of a timing span a timestamp marks.
     *
     * Backends that can only sample at coarse boundaries (Metal: encoder stage
     * boundaries) need to know which end they are placing, because the nearest
     * samplable point differs: a span's begin belongs at the START of the work
     * unit it opens, its end at that unit's END. Backends with per-command
     * timestamps ignore it.
     */
    enum class TimestampPoint : uint8_t {
        SpanBegin,
        SpanEnd
    };

    /**
     * @brief What the interval between a span's two timestamps actually measures.
     *
     * PipelinePoint - the timestamps are per-command pipeline points, so the
     *   interval is the GPU wall time from the first bracketed command to the
     *   last, which can hold work that another queue runs at the same time (Vulkan).
     * EncoderSpan - the finest granularity the device can sample is a GPU work
     *   unit (a Metal command encoder). The value is the summed span of the
     *   unit(s) the bracketed work created (see GetTimestampSpanTicks), which
     *   (a) still charges whatever else shares those units - one encoder can
     *   carry several passes, reported identically to each, (b) overlaps
     *   neighbouring units because the GPU runs them concurrently. Such values
     *   are upper bounds on cost and are NOT additive across passes.
     */
    enum class TimestampSemantics : uint8_t {
        PipelinePoint,
        EncoderSpan
    };

    /**
     * @brief Query result data
     */
    struct QueryResult {
        uint64_t Value = 0;
        bool Available = false;
        std::string Name;
        QueryType Type;
    };

    /// @brief Counters of one pipeline-statistics query, in Vulkan result order, over the
    /// bracketed GPU work only. Devices count reused vertices differently, so compare
    /// counts within one device.
    struct PipelineStatistics {
        uint64_t InputAssemblyVertices = 0;
        uint64_t InputAssemblyPrimitives = 0;
        uint64_t VertexShaderInvocations = 0;
        uint64_t ClippingInvocations = 0;   // primitives that reached the clipping stage
        uint64_t ClippingPrimitives = 0;    // primitives that left it for rasterization
        uint64_t FragmentShaderInvocations = 0;
        uint64_t ComputeShaderInvocations = 0;
    };

    /**
     * @brief Abstract GPU profiling and query management interface
     *
     * Provides comprehensive GPU query support for performance profiling,
     * occlusion testing, and pipeline statistics collection.
     *
     * Features:
     * - Timestamp queries for GPU profiling
     * - Occlusion queries for visibility testing
     * - Pipeline statistics for performance analysis
     * - Automatic query pool management
     * - Frame-based query cycling
     * - CPU/GPU time correlation
     * - Cross-platform abstraction (Vulkan, Metal, WebGPU)
     */
    class IQueryPool {
    public:
        /**
         * @brief Query pool configuration
         */
        struct Config {
            uint32_t MaxTimestampQueries = 1024;
            uint32_t MaxOcclusionQueries = 256;
            uint32_t MaxPipelineStatsQueries = 256;
            uint32_t FramesInFlight = 3;
            bool EnableValidation = true;
            bool SupportsHostQueryReset = false;
        };

        virtual ~IQueryPool() = default;

    protected:
        // Protected constructor - only derived classes can instantiate
        IQueryPool() = default;

    public:
        // Non-copyable, non-movable
        IQueryPool(const IQueryPool&) = delete;
        IQueryPool& operator=(const IQueryPool&) = delete;
        IQueryPool(IQueryPool&&) = delete;
        IQueryPool& operator=(IQueryPool&&) = delete;

        /**
         * @brief Initialize the query pools
         */
        virtual bool Initialize() = 0;

        /**
         * @brief Shutdown and cleanup
         */
        virtual void Shutdown() = 0;

        /**
         * @brief Begin a new frame for the given device frame slot.
         *
         * Callers must wait the per-frame fence for `frameIndex` before invoking this.
         * Completed GPU timestamps for that slot are read back before the slot is reset.
         */
        virtual void BeginFrame(uint32_t frameIndex) = 0;

        /**
         * @brief Discard cached timestamp readback for a completed frame slot.
         *
         * RenderGraph consumes cached timestamps during BeginFrame(). After that,
         * leaving the cache valid lets GetTimestampResult() serve stale values once
         * the slot is reset and query indices are reused.
         */
        virtual void InvalidateCachedTimestampResults(uint32_t frameIndex) = 0;

        /**
         * @brief End the current frame and collect results
         */
        virtual void EndFrame() = 0;

        /**
         * @brief Sentinel returned by GetTimestampUnitId when the backend has no
         *        coarser work unit than the timestamp itself.
         */
        static constexpr uint32_t kInvalidTimestampUnit = ~0u;

        /// @brief True when timestamps can be written on `commandList`'s queue family.
        virtual bool SupportsTimestamps(const CommandList* commandList) const = 0;

        /**
         * @brief Write one end of a GPU timing span
         * @param commandList Command list to record into
         * @param point Which end of the span this timestamp marks
         * @param name Debug name for the timestamp
         * @return Query index for later retrieval
         */
        virtual uint32_t WriteTimestamp(CommandList* commandList, TimestampPoint point,
                                        const std::string& name = "") = 0;

        /**
         * @brief Take the next timestamp query of the frame without writing it.
         *
         * The index is the one that WriteTimestamp would return at this point. Call it on the
         * thread that records the frame, in recording order.
         * @param commandList A command list of the queue family that writes the timestamp
         * @return Query index for WriteReservedTimestamp, or UINT32_MAX when the backend cannot
         *         write a timestamp at a reserved index
         */
        virtual uint32_t ReserveTimestamp(const CommandList* commandList)
        {
            (void)commandList;
            return UINT32_MAX;
        }

        /**
         * @brief Write the timestamp of a query from ReserveTimestamp into `commandList`.
         *
         * Two threads may call it at the same time on different command lists.
         */
        virtual void WriteReservedTimestamp(CommandList* commandList, uint32_t queryIndex)
        {
            (void)commandList;
            (void)queryIndex;
        }

        /**
         * @brief What an interval between two of this pool's timestamps measures.
         */
        virtual TimestampSemantics GetTimestampSemantics() const = 0;

        /// @brief Elapsed GPU ticks between a span's two timestamps.
        /// Returns false when either query is unavailable, mismatched, or non-monotonic
        /// (on Vulkan, a masked delta beyond half the queue family's counter range).
        virtual bool GetTimestampSpanTicks(uint32_t beginQuery, uint32_t endQuery,
                                           uint64_t& outTicks) const = 0;

        /**
         * @brief Identity of the GPU work unit a timestamp was sampled at.
         *
         * Two spans that report the same pair of unit ids were sampled at the
         * same boundaries and cannot be told apart - their intervals are one
         * measurement, not two. kInvalidTimestampUnit under PipelinePoint
         * semantics, where every timestamp is its own point.
         */
        virtual uint32_t GetTimestampUnitId(uint32_t queryIndex) const = 0;

        /**
         * @brief Begin an occlusion query
         * @param commandList Command list to record into
         * @param name Debug name for the query
         * @return Query index for later retrieval
         */
        virtual uint32_t BeginOcclusionQuery(CommandList* commandList, const std::string& name = "") = 0;

        /**
         * @brief End an occlusion query
         * @param commandList Command list to record into
         * @param queryIndex Query index from BeginOcclusionQuery
         */
        virtual void EndOcclusionQuery(CommandList* commandList, uint32_t queryIndex) = 0;

        /**
         * @brief True when the device can record pipeline-statistics queries
         *        (Vulkan: the pipelineStatisticsQuery feature).
         */
        virtual bool SupportsPipelineStatistics() const = 0;

        /**
         * @brief Begin pipeline statistics collection
         * @param commandList Command list to record into, on a graphics-capable queue,
         *        outside a render pass instance
         * @param name Debug name for the statistics
         * @return Query index for later retrieval; UINT32_MAX when unsupported or the
         *         frame's queries are used up
         */
        virtual uint32_t BeginPipelineStats(CommandList* commandList, const std::string& name = "") = 0;

        /**
         * @brief End pipeline statistics collection
         * @param commandList Command list to record into
         * @param queryIndex Query index from BeginPipelineStats
         */
        virtual void EndPipelineStats(CommandList* commandList, uint32_t queryIndex) = 0;

        /**
         * @brief Get timestamp query result
         * @param queryIndex Query index
         * @param outResult Output result
         * @return true if result is available
         */
        virtual bool GetTimestampResult(uint32_t queryIndex, QueryResult& outResult) = 0;

        /**
         * @brief Get occlusion query result
         * @param queryIndex Query index
         * @param outResult Output result
         * @return true if result is available
         */
        virtual bool GetOcclusionResult(uint32_t queryIndex, QueryResult& outResult) = 0;

        /**
         * @brief Get the counters of a completed pipeline statistics query
         *
         * Served from the readback BeginFrame(slot) makes after the slot's fence
         * wait; the values stay until the slot's next frame begins its first query.
         * @param queryIndex Query index from BeginPipelineStats
         * @param outStatistics Output counters
         * @return true if the query executed and its counters are available
         */
        virtual bool GetPipelineStatsResult(uint32_t queryIndex, PipelineStatistics& outStatistics) const = 0;

        /**
         * @brief Get GPU timestamp period in nanoseconds
         */
        virtual double GetTimestampPeriod() const = 0;

        /**
         * @brief Convert GPU timestamp to milliseconds
         */
        virtual double TimestampToMs(uint64_t timestamp) const = 0;

        /**
         * @brief Get all timestamp results for the current frame
         */
        virtual std::vector<QueryResult> GetAllTimestampResults() const = 0;

        /**
         * @brief Reset all queries for the current frame
         */
        virtual void ResetQueries(CommandList* commandList) = 0;

        /**
         * @brief Check if query pools are valid
         */
        virtual bool IsValid() const = 0;

        /**
         * @brief Debug print query results
         */
        virtual void DebugPrintResults() const = 0;

    };

} // namespace Rendering
} // namespace GameEngine

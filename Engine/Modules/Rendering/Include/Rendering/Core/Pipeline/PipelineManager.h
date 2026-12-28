#pragma once

#include "../Handle.h"
#include "../ResourceHandleTable.h"

#include <atomic>
#include <cstdint>
#include <vector>

namespace GameEngine::Rendering {

/**
 * @brief Specialized pipeline resource manager
 *
 * Follows Single Responsibility Principle by managing only pipeline resources.
 * Based on reference implementation patterns but with proper encapsulation.
 */
class PipelineManager {
public:
    /**
     * @brief Get the singleton instance
     */
    static PipelineManager& Instance();

    // Non-copyable, non-movable singleton
    PipelineManager(const PipelineManager&) = delete;
    PipelineManager& operator=(const PipelineManager&) = delete;
    PipelineManager(PipelineManager&&) = delete;
    PipelineManager& operator=(PipelineManager&&) = delete;

    /**
     * @brief Create a new pipeline
     * @param pipeline Pointer to opaque backend pipeline
     * @return Handle to the created pipeline
     */
    PipelineHandle CreatePipeline(void* pipeline);

    /**
     * @brief Resolve the opaque backend pipeline object for a handle
     * @param handle Pipeline handle
     * @return The stored backend pointer, or nullptr if the handle is not alive
     *
     * Takes no lock, so command recording can call it for each draw on any thread.
     */
    void* GetPipeline(PipelineHandle handle) const;

    /**
     * @brief Destroy pipeline
     * @param handle Pipeline handle to destroy
     */
    void DestroyPipeline(PipelineHandle handle);

    /**
     * @brief Check if pipeline handle is valid
     * @param handle Pipeline handle to check
     * @return True if handle is valid
     */
    bool IsValidPipeline(PipelineHandle handle) const;

    /**
     * @brief Get number of active pipelines
     * @return Number of pipelines currently managed
     */
    size_t GetPipelineCount() const;


    /**
     * @brief Clear all pipelines (for shutdown)
     */
    void Clear();

    // Return a copy of all currently alive pipeline handles (for shutdown sweeping)
    std::vector<PipelineHandle> GetAllHandlesCopy() const;

private:
    friend struct PipelineManagerTestAccess;

    PipelineManager() = default;
    ~PipelineManager() = default;

    ResourceHandleTable<PipelineHandle> m_Pipelines;
#if GE_DEBUG_INSTRUMENTATION
    // Lookups through GetPipeline since the process started, for the tests that count them. Release has no
    // count: each recording thread would write it for each draw.
    mutable std::atomic<uint64_t> m_Lookups{0};
#endif
};

// === Clean C-style API Functions ===

/**
 * @brief Create a pipeline using global pipeline manager
 * @param pipeline Pointer to opaque backend pipeline
 * @return Handle to the created pipeline
 */
PipelineHandle CreatePipeline(void* pipeline);

/**
 * @brief Resolve the opaque backend pipeline object for a handle
 * @param handle Pipeline handle
 * @return The stored backend pointer, or nullptr if the handle is not alive
 */
void* GetPipeline(PipelineHandle handle);

/**
 * @brief Destroy pipeline by handle
 * @param handle Pipeline handle to destroy
 */
void DestroyPipeline(PipelineHandle handle);

/**
 * @brief Check if pipeline handle is valid
 * @param handle Pipeline handle to check
 * @return True if handle is valid
 */
bool IsValidPipeline(PipelineHandle handle);

// === Inline Implementation ===

inline PipelineManager& PipelineManager::Instance() {
    static PipelineManager instance;
    return instance;
}

inline PipelineHandle PipelineManager::CreatePipeline(void* pipeline) {
    return m_Pipelines.Create(pipeline);
}

inline void* PipelineManager::GetPipeline(PipelineHandle handle) const {
#if GE_DEBUG_INSTRUMENTATION
    m_Lookups.fetch_add(1, std::memory_order_relaxed);
#endif
    return m_Pipelines.Get(handle);
}

inline void PipelineManager::DestroyPipeline(PipelineHandle handle) {
    m_Pipelines.Destroy(handle);
}

inline bool PipelineManager::IsValidPipeline(PipelineHandle handle) const {
    return m_Pipelines.IsAlive(handle);
}


inline size_t PipelineManager::GetPipelineCount() const {
    return m_Pipelines.Size();
}

inline void PipelineManager::Clear() {
    m_Pipelines.Clear();
}

inline std::vector<PipelineHandle> PipelineManager::GetAllHandlesCopy() const {
    return m_Pipelines.CopyLiveHandles();
}

// === C-style API Functions ===

inline PipelineHandle CreatePipeline(void* pipeline) {
    return PipelineManager::Instance().CreatePipeline(pipeline);
}

inline void* GetPipeline(PipelineHandle handle) {
    return PipelineManager::Instance().GetPipeline(handle);
}

inline void DestroyPipeline(PipelineHandle handle) {
    PipelineManager::Instance().DestroyPipeline(handle);
}

inline bool IsValidPipeline(PipelineHandle handle) {
    return PipelineManager::Instance().IsValidPipeline(handle);
}

} // namespace GameEngine::Rendering

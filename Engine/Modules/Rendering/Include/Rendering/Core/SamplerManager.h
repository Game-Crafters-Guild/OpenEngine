#pragma once

#include "Handle.h"
#include "ResourceHandleTable.h"

namespace GameEngine::Rendering {

/**
 * @brief Specialized sampler resource manager
 * 
 * Follows Single Responsibility Principle by managing only sampler resources.
 * Based on reference implementation patterns but with proper encapsulation.
 */
class SamplerManager {
public:
    /**
     * @brief Get the singleton instance
     */
    static SamplerManager& Instance();

    // Non-copyable, non-movable singleton
    SamplerManager(const SamplerManager&) = delete;
    SamplerManager& operator=(const SamplerManager&) = delete;
    SamplerManager(SamplerManager&&) = delete;
    SamplerManager& operator=(SamplerManager&&) = delete;

    /**
     * @brief Create a new sampler
     * @param sampler backend-native sampler handle to store
     * @return Handle to the created sampler
     */
    SamplerHandle CreateSampler(void* sampler);

    /**
     * @brief Resolve the opaque backend sampler object for a handle
     * @param handle Sampler handle
     * @return The stored backend sampler, or nullptr if the handle is not alive
     *
     * Takes no lock, so command recording can call it for each draw on any thread.
     */
    void* GetSampler(SamplerHandle handle) const;

    /**
     * @brief Destroy sampler
     * @param handle Sampler handle to destroy
     */
    void DestroySampler(SamplerHandle handle);

    /**
     * @brief Check if sampler handle is valid
     * @param handle Sampler handle to check
     * @return True if handle is valid
     */
    bool IsValidSampler(SamplerHandle handle) const;

    /**
     * @brief Get number of active samplers
     * @return Number of samplers currently managed
     */
    size_t GetSamplerCount() const;

    /**
     * @brief Clear all samplers (for shutdown)
     */
    void Clear();

    /**
     * @brief Get sampler statistics
     */
    struct SamplerStats {
        size_t TotalSamplers = 0;
    };
    
    SamplerStats GetStats() const;

    // Return a copy of all currently alive sampler handles (for shutdown sweeping)
    std::vector<SamplerHandle> GetAllHandlesCopy() const;

private:
    SamplerManager() = default;
    ~SamplerManager() = default;

    ResourceHandleTable<SamplerHandle> m_Samplers;
};

// === Clean C-style API Functions ===

/**
 * @brief Create a sampler using global sampler manager
 * @param sampler backend-native sampler handle to create
 * @return Handle to the created sampler
 */
SamplerHandle CreateSampler(void* sampler);

/**
 * @brief Resolve the opaque backend sampler object for a handle
 * @param handle Sampler handle
 * @return The stored backend sampler, or nullptr if the handle is not alive
 */
void* GetSampler(SamplerHandle handle);

/**
 * @brief Destroy sampler
 * @param handle Sampler handle to destroy
 */
void DestroySampler(SamplerHandle handle);

/**
 * @brief Check if sampler handle is valid
 * @param handle Sampler handle to check
 * @return True if handle is valid
 */
bool IsValidSampler(SamplerHandle handle);

// === Inline Implementation ===

inline SamplerManager& SamplerManager::Instance() {
    static SamplerManager instance;
    return instance;
}

inline SamplerHandle SamplerManager::CreateSampler(void* sampler) {
    return m_Samplers.Create(sampler);
}

inline void* SamplerManager::GetSampler(SamplerHandle handle) const {
    return m_Samplers.Get(handle);
}

inline void SamplerManager::DestroySampler(SamplerHandle handle) {
    m_Samplers.Destroy(handle);
}

inline bool SamplerManager::IsValidSampler(SamplerHandle handle) const {
    return m_Samplers.IsAlive(handle);
}

inline size_t SamplerManager::GetSamplerCount() const {
    return m_Samplers.Size();
}

inline void SamplerManager::Clear() {
    m_Samplers.Clear();
}

inline SamplerManager::SamplerStats SamplerManager::GetStats() const {
    SamplerStats stats;
    stats.TotalSamplers = m_Samplers.Size();

    return stats;
}

inline std::vector<SamplerHandle> SamplerManager::GetAllHandlesCopy() const {
    return m_Samplers.CopyLiveHandles();
}

// === C-style API Functions ===

inline SamplerHandle CreateSampler(void* sampler) {
    return SamplerManager::Instance().CreateSampler(sampler);
}

inline void* GetSampler(SamplerHandle handle) {
    return SamplerManager::Instance().GetSampler(handle);
}

inline void DestroySampler(SamplerHandle handle) {
    SamplerManager::Instance().DestroySampler(handle);
}

inline bool IsValidSampler(SamplerHandle handle) {
    return SamplerManager::Instance().IsValidSampler(handle);
}

inline std::vector<SamplerHandle> GetAllSamplerHandlesCopy() {
    return SamplerManager::Instance().GetAllHandlesCopy();
}

} // namespace GameEngine::Rendering

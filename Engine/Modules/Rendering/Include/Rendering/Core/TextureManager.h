#pragma once

#include "Handle.h"
#include "ResourceHandleTable.h"

namespace GameEngine::Rendering {

/**
 * @brief Specialized texture resource manager
 * 
 * Follows Single Responsibility Principle by managing only texture resources.
 * Based on reference implementation patterns but with proper encapsulation.
 */
class TextureManager {
public:
    /**
     * @brief Get the singleton instance
     */
    static TextureManager& Instance();

    // Non-copyable, non-movable singleton
    TextureManager(const TextureManager&) = delete;
    TextureManager& operator=(const TextureManager&) = delete;
    TextureManager(TextureManager&&) = delete;
    TextureManager& operator=(TextureManager&&) = delete;

    /**
     * @brief Create a new texture
     * @param texture Pointer to opaque backend texture object
     * @return Handle to the created texture
     */
    TextureHandle CreateTexture(void* texture);

    /**
     * @brief Resolve the opaque backend texture object for a handle
     * @param handle Texture handle
     * @return The stored backend pointer, or nullptr if the handle is not alive
     *
     * Takes no lock, so command recording can call it for each draw on any thread.
     */
    void* GetTexture(TextureHandle handle) const;

    /**
     * @brief Destroy texture
     * @param handle Texture handle to destroy
     */
    void DestroyTexture(TextureHandle handle);

    /**
     * @brief Check if texture handle is valid
     * @param handle Texture handle to check
     * @return True if handle is valid
     */
    bool IsValidTexture(TextureHandle handle) const;

    /**
     * @brief Get number of active textures
     * @return Number of textures currently managed
     */
    size_t GetTextureCount() const;

    /**
     * @brief Clear all textures (for shutdown)
     */
    void Clear();

    /**
     * @brief Return a copy of all currently alive texture handles (for shutdown sweeping)
     */
    std::vector<TextureHandle> GetAllHandlesCopy() const;

    /**
     * @brief Get texture statistics
     */
    struct TextureStats {
        size_t TotalTextures = 0;
        size_t TotalMemoryUsed = 0;  // In bytes
        size_t AverageTextureSize = 0;
        size_t TexturesByFormat[16] = {0};  // Count by format (simplified)
    };

    TextureStats GetStats() const;

private:
    TextureManager() = default;
    ~TextureManager() = default;

    ResourceHandleTable<TextureHandle> m_Textures;
};

// === Clean C-style API Functions ===

/**
 * @brief Create a texture using global texture manager
 * @param texture Pointer to opaque backend texture
 * @return Handle to the created texture
 */
TextureHandle CreateTexture(void* texture);

/**
 * @brief Resolve the opaque backend texture object for a handle
 * @param handle Texture handle
 * @return The stored backend pointer, or nullptr if the handle is not alive
 */
void* GetTexture(TextureHandle handle);

/**
 * @brief Destroy texture by handle
 * @param handle Texture handle to destroy
 */
void DestroyTexture(TextureHandle handle);

/**
 * @brief Check if texture handle is valid
 * @param handle Texture handle to check
 * @return True if handle is valid
 */
bool IsValidTexture(TextureHandle handle);

// === Inline Implementation ===

inline TextureManager& TextureManager::Instance() {
    static TextureManager instance;
    return instance;
}

inline TextureHandle TextureManager::CreateTexture(void* texture) {
    return m_Textures.Create(texture);
}

inline void* TextureManager::GetTexture(TextureHandle handle) const {
    return m_Textures.Get(handle);
}

inline void TextureManager::DestroyTexture(TextureHandle handle) {
    m_Textures.Destroy(handle);
}

inline bool TextureManager::IsValidTexture(TextureHandle handle) const {
    return m_Textures.IsAlive(handle);
}

inline size_t TextureManager::GetTextureCount() const {
    return m_Textures.Size();
}

inline void TextureManager::Clear() {
    m_Textures.Clear();
}

inline std::vector<TextureHandle> TextureManager::GetAllHandlesCopy() const {
    return m_Textures.CopyLiveHandles();
}

inline TextureManager::TextureStats TextureManager::GetStats() const {
    TextureStats stats;
    stats.TotalTextures = m_Textures.Size();

    return stats;
}

// === C-style API Functions ===

inline TextureHandle CreateTexture(void* texture) {
    return TextureManager::Instance().CreateTexture(texture);
}

inline void* GetTexture(TextureHandle handle) {
    return TextureManager::Instance().GetTexture(handle);
}

inline void DestroyTexture(TextureHandle handle) {
    TextureManager::Instance().DestroyTexture(handle);
}

inline bool IsValidTexture(TextureHandle handle) {
    return TextureManager::Instance().IsValidTexture(handle);
}

// Helper to fetch all alive texture handles (for device shutdown sweeping)
inline std::vector<TextureHandle> GetAllTextureHandlesCopy() {
    return TextureManager::Instance().GetAllHandlesCopy();
}

} // namespace GameEngine::Rendering

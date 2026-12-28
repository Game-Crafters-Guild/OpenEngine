// Test seam of SavedAssetPathTexts. It stays off the public scene headers.

#pragma once

#include <cstddef>

namespace GameEngine::Scene
{

/// Counts the paths that the scene saves of this thread resolve on disk, the asset root included, until destroyed.
class ScopedAssetPathResolutionCountForTesting
{
  public:
    ScopedAssetPathResolutionCountForTesting();
    ~ScopedAssetPathResolutionCountForTesting();

    ScopedAssetPathResolutionCountForTesting(const ScopedAssetPathResolutionCountForTesting&) = delete;
    ScopedAssetPathResolutionCountForTesting& operator=(const ScopedAssetPathResolutionCountForTesting&) = delete;

    std::size_t Count() const { return m_Count; }

  private:
    std::size_t m_Count = 0;
    std::size_t* m_Previous = nullptr;
};

} // namespace GameEngine::Scene

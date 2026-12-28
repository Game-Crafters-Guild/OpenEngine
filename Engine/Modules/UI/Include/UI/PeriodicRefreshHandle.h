#pragma once

#include "UI/UIManagerRef.h"

#include <cstdint>
#include <functional>

namespace GameEngine
{

/// A callback on the refresh tick of a UIManager (UIManager::RegisterPeriodicRefresh), for as long as this object and
/// the manager live. A panel attaches it again in OnOwnerManagerChanged. UI thread only.
class PeriodicRefreshHandle
{
  public:
    PeriodicRefreshHandle() = default;
    ~PeriodicRefreshHandle() { Attach(nullptr, {}); }
    PeriodicRefreshHandle(const PeriodicRefreshHandle&) = delete;
    PeriodicRefreshHandle& operator=(const PeriodicRefreshHandle&) = delete;

    /// Ends the callback that is attached now. Without a `manager`, nothing takes its place.
    void Attach(UIManager* manager, std::function<void()> callback);

  private:
    UIManagerRef m_Manager;
    std::uint64_t m_Token = 0;
};

} // namespace GameEngine

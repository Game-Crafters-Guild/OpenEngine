#pragma once

#include <cstdint>

namespace GameEngine::Memory
{

/// Which allocations an `AllocationCountScope` counts.
enum class CountWindow : std::uint8_t
{
    /// Allocations made on the thread that constructed the scope.
    ThisThread,
    /// Allocations made on every thread while the scope is open: the window for a path
    /// that forks units onto workers, whose allocations a `ThisThread` window misses.
    /// It also counts each thread's own first-use allocations, such as a forking thread's
    /// tagged queue: warm the path before the window opens. A thread that waits on a fork can
    /// run the unit itself, so a warm-up that must reach a worker confirms where its unit ran.
    Process,
};

/// Counts global `operator new` calls (every form) from construction until `Count()`. On Windows a hooked
/// image also installs a default `std::pmr` resource that allocates through the hook, so requests of the
/// default resource count on every platform (`Source/HookedDefaultResource.inl`).
///
/// It sees the allocations of every image that carries the allocation hook: every test
/// executable in every configuration, and `Engine`, `Editor`, `Player`,
/// `GameEngine.Native`, `EditorSDK` and native user modules where
/// `GE_DEBUG_INSTRUMENTATION` is 1 (Debug, DebugFast).
/// On macOS, where global `operator new` coalesces process-wide, a request counts when its caller (past
/// `libc++` and `libc++abi`) is a hooked image or `Engine`, so GPU drivers and MoltenVK are not counted.
/// A Release production image carries no hook and its own allocations are not counted, except `Engine`
/// on macOS. Allocations that bypass `operator new` (`std::malloc`, `std::aligned_alloc`, and an explicit
/// `std::pmr::new_delete_resource()` on Windows) are never counted.
///
/// Counts are a measurement for tests and labs, never timing. Overlapping scopes each
/// read their own delta.
///
///     Memory::AllocationCountScope scope(Memory::CountWindow::Process);
///     RunTheFrame();
///     EXPECT_EQ(scope.Count(), 0u);
class AllocationCountScope
{
  public:
    /// Opens the window. No default: every caller states the reach it measures.
    explicit AllocationCountScope(CountWindow window);
    ~AllocationCountScope();

    AllocationCountScope(const AllocationCountScope&) = delete;
    AllocationCountScope& operator=(const AllocationCountScope&) = delete;
    AllocationCountScope(AllocationCountScope&&) = delete;
    AllocationCountScope& operator=(AllocationCountScope&&) = delete;

    /// Allocations counted in this window since construction. A `ThisThread` scope is
    /// read on the thread that constructed it (asserted in Debug).
    std::uint64_t Count() const;

  private:
    CountWindow m_Window;
    std::uint64_t m_Start = 0;
    /// The constructing thread's counter block, for the `ThisThread` read check.
    [[maybe_unused]] const void* m_Thread = nullptr;
};

} // namespace GameEngine::Memory

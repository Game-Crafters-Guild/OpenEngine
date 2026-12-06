#pragma once

#if GE_DEBUG_INSTRUMENTATION
#include <atomic>
#include <cassert>
#include <cstdio>
#endif

namespace GameEngine
{

#if GE_DEBUG_INSTRUMENTATION
/// The Debug and DebugFast check that an object with one user at a time has one: a use that starts while another
/// runs prints a report and asserts; uses that a join or a lock orders pass. Hold it with `GE_SERIAL_USE_SCOPE`.
/// Code that names it is under `#if GE_DEBUG_INSTRUMENTATION`, because the type does not exist where the flag is 0.
class SerialUseCheck
{
  public:
    /// `what` is the word the report uses for the object ("Arena", "ObjectPool").
    explicit SerialUseCheck(const char* what) : m_What(what) {}

    /// Marks one use as running until the scope ends, by a return or a throw.
    class Scope
    {
      public:
        explicit Scope(SerialUseCheck& check) : m_Check(check)
        {
            // Relaxed: the flag only detects an overlap and orders no use, so ThreadSanitizer still sees a race
            // between two uses that nothing else orders.
            const bool wasBusy = m_Check.m_Busy.exchange(true, std::memory_order_relaxed);
            if (wasBusy)
            {
                std::fprintf(stderr,
                             "two uses of this %s overlapped (two threads at once, or a use started inside a use); "
                             "it has one user at a time (order the uses with a join or a lock)\n",
                             m_Check.m_What);
                assert(false && "two uses of one object that has one user at a time overlapped (named above)");
            }
        }
        ~Scope() { m_Check.m_Busy.store(false, std::memory_order_relaxed); }
        Scope(const Scope&) = delete;
        Scope& operator=(const Scope&) = delete;

      private:
        SerialUseCheck& m_Check;
    };

  private:
    const char* m_What;
    std::atomic<bool> m_Busy{false};
};
#endif

} // namespace GameEngine

#if GE_DEBUG_INSTRUMENTATION
#define GE_SERIAL_USE_CONCAT_INNER(a, b) a##b
#define GE_SERIAL_USE_CONCAT(a, b) GE_SERIAL_USE_CONCAT_INNER(a, b)
/// Holds the `SerialUseCheck` `check` until the enclosing scope ends; nothing where GE_DEBUG_INSTRUMENTATION is 0.
#define GE_SERIAL_USE_SCOPE(check)                                                                                     \
    const ::GameEngine::SerialUseCheck::Scope GE_SERIAL_USE_CONCAT(geSerialUse, __LINE__)(check)
#else
#define GE_SERIAL_USE_SCOPE(check) ((void)0)
#endif

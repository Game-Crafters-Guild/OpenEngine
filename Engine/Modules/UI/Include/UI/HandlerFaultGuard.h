#pragma once

#include "UI/UIEvents.h"

#include <cstdint>
#include <exception>
#include <string>
#include <string_view>
#include <typeinfo>
#include <utility>

namespace GameEngine
{
class UIElement;
}

namespace GameEngine::UI
{

/// Where a UI handler runs: the boundary that calls it and what it runs for. The guard reads a site only after
/// an exception, so a site costs nothing on the path without one.
struct HandlerSite
{
    /// The boundary, in words for the log: "event", "posted action", "scheduled task" and so on.
    std::string_view Boundary;
    /// The element whose handler runs, or null. It must be alive when the handler returns or throws.
    const UIElement* Element = nullptr;
    /// The event that the handler runs for, or 0.
    EventId Event{0};
    /// The class whose code runs when no element can name it (an object that the call can destroy), or null.
    const std::type_info* Type = nullptr;
};

/// One exception that left a UI handler, as the guard gives it to the host.
struct HandlerFault
{
    /// The handler: the boundary, the event, the element's tag and id, and the type of the code that ran.
    std::string_view Handler;
    /// The text of the exception, or a sentence for an exception that is not a std::exception.
    std::string_view What;
};

/// The application's part of the guard: the dump and the notice to the user. The guard calls it on the thread
/// of the handler. Its functions must not throw.
class IHandlerFaultHost
{
  public:
    virtual ~IHandlerFaultHost() = default;

    /// Writes one dump of the process for `fault`. Returns the dump's path in UTF-8, or empty when no dump is
    /// written. The guard calls it once for each handler, and three times in a session at most, so that a
    /// handler that throws in each frame cannot fill the disk.
    virtual std::string WriteFaultDump(const HandlerFault& fault) = 0;

    /// Tells the user that an action failed and was stopped. The guard calls it once for each handler in a
    /// session (SetHandlerFaultHost), never once for each event.
    virtual void NotifyUser(const HandlerFault& fault) = 0;
};

/// Sets the host of the faults that follow; null removes it. The host must stay alive until it is removed.
/// Each call starts a new session: every handler counts as new again, and the dump budget is full again.
void SetHandlerFaultHost(IHandlerFaultHost* host);

/// Records one exception that left the handler at `site`: in builds with asserts on, a stop in an attached
/// debugger; one dump for each handler through the host, three in a session at most; one Error log line (the
/// first ten for each handler); one notice to the user for each handler. `codeType` is the type of the callable
/// that ran, or null. `what` is null for an exception that is not a std::exception. Only InvokeHandlerGuarded
/// calls it.
void ReportHandlerFault(const HandlerSite& site, const std::type_info* codeType, const char* what) noexcept;

/// Not public API: the guard's own parts, and the fault count that the router and the tests read.
namespace Detail
{
/// The number of exceptions that the guard caught in this process. Two reads tell a caller whether a handler
/// failed in the work between them.
std::uint64_t HandlerFaultCount();

/// The target type of a std::function, which names the code that it holds; null for other callables.
template <typename Callable>
const std::type_info* CallableType(const Callable& callable) noexcept
{
    if constexpr (requires { callable.target_type(); })
        return &callable.target_type();
    else
        return nullptr;
}
} // namespace Detail

/// Calls `handler(args...)` and catches every C++ exception that leaves it, which ReportHandlerFault records.
/// Returns false after an exception: the caller counts the event as handled and keeps its own state whole.
/// A structured exception (an access violation) is no C++ exception and still ends the process.
template <typename Handler, typename... Args>
bool InvokeHandlerGuarded(const HandlerSite& site, Handler&& handler, Args&&... args) noexcept
{
    try
    {
        std::forward<Handler>(handler)(std::forward<Args>(args)...);
        return true;
    }
    catch (const std::exception& error)
    {
        ReportHandlerFault(site, Detail::CallableType(handler), error.what());
    }
    catch (...)
    {
        ReportHandlerFault(site, Detail::CallableType(handler), nullptr);
    }
    return false;
}

} // namespace GameEngine::UI

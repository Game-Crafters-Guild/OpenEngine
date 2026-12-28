#include "UI/HandlerFaultGuard.h"

#include "Logger/Backtrace.h"
#include "Logger/Logger.h"
#include "Platform/Debugger.h"
#include "Types/FlatMap.h"
#include "Types/StringId.h"
#include "UI/Internal/AttributeAccess.h"
#include "UI/UIElement.h"

#include <atomic>
#include <format>
#include <iterator>
#include <mutex>

namespace GameEngine::UI
{
namespace
{
// A handler that throws in each frame logs this many lines, then only its count goes up.
constexpr std::uint32_t kLoggedFaultsPerHandler = 10;
// The most dumps that the guard asks for in one session (SetHandlerFaultHost), one for each handler at most.
constexpr std::uint32_t kMaxHandlerFaultDumps = 3;

struct NamedEvent
{
    EventId Id;
    std::string_view Name;
};

// The names of the events in kNamedEventIds, for the log. The check below keeps each name equal to its id.
constexpr NamedEvent kNamedEvents[] = {
    {kEventMouseDown, "UI.MouseDown"},
    {kEventMouseUp, "UI.MouseUp"},
    {kEventMouseCancel, "UI.MouseCancel"},
    {kEventMouseMove, "UI.MouseMove"},
    {kEventMouseEnter, "UI.MouseEnter"},
    {kEventMouseLeave, "UI.MouseLeave"},
    {kEventScroll, "UI.Scroll"},
    {kEventKeyDown, "UI.KeyDown"},
    {kEventKeyUp, "UI.KeyUp"},
    {kEventTextInput, "UI.TextInput"},
    {kEventFocusIn, "UI.FocusIn"},
    {kEventFocusOut, "UI.FocusOut"},
    {kEventTransitionEnd, "UI.TransitionEnd"},
    {kEventButtonClick, "UI.ButtonClick"},
    {kEventValueChanging, "UI.ValueChanging"},
    {kEventValueChanged, "UI.ValueChanged"},
    {kEventScrollOffsetChanged, "UI.ScrollOffsetChanged"},
    {kEventAttachedToPanel, "UI.AttachedToPanel"},
    {kEventDetachedFromPanel, "UI.DetachedFromPanel"},
    {kEventLayoutReconciled, "UI.LayoutReconciled"},
};

constexpr bool NamedEventsMatchTheirIds()
{
    if (std::size(kNamedEvents) != kNamedEventIdCount)
        return false;
    for (const NamedEvent& named : kNamedEvents)
    {
        if (HashEvent(named.Name) != named.Id)
            return false;
    }
    return true;
}
static_assert(NamedEventsMatchTheirIds(),
              "Each event in kNamedEventIds needs its name here, spelled as its id is hashed");

struct FaultLedger
{
    std::mutex Mutex;
    IHandlerFaultHost* Host = nullptr;           // guarded by Mutex
    FlatMap<StringId, std::uint32_t> FaultCounts; // by handler identity; guarded by Mutex
    std::uint32_t DumpRequests = 0;              // guarded by Mutex
};

FaultLedger& Ledger()
{
    static FaultLedger s_Ledger;
    return s_Ledger;
}

std::atomic<std::uint64_t> g_FaultCount{0};

std::string EventName(EventId id)
{
    for (const NamedEvent& named : kNamedEvents)
    {
        if (named.Id == id)
            return std::string(named.Name);
    }
    return std::format("event 0x{:016X}", id);
}

// The code that ran: the callable, else the class that the site names, else the element's own class (its OnEvent).
const std::type_info* CodeTypeOf(const HandlerSite& site, const std::type_info* codeType)
{
    if (codeType && *codeType != typeid(void))
        return codeType;
    if (site.Type)
        return site.Type;
    if (site.Element)
        return &typeid(*site.Element);
    return nullptr;
}

// "UI.MouseDown handler on <row> 'asset-12' in class `...'::<lambda_1>" or "panel update of class X in class
// `...'::<lambda_2>", for the log and the host.
std::string DescribeHandler(const HandlerSite& site, const std::type_info* code)
{
    std::string text = site.Event != EventId{0} ? EventName(site.Event) + " handler" : std::string(site.Boundary);
    if (site.Element)
    {
        text += std::format(" on <{}>", UIAttributeAccess::GetDebugTypeName(*site.Element));
        if (const std::string& id = site.Element->GetId(); !id.empty())
            text += std::format(" '{}'", id);
    }
    if (site.Type && site.Type != code)
        text += " of " + Logger::DemangleSymbol(site.Type->name());
    if (code)
        text += " in " + Logger::DemangleSymbol(code->name());
    return text;
}

// One handler is one boundary, one event and one piece of code, so every row of a list that shares a click
// handler counts as that one handler.
StringId HandlerIdentity(const HandlerSite& site, const std::type_info* code)
{
    return HashStringId(std::format("{}|{}|{}", site.Boundary, site.Event, code ? code->name() : ""));
}
} // namespace

void SetHandlerFaultHost(IHandlerFaultHost* host)
{
    FaultLedger& ledger = Ledger();
    std::lock_guard lock(ledger.Mutex);
    ledger.Host = host;
    ledger.FaultCounts.Clear();
    ledger.DumpRequests = 0;
}

std::uint64_t Detail::HandlerFaultCount()
{
    return g_FaultCount.load(std::memory_order_relaxed);
}

void ReportHandlerFault(const HandlerSite& site, const std::type_info* codeType, const char* what) noexcept
{
    g_FaultCount.fetch_add(1, std::memory_order_relaxed);
#if GE_DEBUG_INSTRUMENTATION
    // A developer under a debugger stops here. On Windows the catch block runs before the stack unwinds, so a
    // debugger shows the frames of the throw; on macOS and Linux it shows only this frame.
    // Without a debugger, the steps below run as in every build.
    if (Platform::IsDebuggerAttached())
        Platform::BreakIntoDebugger();
#endif
    try
    {
        const std::type_info* code = CodeTypeOf(site, codeType);
        const std::string handler = DescribeHandler(site, code);
        const std::string_view thrown =
            what ? std::string_view(what) : std::string_view("an exception that is not a std::exception");
        const HandlerFault fault{handler, thrown};

        FaultLedger& ledger = Ledger();
        IHandlerFaultHost* host = nullptr;
        std::uint32_t faults = 0;
        bool requestDump = false;
        {
            std::lock_guard lock(ledger.Mutex);
            host = ledger.Host;
            faults = ++ledger.FaultCounts.GetOrInsert(HandlerIdentity(site, code));
            requestDump = host && faults == 1 && ledger.DumpRequests < kMaxHandlerFaultDumps;
            if (requestDump)
                ++ledger.DumpRequests;
        }

        const std::string dumpPath = requestDump ? host->WriteFaultDump(fault) : std::string();
        if (faults <= kLoggedFaultsPerHandler)
        {
            const std::string report = dumpPath.empty() ? std::string("report it with this log")
                                                        : std::format("report it with the dump '{}'", dumpPath);
            const std::string_view countedNote =
                faults == kLoggedFaultsPerHandler ? " Later faults of this handler are counted, not logged." : "";
            Logger::Log::Error("UI handler failed: the {} threw \"{}\". The UI stopped the handler and went on. "
                               "This is a defect in the handler: {}.{}",
                               handler, thrown, report, countedNote);
        }
        if (host && faults == 1)
            host->NotifyUser(fault);
    }
    catch (...)
    {
        // The report itself failed (no memory for its text). The handler is stopped all the same.
    }
}

} // namespace GameEngine::UI

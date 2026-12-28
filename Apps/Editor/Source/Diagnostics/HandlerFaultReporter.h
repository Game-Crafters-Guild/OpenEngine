#pragma once

#include "UI/HandlerFaultGuard.h"

#include <string>

#if defined(_WIN32)
#include <cstdint>
#endif

namespace GameEngine::Editor
{

/// The notice that tells the user that a UI action failed: once for each failing handler in a session.
inline constexpr const char* kHandlerFaultNoticeTitle = "Action failed";
inline constexpr const char* kHandlerFaultNoticeText = "An action failed and was stopped. Your scene is still open. "
                                                       "Check your last change before you save. "
                                                       "Details are in the Log panel.";

/// The Editor's host of the UI fault guard (UI::IHandlerFaultHost), registered for the object's lifetime. It
/// writes the dump that the guard asks for into the Editor's dump folder (Windows only; elsewhere the log line is
/// the report) and shows the notice in the Scene View, or in a dialog when no Scene View is on screen.
class HandlerFaultReporter final : public UI::IHandlerFaultHost
{
  public:
    HandlerFaultReporter();
    ~HandlerFaultReporter() override;

    HandlerFaultReporter(const HandlerFaultReporter&) = delete;
    HandlerFaultReporter& operator=(const HandlerFaultReporter&) = delete;

    std::string WriteFaultDump(const UI::HandlerFault& fault) override;
    void NotifyUser(const UI::HandlerFault& fault) override;

#if defined(_WIN32)
  private:
    // Numbers this process's dumps, so two in the same second keep different names.
    std::uint32_t m_DumpsWritten = 0;
#endif
};

} // namespace GameEngine::Editor

// WindowDesc::FocusOnShow reaches the window, and a window created after one that
// does not take the focus takes it again by default. The windows stay hidden, so
// the test never takes the foreground from the person at the machine.
#include <gtest/gtest.h>

#include "Platform/Window.h"

#define GLFW_INCLUDE_NONE
#include <GLFW/glfw3.h>

namespace
{
using GameEngine::Platform::Window;
using GameEngine::Platform::WindowDesc;

class PlatformSession
{
  public:
    PlatformSession() : m_Initialized(Window::Initialize()) {}
    ~PlatformSession()
    {
        if (m_Initialized)
            Window::Terminate();
    }
    bool Initialized() const { return m_Initialized; }

  private:
    bool m_Initialized;
};

WindowDesc HiddenWindowDesc(bool focusOnShow)
{
    WindowDesc desc;
    desc.Title = "Window focus on show (hidden)";
    desc.Width = 80;
    desc.Height = 80;
    desc.StartHidden = true;
    desc.FocusOnShow = focusOnShow;
    return desc;
}

bool FocusesOnShow(const Window& window)
{
    return glfwGetWindowAttrib(window.GetGLFWHandle(), GLFW_FOCUS_ON_SHOW) == GLFW_TRUE;
}
} // namespace

TEST(WindowFocusOnShow, FocusOnShowFalseReachesTheWindowAndDoesNotCarryOver)
{
    PlatformSession session;
    ASSERT_TRUE(session.Initialized());

    Window unfocused;
    ASSERT_TRUE(unfocused.Create(HiddenWindowDesc(false)));
    EXPECT_FALSE(FocusesOnShow(unfocused)) << "FocusOnShow = false did not reach the window";

    Window next;
    ASSERT_TRUE(next.Create(HiddenWindowDesc(true)));
    EXPECT_TRUE(FocusesOnShow(next)) << "the previous window's FocusOnShow = false carried over";
}

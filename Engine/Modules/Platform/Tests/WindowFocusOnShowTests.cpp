// WindowDesc::FocusOnShow and WindowDesc::Decorated reach the window and do not carry over to the next
// one, and a placed window keeps its position. No window takes the focus; the one window that shows has
// no title bar and shows on no monitor.
#include <gtest/gtest.h>

#include "Platform/Window.h"
#include "WindowOutsideEveryMonitor.h"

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

bool HasTitleBar(const Window& window)
{
    return glfwGetWindowAttrib(window.GetGLFWHandle(), GLFW_DECORATED) == GLFW_TRUE;
}
} // namespace

TEST(WindowDecorated, DecoratedFalseReachesTheWindowAndDoesNotCarryOver)
{
    PlatformSession session;
    ASSERT_TRUE(session.Initialized());

    WindowDesc desc = HiddenWindowDesc(false);
    desc.Decorated = false;
    Window undecorated;
    ASSERT_TRUE(undecorated.Create(desc));
    EXPECT_FALSE(HasTitleBar(undecorated)) << "Decorated = false did not reach the window";

    Window next;
    ASSERT_TRUE(next.Create(HiddenWindowDesc(false)));
    EXPECT_TRUE(HasTitleBar(next)) << "the previous window's Decorated = false carried over";
}

// A shown window without a title bar stays outside every monitor. macOS moves a shown window with a
// title bar onto a monitor.
TEST(WindowDecorated, AShownWindowWithoutATitleBarKeepsAPositionOutsideEveryMonitor)
{
    PlatformSession session;
    ASSERT_TRUE(session.Initialized());
    if (glfwGetPlatform() == GLFW_PLATFORM_WAYLAND)
        GTEST_SKIP() << "a Wayland window has no position";

    WindowDesc desc = HiddenWindowDesc(false);
    desc.Title = "Window without a title bar (shown)";
    desc.StartHidden = false;
    desc.Decorated = false;
    desc.HasPosition = true;
    desc.X = GameEngine::Testing::XRightOfEveryMonitor();
    desc.Y = 0;

    Window window;
    ASSERT_TRUE(window.Create(desc));
    ASSERT_EQ(glfwGetWindowAttrib(window.GetGLFWHandle(), GLFW_VISIBLE), GLFW_TRUE);
    int x = 0;
    int y = 0;
    window.GetPosition(x, y);
    EXPECT_EQ(x, desc.X) << "the system moved the shown window onto a monitor";
    EXPECT_EQ(y, desc.Y) << "the system moved the shown window onto a monitor";
}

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

// A window placed outside every monitor stays there: the system does not pull it onto a monitor.
TEST(WindowFocusOnShow, APlacedWindowKeepsAPositionOutsideEveryMonitor)
{
    PlatformSession session;
    ASSERT_TRUE(session.Initialized());

    WindowDesc desc = HiddenWindowDesc(false);
    desc.HasPosition = true;
    desc.X = GameEngine::Testing::XRightOfEveryMonitor();
    desc.Y = 0;

    Window window;
    ASSERT_TRUE(window.Create(desc));
    int x = 0;
    int y = 0;
    window.GetPosition(x, y);
    EXPECT_EQ(x, desc.X) << "the window moved onto a monitor";
    EXPECT_EQ(y, desc.Y) << "the window moved onto a monitor";
}

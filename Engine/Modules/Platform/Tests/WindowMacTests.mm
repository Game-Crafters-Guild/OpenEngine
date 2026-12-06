// Window::Initialize registers ApplePersistenceIgnoreState in NSRegistrationDomain before GLFW
// starts AppKit, so an unexpected quit never blocks the next start on a reopen-windows alert.
#include "Platform/Window.h"

#include <gtest/gtest.h>

#import <Cocoa/Cocoa.h>

namespace
{
using GameEngine::Platform::Window;

NSString* const kIgnoreStateKey = @"ApplePersistenceIgnoreState";

class PlatformWindowSession
{
  public:
    PlatformWindowSession() : m_Initialized(Window::Initialize()) {}
    ~PlatformWindowSession()
    {
        if (m_Initialized)
            Window::Terminate();
    }

    PlatformWindowSession(const PlatformWindowSession&) = delete;
    PlatformWindowSession& operator=(const PlatformWindowSession&) = delete;

    bool IsInitialized() const { return m_Initialized; }

  private:
    bool m_Initialized;
};

id RegisteredIgnoreStateValue()
{
    NSDictionary* registrationDomain =
        [[NSUserDefaults standardUserDefaults] volatileDomainForName:NSRegistrationDomain];
    return [registrationDomain objectForKey:kIgnoreStateKey];
}
} // namespace

TEST(WindowStartupMac, RegistersApplePersistenceIgnoreStateBeforeAppKitStarts)
{
    @autoreleasepool
    {
        ASSERT_EQ(RegisteredIgnoreStateValue(), nil)
            << "ApplePersistenceIgnoreState was already in NSRegistrationDomain before Window::Initialize";

        __block bool willFinishLaunchingFired = false;
        __block bool registeredBeforeLaunch = false;
        id launchObserver = [[NSNotificationCenter defaultCenter]
            addObserverForName:NSApplicationWillFinishLaunchingNotification
                        object:nil
                         queue:nil
                    usingBlock:^(NSNotification*)
                    {
                        willFinishLaunchingFired = true;
                        id registeredValue = RegisteredIgnoreStateValue();
                        registeredBeforeLaunch =
                            registeredValue != nil && [registeredValue boolValue] == YES;
                    }];

        {
            PlatformWindowSession session;
            [[NSNotificationCenter defaultCenter] removeObserver:launchObserver];
            ASSERT_TRUE(session.IsInitialized());

            id registeredValue = RegisteredIgnoreStateValue();
            ASSERT_NE(registeredValue, nil)
                << "Window::Initialize did not register ApplePersistenceIgnoreState in NSRegistrationDomain";
            EXPECT_TRUE([registeredValue boolValue])
                << "ApplePersistenceIgnoreState was not registered as YES";
            EXPECT_TRUE([[NSUserDefaults standardUserDefaults] boolForKey:kIgnoreStateKey])
                << "NSUserDefaults did not return YES for ApplePersistenceIgnoreState";

            ASSERT_TRUE(willFinishLaunchingFired)
                << "NSApplicationWillFinishLaunchingNotification did not fire during Window::Initialize";
            EXPECT_TRUE(registeredBeforeLaunch)
                << "ApplePersistenceIgnoreState was not registered before AppKit finished launching";
        }
    }
}

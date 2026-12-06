// macOS window-level helpers for Platform::Window.
#import <Cocoa/Cocoa.h>

extern "C" {

// Set window always on top using NSWindow level
void GE_MacOS_SetWindowAlwaysOnTop(void* nsWindow, bool enable)
{
    @autoreleasepool {
        NSWindow* window = (__bridge NSWindow*)nsWindow;
        if (window) {
            [window setLevel:enable ? NSFloatingWindowLevel : NSNormalWindowLevel];
        }
    }
}

void GE_MacOS_FocusWindow(void* nsWindow)
{
    @autoreleasepool {
        NSWindow* window = (__bridge NSWindow*)nsWindow;
        if (!window)
        {
            return;
        }

        [NSApp activateIgnoringOtherApps:YES];
        [window makeKeyAndOrderFront:nil];
        [window makeMainWindow];
    }
}

void* GE_MacOS_InstallTitleBarRightClickMonitor(void* nsWindowPtr,
                                                void (*callback)(int, int, void*),
                                                void* userData)
{
    @autoreleasepool {
        NSWindow* window = (__bridge NSWindow*)nsWindowPtr;
        if (!window || !callback)
            return nullptr;

        id monitor = [NSEvent addLocalMonitorForEventsMatchingMask:NSEventMaskRightMouseDown
            handler:^NSEvent*(NSEvent* event) {
                if ([event window] != window)
                    return event;

                // Check if click is in the title bar (above the content view)
                NSPoint locInWindow = [event locationInWindow];
                NSRect contentRect = [[window contentView] frame];
                if (locInWindow.y > NSMaxY(contentRect))
                {
                    // Convert to screen coordinates
                    NSPoint screenPoint = [window convertPointToScreen:locInWindow];
                    callback(static_cast<int>(screenPoint.x),
                             static_cast<int>(screenPoint.y),
                             userData);
                }
                return event;
            }];
        return monitor ? (void*)[monitor retain] : nullptr;
    }
}

void GE_MacOS_RemoveTitleBarRightClickMonitor(void* monitor)
{
    if (!monitor)
        return;
    @autoreleasepool {
        id obj = (id)monitor;
        [NSEvent removeMonitor:obj];
        [obj release];
    }
}

// Register ApplePersistenceIgnoreState before AppKit starts so macOS skips
// persistent window restoration and its post-crash modal prompt.
void GE_MacOS_DisableWindowStateRestoration()
{
    @autoreleasepool {
        [[NSUserDefaults standardUserDefaults] registerDefaults:@{
            @"ApplePersistenceIgnoreState": @YES
        }];
    }
}

} // extern "C"

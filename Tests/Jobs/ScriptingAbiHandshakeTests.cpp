#include <gtest/gtest.h>
#include "Scripting/ScriptingTestHooks.h"
#include "Scripting/CoreCLRHost.h"
#include <limits>

using namespace GameEngine;

// The init-result seam exists only where GE_DEBUG_INSTRUMENTATION is 1, so these tests do too.
#if GE_DEBUG_INSTRUMENTATION

TEST(ScriptingAbiHandshake, HostStoresLastInitResult_NotFound) {
    SetCoreBridgeInitResultOverrideForTests(-3);
    CoreCLRHost host;
    // Should early-out due to test override, without needing runtime initialization
    bool ok = host.InitializeCoreBridge(L"Dummy.CoreBridge.dll");
    EXPECT_FALSE(ok);
    EXPECT_EQ(host.GetLastCoreBridgeInitResult(), -3);
    // Clear override
    SetCoreBridgeInitResultOverrideForTests((std::numeric_limits<int32_t>::max)());
}

TEST(ScriptingAbiHandshake, HostStoresLastInitResult_OtherError) {
    SetCoreBridgeInitResultOverrideForTests(-42);
    CoreCLRHost host;
    bool ok = host.InitializeCoreBridge(L"Dummy.CoreBridge.dll");
    EXPECT_FALSE(ok);
    EXPECT_EQ(host.GetLastCoreBridgeInitResult(), -42);
    SetCoreBridgeInitResultOverrideForTests((std::numeric_limits<int32_t>::max)());
}

#endif

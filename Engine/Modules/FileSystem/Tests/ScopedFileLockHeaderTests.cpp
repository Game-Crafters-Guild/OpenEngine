// The lock header brings no platform names: an unqualified engine GUID under a using-directive compiles after it.
#include "FileSystem/ScopedFileLock.h"

#include <gtest/gtest.h>

#include "AssetCore/GUID.h"

namespace
{
using namespace GameEngine;

TEST(ScopedFileLockHeader, UnqualifiedEngineGuidCompilesAfterTheLockHeader)
{
    const GUID none = GUID::Null();
    EXPECT_TRUE(none.IsNull());
}

} // namespace

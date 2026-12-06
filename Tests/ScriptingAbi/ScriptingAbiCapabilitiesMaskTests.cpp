#include "gtest/gtest.h"
#include "Scripting/ScriptingABI.h"

TEST(ScriptingAbi_CapabilitiesMask, ReportsDomainSwapBit)
{
    uint32_t mask = 0xFFFFFFFFu;
    GE_Result rc = GE_Capabilities(&mask);
    ASSERT_EQ(rc, GE_Result_Ok);

    // The mask can hold more bits. This test checks only the domain swap bit.
    EXPECT_NE(mask & GE_Cap_HasDomainSwap, 0u);
}


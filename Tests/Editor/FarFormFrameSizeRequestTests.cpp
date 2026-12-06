// The frameSize parameter of bake_far_form. A value wider than 32 bits must not wrap into a frame size that the
// request did not name.

#include <gtest/gtest.h>

#include "Assets/FarRepresentationCache.h"
#include "DebugServer/FarRepresentation/FarFormFrameSizeRequest.h"

#include <nlohmann/json.hpp>

#include <cstdint>

namespace
{
using GameEngine::kFarFormLargestFrameSize;
using GameEngine::Editor::FarFormFrameSizeRequest;
using json = nlohmann::json;

// The value's low 32 bits are the largest frame size, so a read that narrows first would take it.
TEST(FarFormFrameSizeRequestTests, AValueAboveTheLargestFrameSizeIsRefusedBeforeItIsNarrowed)
{
    const std::uint64_t wide = (std::uint64_t{1} << 32) + kFarFormLargestFrameSize;
    const FarFormFrameSizeRequest refused(json{{"frameSize", wide}});
    EXPECT_FALSE(refused.Error().empty());
    EXPECT_FALSE(refused.FrameSize().has_value());

    const FarFormFrameSizeRequest largest(json{{"frameSize", kFarFormLargestFrameSize}});
    ASSERT_TRUE(largest.Error().empty()) << largest.Error();
    EXPECT_EQ(largest.FrameSize(), kFarFormLargestFrameSize);
}

} // namespace

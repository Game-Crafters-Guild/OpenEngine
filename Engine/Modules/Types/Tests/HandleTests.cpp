#include "Types/Handle.h"

#include <gtest/gtest.h>

#include <concepts>
#include <cstdint>
#include <limits>
#include <type_traits>

namespace
{

struct RedTag
{
};
struct BlueTag
{
};
using RedHandle = GameEngine::Handle<RedTag>;
using BlueHandle = GameEngine::Handle<BlueTag>;

static_assert(sizeof(RedHandle) == 8 && alignof(RedHandle) == 4);
static_assert(std::is_trivially_copyable_v<RedHandle>);
static_assert(std::is_standard_layout_v<RedHandle>);

// Two kinds do not convert into each other, into an integer or from one, and do not compare.
static_assert(!std::is_convertible_v<RedHandle, BlueHandle>);
static_assert(!std::is_constructible_v<BlueHandle, RedHandle>);
static_assert(!std::is_convertible_v<RedHandle, std::uint64_t>);
static_assert(!std::is_convertible_v<RedHandle, bool>);
static_assert(!std::is_convertible_v<std::uint64_t, RedHandle>);
static_assert(!std::equality_comparable_with<RedHandle, BlueHandle>);
static_assert(std::equality_comparable<RedHandle>);

} // namespace

TEST(Handle, DefaultHandleIsNone)
{
    constexpr RedHandle none{};
    EXPECT_FALSE(none.IsValid());
    EXPECT_EQ(none.Index(), 0u);
    EXPECT_EQ(none.Version(), 0u);
    EXPECT_FALSE(RedHandle(7, 0).IsValid()) << "a version of 0 names nothing";
    EXPECT_TRUE(RedHandle(0, 1).IsValid());
}

TEST(Handle, EqualityComparesIndexAndVersion)
{
    EXPECT_EQ(RedHandle(3, 1), RedHandle(3, 1));
    EXPECT_NE(RedHandle(3, 1), RedHandle(3, 2));
    EXPECT_NE(RedHandle(3, 1), RedHandle(4, 1));
}

TEST(Handle, KeepsTheLastVersionAndIndex)
{
    constexpr std::uint32_t kLast = std::numeric_limits<std::uint32_t>::max();
    constexpr RedHandle last(kLast, kLast);
    EXPECT_TRUE(last.IsValid());
    EXPECT_EQ(last.Index(), kLast);
    EXPECT_EQ(last.Version(), kLast);
    EXPECT_NE(last, RedHandle(kLast, 1));
}

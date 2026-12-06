// ECS::EntityHandle: the text form "index:version", the 64-bit value, the explicit bool test, no
// conversion from a raw number, and avalanching hash metadata for flat hash tables.

#include "ECS/ECS.h"
#include "Types/Types.h"

#include <cstdint>
#include <optional>
#include <string>
#include <type_traits>

#include <ankerl/unordered_dense.h>
#include <gtest/gtest.h>

using namespace GameEngine::ECS;

namespace
{

constexpr EntityIndex kLargestIndex = static_cast<EntityIndex>(kMaxEntities - 1);
constexpr EntityVersion kLargestVersion = kMaxEntityVersion;

} // namespace

TEST(EntityHandleTest, TextIsIndexColonVersion)
{
    EXPECT_EQ(EntityHandle(5123, 1).ToString(), "5123:1");
    EXPECT_EQ(EntityHandle(0, 7).ToString(), "0:7");
    EXPECT_EQ(EntityHandle{}.ToString(), "0:0");
    EXPECT_EQ(EntityHandle(kLargestIndex, kLargestVersion).ToString(),
              std::to_string(kLargestIndex) + ":" + std::to_string(kLargestVersion));
}

TEST(EntityHandleTest, ParseReadsTheTextThatToStringWrites)
{
    for (const EntityHandle handle : {EntityHandle{}, EntityHandle(5123, 1), EntityHandle(0, 1),
                                      EntityHandle(kLargestIndex, kLargestVersion)})
    {
        const std::optional<EntityHandle> parsed = EntityHandle::Parse(handle.ToString());
        ASSERT_TRUE(parsed.has_value()) << handle.ToString();
        EXPECT_EQ(*parsed, handle) << handle.ToString();
    }
}

TEST(EntityHandleTest, ParseRefusesTextThatIsNotAHandle)
{
    const std::string pastIndex = std::to_string(uint64_t{kLargestIndex} + 1) + ":1";
    const std::string pastVersion = "1:" + std::to_string(uint64_t{kLargestVersion} + 1);
    const std::string zeroBeforeIndex = "0" + std::to_string(kLargestIndex) + ":1";
    const std::string zeroBeforeVersion = "1:0" + std::to_string(kLargestVersion);
    const std::string noVersion = std::to_string(kLargestIndex) + ":0";
    for (const std::string& text : {std::string(""), std::string("5123"), std::string("5123:"), std::string(":1"),
                                    std::string("5123:1:2"), std::string(" 5123:1"), std::string("5123:1 "),
                                    std::string("5123 :1"), std::string("-1:1"), std::string("+1:1"),
                                    std::string("0x10:1"), std::string("a:1"), std::string("1:b"),
                                    std::string("99999999999999999999999:1"), pastIndex, pastVersion,
                                    zeroBeforeIndex, zeroBeforeVersion, noVersion})
    {
        EXPECT_FALSE(EntityHandle::Parse(text).has_value()) << '"' << text << '"';
    }
}

TEST(EntityHandleTest, BitsKeepTheOrderOfHandles)
{
    const EntityHandle older(9, 1);
    const EntityHandle newer(2, 3);
    EXPECT_EQ(EntityHandle{}.Bits(), 0u);
    EXPECT_EQ(older < newer, older.Bits() < newer.Bits());
    EXPECT_EQ(newer < older, newer.Bits() < older.Bits());
}

TEST(EntityHandleTest, BitsHoldTheIndexLowAndTheVersionAbove)
{
    constexpr uint64_t kConstantBits = EntityHandle(kLargestIndex, 5).Bits();
    const EntityHandle handle(kLargestIndex, 5);
    EXPECT_EQ(handle.Bits(), (uint64_t{5} << 32) | kLargestIndex);
    EXPECT_EQ(kConstantBits, handle.Bits());
}

TEST(EntityHandleTest, FromBitsGivesBackTheHandleOfBits)
{
    const EntityHandle handle(1048574, 4095);
    EXPECT_EQ(EntityHandle::FromBits(handle.Bits()), handle);
    EXPECT_EQ(EntityHandle::FromBits(0), EntityHandle{});
}

// A handle is not a number: `uint64_t value = handle;` and `bool alive = handle;` do not compile,
// and a condition still tests the handle.
TEST(EntityHandleTest, OnlyAConditionConvertsAHandleToBool)
{
    EXPECT_FALSE((std::is_convertible_v<EntityHandle, bool>));
    EXPECT_FALSE((std::is_convertible_v<EntityHandle, uint64_t>));
    EXPECT_TRUE((std::is_constructible_v<bool, EntityHandle>));

    const EntityHandle handle(4, 2);
    EXPECT_TRUE(handle ? true : false);
    EXPECT_FALSE(EntityHandle{} ? true : false);
}

template <typename T>
concept HasPackedId = requires(const T& handle) { handle.id; };

// A raw number is not a handle: no constructor takes one and no member exposes the packed value.
TEST(EntityHandleTest, ANumberIsNotAHandle)
{
    EXPECT_FALSE((std::is_constructible_v<EntityHandle, uint32_t>));
    EXPECT_FALSE((std::is_constructible_v<EntityHandle, uint64_t>));
    EXPECT_FALSE(HasPackedId<EntityHandle>);
}

// EntityHandleHash mixes all 64 handle bits with SplitMix64, so flat hash tables
// (FastHashMap / FastHashSet) recognize it as avalanching and skip a second mix pass.
TEST(EntityHandleTest, EntityHandleHashDeclaresAvalanchingForFlatHashTables)
{
    using MapHasher = GameEngine::FastHashMap<EntityHandle, int, EntityHandleHash>::hasher;
    using SetHasher = GameEngine::FastHashSet<EntityHandle, EntityHandleHash>::hasher;
    EXPECT_TRUE((ankerl::unordered_dense::hash_is_avalanching_v<EntityHandleHash>));
    EXPECT_TRUE((ankerl::unordered_dense::hash_is_avalanching_v<MapHasher>));
    EXPECT_TRUE((ankerl::unordered_dense::hash_is_avalanching_v<SetHasher>));

    GameEngine::FastHashMap<EntityHandle, int, EntityHandleHash> valuesByHandle;
    const EntityHandle first(1, 1);
    const EntityHandle recycled(1, 2);
    const EntityHandle other(2, 1);
    valuesByHandle.emplace(first, 10);
    valuesByHandle.emplace(recycled, 20);
    valuesByHandle.emplace(other, 30);
    EXPECT_EQ(valuesByHandle.at(first), 10);
    EXPECT_EQ(valuesByHandle.at(recycled), 20);
    EXPECT_EQ(valuesByHandle.at(other), 30);
}

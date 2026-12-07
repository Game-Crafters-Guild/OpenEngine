#include "Types/StringHash.h"

#include "Types/Types.h"

#include <gtest/gtest.h>

#include <functional>
#include <string>
#include <string_view>

namespace
{

using GameEngine::FastHashMap;
using GameEngine::StringHash;

// A key and a view of the same characters hash alike, so a map finds a key from a view without a string.
TEST(StringHash, AMapFindsANarrowKeyFromAView)
{
    FastHashMap<std::string, int, StringHash, std::equal_to<>> map;
    map.emplace("Assets/Textures/stone.png", 7);
    const auto found = map.find(std::string_view("Assets/Textures/stone.png"));
    ASSERT_NE(found, map.end());
    EXPECT_EQ(found->second, 7);
    EXPECT_EQ(StringHash{}(std::string("stone")), StringHash{}(std::string_view("stone")));
}

TEST(StringHash, AMapFindsAWideKeyFromAView)
{
    FastHashMap<std::wstring, int, StringHash, std::equal_to<>> map;
    map.emplace(L"C:\\Project\\Assets\\stone.png", 7);
    const auto found = map.find(std::wstring_view(L"C:\\Project\\Assets\\stone.png"));
    ASSERT_NE(found, map.end());
    EXPECT_EQ(found->second, 7);
    EXPECT_EQ(StringHash{}(std::wstring(L"stone")), StringHash{}(std::wstring_view(L"stone")));
}

} // namespace

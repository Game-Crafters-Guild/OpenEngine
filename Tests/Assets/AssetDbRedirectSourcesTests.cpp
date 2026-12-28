// Which GUIDs redirect to an asset, asked between changes of the redirects.

#include "AssetDatabase/AssetStore_TextJsonl.h"
#include "Memory/AllocationCountScope.h"
#include "Memory/Testing/EngineAllocationsCounted.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

namespace GameEngine::AssetDatabase
{
namespace
{

GUID NumberedGuid(int number)
{
    char text[40];
    std::snprintf(text, sizeof(text), "aaaaaaaa-0000-4000-8000-%012x", number);
    return GUID(text);
}

std::vector<GUID> SourcesOf(const AssetStore_TextJsonl& store, const GUID& target)
{
    std::vector<GUID> sources;
    store.VisitRedirectSourcesTo(target,
                                 [&sources](const GUID& source)
                                 {
                                     sources.push_back(source);
                                     return false;
                                 });
    std::sort(sources.begin(), sources.end());
    return sources;
}

} // namespace

TEST(AssetDbRedirectSources, AnAnswerFollowsEachChange)
{
    AssetStore_TextJsonl store(nullptr);
    const GUID first = NumberedGuid(1);
    const GUID second = NumberedGuid(2);
    const GUID crate = NumberedGuid(3);
    const GUID barrel = NumberedGuid(4);

    ASSERT_TRUE(store.AddRedirect(first, crate, nullptr));
    EXPECT_EQ(SourcesOf(store, crate), std::vector<GUID>{first});
    ASSERT_TRUE(store.AddRedirect(second, crate, nullptr));
    EXPECT_EQ(SourcesOf(store, crate), (std::vector<GUID>{first, second}));

    ASSERT_TRUE(store.AddRedirect(first, barrel, nullptr));
    EXPECT_EQ(SourcesOf(store, crate), std::vector<GUID>{second}) << "the redirect has another target now";
    EXPECT_EQ(SourcesOf(store, barrel), std::vector<GUID>{first});

    ASSERT_TRUE(store.AddRedirect(crate, barrel, nullptr));
    EXPECT_EQ(SourcesOf(store, barrel), (std::vector<GUID>{first, second, crate}));

    ASSERT_TRUE(store.RemoveRedirect(second, nullptr));
    EXPECT_TRUE(SourcesOf(store, crate).empty());
    EXPECT_EQ(SourcesOf(store, barrel), (std::vector<GUID>{first, crate}));
}

// A folder that moves adds a redirect and asks for the sources once for each of its files.
TEST(AssetDbRedirectSources, AQuestionAfterAChangeDoesNotReadEachRedirect)
{
    if (!Memory::Testing::kEngineAllocationsCounted)
        GTEST_SKIP() << Memory::Testing::kEngineAllocationsNotCounted;
    constexpr int kRedirects = 1000;
    AssetStore_TextJsonl store(nullptr);
    for (int number = 1; number <= kRedirects; ++number)
        ASSERT_TRUE(store.AddRedirect(NumberedGuid(number), NumberedGuid(kRedirects + number), nullptr));
    ASSERT_EQ(SourcesOf(store, NumberedGuid(kRedirects + 1)).size(), 1u);

    const GUID from = NumberedGuid(0x10000);
    const GUID to = NumberedGuid(0x20000);
    const Memory::AllocationCountScope scope(Memory::CountWindow::ThisThread);
    store.AddRedirect(from, to, nullptr);
    const std::vector<GUID> sources = SourcesOf(store, to);
    const std::uint64_t allocations = scope.Count();
    EXPECT_EQ(sources, std::vector<GUID>{from});
    EXPECT_GT(allocations, 0u) << "the list of the answer is not counted";
    EXPECT_LT(allocations, static_cast<std::uint64_t>(kRedirects) / 10) << "the whole reverse table was built again";
}

} // namespace GameEngine::AssetDatabase

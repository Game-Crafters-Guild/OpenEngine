#include <gtest/gtest.h>

#include "Engine/Rendering/KeptViewNames.h"
#include "Memory/AllocationCountScope.h"

#include <cstdint>
#include <string>

using namespace GameEngine;
using namespace GameEngine::Engine::Renderer;

namespace
{

constexpr Rendering::ViewId kViewA = 1;
constexpr Rendering::ViewId kViewB = 2;
constexpr KeptViewNames::NameKey kKey{7, 11};

// Asks for the name of (view, key) and counts the calls of the builder in `builds`.
const std::string& NameOf(KeptViewNames& names, Rendering::ViewId view, KeptViewNames::NameKey key, int& builds)
{
    return names.GetOrBuild(view, key,
                            [view, &builds](std::string& name)
                            {
                                ++builds;
                                name = "Pass.View" + std::to_string(view) + ".WithATextLongerThanTheSmallBuffer";
                            });
}

} // namespace

TEST(KeptViewNamesTests, ANameIsBuiltOnceForItsKeyAndTheSameStringIsHandedOutAgain)
{
    KeptViewNames names;
    int builds = 0;
    const std::string& first = NameOf(names, kViewA, kKey, builds);
    const std::string& again = NameOf(names, kViewA, kKey, builds);
    EXPECT_EQ(builds, 1) << "the builder ran again for a kept key";
    EXPECT_EQ(&first, &again) << "the second call handed out another string";
    EXPECT_EQ(first, "Pass.View1.WithATextLongerThanTheSmallBuffer");
    const std::string& otherSecondWord = NameOf(names, kViewA, KeptViewNames::NameKey{7, 12}, builds);
    EXPECT_EQ(builds, 2) << "two keys that differ in one word shared a name";
    EXPECT_NE(&first, &otherSecondWord);
}

TEST(KeptViewNamesTests, AWarmLookupAsksForNoMemory)
{
    KeptViewNames names;
    int builds = 0;
    (void)NameOf(names, kViewA, kKey, builds);
    (void)NameOf(names, kViewB, kKey, builds);
    uint64_t requests = 0;
    {
        const Memory::AllocationCountScope warm(Memory::CountWindow::ThisThread);
        (void)NameOf(names, kViewA, kKey, builds);
        (void)NameOf(names, kViewB, kKey, builds);
        requests = warm.Count();
    }
    EXPECT_EQ(requests, 0u) << "a lookup of kept names asked for memory";
    EXPECT_EQ(builds, 2);
}

TEST(KeptViewNamesTests, EraseViewErasesTheViewsNamesAndKeepsAnotherViewsNamesInPlace)
{
    KeptViewNames names;
    int builds = 0;
    (void)NameOf(names, kViewA, kKey, builds);
    const std::string& kept = NameOf(names, kViewB, kKey, builds);
    names.EraseView(kViewA);
    EXPECT_EQ(&NameOf(names, kViewB, kKey, builds), &kept) << "the erase of one view moved another view's name";
    EXPECT_EQ(builds, 2) << "the erase of one view erased another view's name";
    (void)NameOf(names, kViewA, kKey, builds);
    EXPECT_EQ(builds, 3) << "the erased view's name was still kept";
}

TEST(KeptViewNamesTests, ClearErasesTheNamesOfEveryView)
{
    KeptViewNames names;
    int builds = 0;
    (void)NameOf(names, kViewA, kKey, builds);
    (void)NameOf(names, kViewB, kKey, builds);
    names.Clear();
    (void)NameOf(names, kViewA, kKey, builds);
    (void)NameOf(names, kViewB, kKey, builds);
    EXPECT_EQ(builds, 4) << "a name was kept across Clear";
}

// The reference rule of GetOrBuild: a name stays at its address while other keys are added and other views erased.
TEST(KeptViewNamesTests, AKeptNameStaysAtItsAddressWhileOtherNamesAreAddedAndErased)
{
    KeptViewNames names;
    int builds = 0;
    const std::string& held = NameOf(names, kViewA, kKey, builds);
    const char* const heldText = held.c_str();
    for (uint64_t key = 0; key < 1000; ++key)
        (void)NameOf(names, kViewB, KeptViewNames::NameKey{key, 0}, builds);
    names.EraseView(kViewB);
    EXPECT_EQ(&NameOf(names, kViewA, kKey, builds), &held) << "the name moved while the table grew";
    EXPECT_EQ(held.c_str(), heldText) << "the name's text moved while the table grew";
    EXPECT_EQ(held, "Pass.View1.WithATextLongerThanTheSmallBuffer");
    (void)NameOf(names, kViewB, KeptViewNames::NameKey{0, 0}, builds);
    EXPECT_EQ(builds, 1002) << "the erase of view B erased view A's name too, or kept a name of view B";
}

TEST(KeptViewNamesTests, ABuilderThatAddsOtherNamesToTheSameTableGetsItsOwnName)
{
    constexpr Rendering::ViewId kEarlierView = 0;
    KeptViewNames names;
    int builds = 0;
    // The names of view B are erased again, so the builder below adds names without a new allocation of the table.
    for (uint64_t key = 0; key < 64; ++key)
        (void)NameOf(names, kViewB, KeptViewNames::NameKey{key, 0}, builds);
    names.EraseView(kViewB);
    const std::string& built = names.GetOrBuild(kViewA, kKey,
                                                [&names, &builds](std::string& name)
                                                {
                                                    for (uint64_t key = 0; key < 8; ++key)
                                                        (void)NameOf(names, kEarlierView, {key, 0}, builds);
                                                    name = "Pass.ViewA.BuiltWhileTheTableGrew";
                                                });
    EXPECT_EQ(built, "Pass.ViewA.BuiltWhileTheTableGrew") << "GetOrBuild handed out another key's name";
    EXPECT_EQ(&NameOf(names, kViewA, kKey, builds), &built) << "the name handed out is not the kept name";
}

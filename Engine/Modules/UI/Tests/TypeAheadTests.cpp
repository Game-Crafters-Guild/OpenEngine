#include "Input/KeyCodes.h"
#include "UI/TypeAhead.h"

#include <gtest/gtest.h>

#include <array>

namespace
{
using namespace GameEngine;
using namespace std::chrono_literals;
using UI::TypeAhead;

constexpr std::array<const char*, 6> kLabels = {"Zebra", "apple", nullptr, "Zoo", "\xC3\x96l", "3 cubes"};

const char* LabelAt(int index)
{
    return kLabels[static_cast<size_t>(index)];
}

struct Typist
{
    TypeAhead Search;
    TypeAhead::Clock::time_point Now{};

    int Type(int key, int selected, std::chrono::milliseconds after = 100ms)
    {
        Now += after;
        return Search.Find(key, static_cast<int>(kLabels.size()), selected, LabelAt, Now).value_or(-1);
    }
};

TEST(TypeAheadTests, AKeyFindsTheFirstLabelAndTheSameKeyTheNextOne)
{
    Typist typist;
    EXPECT_EQ(typist.Type(Input::kKeyCode_Z, 1), 0) << "the first match, wherever the selection is";
    EXPECT_EQ(typist.Type(Input::kKeyCode_Z, 0), 3);
    EXPECT_EQ(typist.Type(Input::kKeyCode_Z, 3), 0) << "after the last match comes the first one";
    EXPECT_EQ(typist.Type(Input::kKeyCode_Z, 0, TypeAhead::kRepeatWindow + 1ms), 0) << "after a pause the search starts again";
    typist.Search.Reset();
    EXPECT_EQ(typist.Type(Input::kKeyCode_Z, 0), 0) << "and also after a change of the items";
}

TEST(TypeAheadTests, OnlyALatinLetterOrADigitFindsAnItem)
{
    Typist typist;
    EXPECT_EQ(typist.Type(Input::kKeyCode_A, -1), 1);
    EXPECT_EQ(typist.Type(Input::kKeyCode_3, -1), 5);
    EXPECT_EQ(typist.Type(Input::kKeyCode_Q, -1), -1);
    EXPECT_EQ(typist.Type(Input::kKeyCode_Space, -1), -1);
    EXPECT_EQ(typist.Search.Find(Input::kKeyCode_A, 0, -1, LabelAt, typist.Now), std::nullopt) << "an empty list";
}
} // namespace

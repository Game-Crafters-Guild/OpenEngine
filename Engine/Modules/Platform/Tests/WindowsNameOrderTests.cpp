#if defined(_WIN32)

#include "Platform/Process.h"
#include "Platform/WindowsNameOrder.h"
#include "TestEnvVar.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

using GameEngine::Platform::CompareWindowsNames;

namespace
{

// The entries of an environment block: each ends with a null, and one more null ends the block.
std::vector<std::wstring> EntriesOf(const std::wstring& block)
{
    std::vector<std::wstring> entries;
    for (std::wstring_view rest = block; !rest.empty() && rest.front() != L'\0';)
    {
        entries.emplace_back(rest.substr(0, rest.find(L'\0')));
        rest.remove_prefix(entries.back().size() + 1);
    }
    return entries;
}

} // namespace

TEST(WindowsNameOrder, OnlyTheLetterCaseOfANameIsFree)
{
    EXPECT_TRUE(CompareWindowsNames(L"Path", L"PATH") == 0);
    EXPECT_TRUE(CompareWindowsNames(L"\u00C9tage.txt", L"\u00E9tage.txt") == 0) << "an accented letter";
    EXPECT_TRUE(CompareWindowsNames(L"Stra\u00DFe", L"Strasse") != 0) << "the sharp s and two letters";
    EXPECT_TRUE(CompareWindowsNames(L"STRA\u1E9EE", L"Stra\u00DFe") != 0) << "the two sharp s";
    EXPECT_TRUE(CompareWindowsNames(L"\u0130.txt", L"i.txt") != 0) << "the capital i with a dot";
    EXPECT_TRUE(CompareWindowsNames(L"E\u0301tage.txt", L"\u00C9tage.txt") != 0) << "the accent as a sign of its own";
}

TEST(WindowsNameOrder, AShorterNameComesFirst)
{
    EXPECT_TRUE(CompareWindowsNames(L"temp", L"TEMPLATE") < 0);
    EXPECT_TRUE(CompareWindowsNames(L"TEMPLATE", L"temp") > 0);
    EXPECT_TRUE(CompareWindowsNames({}, L"TEMP") < 0);
    EXPECT_TRUE(CompareWindowsNames({}, {}) == 0);
}

// A child would else get the variable twice, with its two values.
TEST(WindowsNameOrder, AnEditReplacesAnInheritedVariableInOtherLetters)
{
    const GameEngine::Testing::ScopedEnvVar inherited("GE_NAME_ORDER_TEST", "old");
    const std::array edits{GameEngine::Platform::EnvironmentEdit{"ge_name_order_test", "new"}};
    const std::optional<std::wstring> block = GameEngine::Platform::BuildChildEnvironmentBlock(edits);
    ASSERT_TRUE(block.has_value());

    const std::vector<std::wstring> entries = EntriesOf(*block);
    EXPECT_EQ(std::ranges::count(entries, L"ge_name_order_test=new"), 1);
    EXPECT_EQ(std::ranges::count(entries, L"GE_NAME_ORDER_TEST=old"), 0);
}

#endif // _WIN32

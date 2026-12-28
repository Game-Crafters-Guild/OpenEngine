// What the scenes and the import settings of a project find after people renamed, moved, replaced and merged its files. Each
// order of steps runs on a registry that takes the GUID of a file from its name, and on one that takes it from its row.
#include "AssetOrders/MergedOrders.h"
#include "GitFolder.h"
#include "TestTempDir.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <filesystem>
#include <iterator>
#include <string>
#include <vector>

namespace GameEngine::AssetOrders
{
namespace
{

using enum Outcome;

struct MarkedOrder
{
    MergedOrder Order;
    Outcome FromNames;
    Outcome FromRows;
};

// The steps are described at OrderedProject. The two marks are the worst fault with GUIDs from the names, as in every project
// today, and with GUIDs from the rows. Step 6 of the design "finish-in-the-table-2" gives every project the rows. An order
// that is wrong from the rows too has a word for its repair:
//   scan     step 3b: the rename finds the entry that a scan made for the same file
//   id       step 5b: the file id says which file moved
//   content  step 5b: the content says it for a file that git brings
//   new      step 5b: a new file at the name of a lost asset is that asset
//   over     step 5b: a file that moves over another one keeps its GUID
const MarkedOrder kOrders[] = {
    // One person at work.
    {{">ac", "", "", Arrival::Closed, ""}, Right, Right},
    {{">ac S >cf", "", "", Arrival::Closed, ""}, Right, Right},
    {{">ac S >ca", "", "", Arrival::Closed, ""}, Right, Right},
    {{">ac C", "", "", Arrival::Closed, ""}, Right, Right},
    {{">ac C >cf", "", "", Arrival::Closed, "S"}, Right, Right},
    {{"~a >ac ~c", "", "", Arrival::Closed, ""}, Right, Right},
    {{".>ac", "", "", Arrival::Closed, ""}, Right, Right},
    {{".>ac S .>cf", "", "", Arrival::Closed, ""}, Right, Right},
    {{".~a", "", "", Arrival::Closed, ""}, Right, Right},
    {{"[ac", "", "", Arrival::Closed, ""}, ShowsNothing, ShowsNothing}, // scan
    {{"{ac", "", "", Arrival::Closed, ""}, ShowsNothing, ShowsNothing}, // scan
    {{">ac S [ba", "", "", Arrival::Closed, ""}, ShowsAnotherPicture, ShowsNothing}, // scan
    {{">ac S {ba", "", "", Arrival::Closed, ""}, ShowsAnotherPicture, ShowsNothing}, // scan
    {{"-b [ab", "", "", Arrival::Closed, ""}, ShowsNothing, ShowsNothing}, // scan
    {{">a3 [ba >3b", "", "", Arrival::Closed, ""}, ShowsAnotherPicture, ShowsNothing}, // scan
    {{")ac", "", "", Arrival::Closed, ""}, ShowsNothing, ShowsNothing}, // id
    {{"(ac", "", "", Arrival::Closed, ""}, ShowsNothing, ShowsNothing}, // id
    {{"=a", "", "", Arrival::Closed, ""}, Right, Right},
    {{">ac +a =a", "", "", Arrival::Closed, ""}, ShowsAnotherPicture, Right},
    {{">ac +a", "", "", Arrival::Closed, ""}, ShowsAnotherPicture, Right},
    {{">ac .+a", "", "", Arrival::Closed, ""}, ShowsAnotherPicture, Right},
    {{">ac +a", "", "", Arrival::Closed, ".>ce"}, ShowsAnotherPicture, Right},
    {{"-a S +a", "", "", Arrival::Closed, ""}, Right, ShowsNothing}, // new
    {{"S >ab", "", "", Arrival::Closed, ""}, ShowsNothing, ShowsNothing}, // over
    {{".>ab", "", "", Arrival::Closed, ""}, ShowsNothing, ShowsNothing}, // over
    {{">bc >ab", "", "", Arrival::Closed, ""}, ShowsAnotherPicture, Right},
    {{".>bc .>ab", "", "", Arrival::Closed, ""}, ShowsAnotherPicture, Right},
    {{">a3 >ba >3b", "", "", Arrival::Closed, ""}, ShowsAnotherPicture, Right},
    {{".>a3 .>ba .>3b", "", "", Arrival::Closed, ""}, ShowsAnotherPicture, Right},
    {{">a1 S >1a", "", "", Arrival::Closed, ""}, Right, Right},
    {{">a1 +a", "", "", Arrival::Closed, ""}, ShowsNothing, Right},
    {{">a1 S +a", "", "", Arrival::Closed, ""}, ShowsNothing, ShowsNothing}, // new
    {{">a2 >2a", "", "", Arrival::Closed, ""}, Right, Right},
    {{"]ae", "", "", Arrival::Closed, ""}, Right, Right},
    {{"}ae", "", "", Arrival::Closed, ""}, ShowsNothing, ShowsNothing}, // id
    {{".]ae", "", "", Arrival::Closed, ""}, Right, Right},
    {{"-d ]ae ]ec", "", "", Arrival::Closed, ""}, Right, Right},
    {{"]ae +a", "", "", Arrival::Closed, ""}, ShowsAnotherPicture, Right},
    {{"]ae S ]ea", "", "", Arrival::Closed, ""}, Right, Right},
    {{"]ae C", "", "", Arrival::Closed, ""}, Right, Right},
    // A colleague's work arrives in each way.
    {{"", ">ac", "", Arrival::Closed, ""}, Right, Right},
    {{"", ">ac", "", Arrival::TableFirst, ""}, LostPartOrSetting, Right},
    {{"", ">ac", "", Arrival::FilesFirst, ""}, LostPartOrSetting, Right},
    {{"", ">ac >bf", "", Arrival::HalfOfTheFilesFirst, ""}, LostPartOrSetting, Right},
    {{"", ">ac", "", Arrival::OldNamesLast, ""}, LostPartOrSetting, Right},
    {{"", ">ac", "", Arrival::DeletesReportedLast, ""}, LostPartOrSetting, Right},
    {{"", ">ac", ">bf", Arrival::TheirsBefore, ""}, LostPartOrSetting, Right},
    {{"", ">ac +a", "", Arrival::Closed, ""}, ShowsAnotherPicture, Right},
    {{"", ">ac +a", "", Arrival::TableFirst, ""}, ShowsAnotherPicture, Right},
    {{"", ">ac +a", "", Arrival::FilesFirst, ""}, ShowsAnotherPicture, Right},
    {{"", ">ac +a", "", Arrival::OldNamesLast, ""}, ShowsAnotherPicture, Right},
    {{"", ">bc >ab", "", Arrival::Closed, ""}, ShowsAnotherPicture, Right},
    {{"", ">bc >ab", "", Arrival::TableFirst, ""}, ShowsAnotherPicture, Right},
    {{"", ">bc >ab", "", Arrival::HalfOfTheFilesFirst, ""}, ShowsAnotherPicture, Right},
    {{"", ">bc >ab", "~d", Arrival::TheirsBefore, ""}, ShowsAnotherPicture, Right},
    {{"", ">a3 >ba >3b", "", Arrival::TableFirst, ""}, ShowsAnotherPicture, Right},
    {{"", "]ae", "", Arrival::Closed, ""}, Right, Right},
    {{"", "]ae", "", Arrival::TableFirst, ""}, LostPartOrSetting, Right},
    {{"", "]ae", "", Arrival::FilesFirst, ""}, LostPartOrSetting, Right},
    {{"", "]ae", "", Arrival::OldNamesLast, ""}, LostPartOrSetting, Right},
    {{"", ">ac ~c", "", Arrival::TableFirst, ""}, LostPartOrSetting, Right},
    {{"", ".>ac", "", Arrival::TableFirst, ""}, ShowsNothing, ShowsNothing}, // content
    {{"", ")ac", "", Arrival::FilesFirst, ""}, ShowsNothing, ShowsNothing}, // id
    {{"", "C >ac", "", Arrival::TableFirst, ""}, LostPartOrSetting, Right},
    {{"", ".]ae", "", Arrival::TableFirst, ""}, ShowsNothing, ShowsNothing}, // content
    {{"", "]ae +a", "", Arrival::TableFirst, ""}, ShowsAnotherPicture, Right},
    {{"", "}ae", "", Arrival::HalfOfTheFilesFirst, ""}, ShowsNothing, ShowsNothing}, // id
    // Both work.
    {{"", ">ac", ">bf", Arrival::TableFirst, ""}, LostPartOrSetting, Right},
    {{"", ">ac", ">ac", Arrival::TableFirst, ""}, Right, Right},
    {{"", ">ac", "~a", Arrival::TableFirst, ""}, LostPartOrSetting, Right},
    {{"", "~a", ">ac", Arrival::FilesFirst, ""}, Right, Right},
    {{"", "-b", ">ac", Arrival::TableFirst, ""}, Right, Right},
    {{"", ">ac", "+f", Arrival::TableFirst, ""}, LostPartOrSetting, Right},
    {{"", "+c", ">af", Arrival::TableFirst, ""}, Right, Right},
    {{"", "]ae", "~a", Arrival::TableFirst, ""}, LostPartOrSetting, Right},
    {{"-b", "]ae", "+b", Arrival::TableFirst, ""}, ShowsNothing, ShowsNothing}, // content
    {{">ac", ">cf", "", Arrival::TableFirst, ""}, LostPartOrSetting, Right},
    {{">ac", ">ca", "", Arrival::Closed, ""}, Right, Right},
    {{">ac", ">ca", "", Arrival::TableFirst, ""}, LostPartOrSetting, Right},
    {{">ac", "+a", "", Arrival::TableFirst, ""}, ShowsAnotherPicture, Right},
    {{">ac", "+a", ">cf", Arrival::TableFirst, ""}, ShowsAnotherPicture, Right},
    {{">ac", ">cf", "+a", Arrival::TableFirst, ""}, ShowsAnotherPicture, Right},
    {{">ac +a", ">cf", "", Arrival::TableFirst, ""}, ShowsAnotherPicture, Right},
    {{">ac +a", ">af", "", Arrival::DeletesReportedLast, ""}, ShowsAnotherPicture, Right},
    {{">ac +a", "-c", "", Arrival::TableFirst, ""}, ShowsAnotherPicture, Right},
    {{">ac +a", "~a", "~c", Arrival::Closed, ""}, ShowsAnotherPicture, Right},
    {{">bc >ab", ">de", ">cf", Arrival::TheirsBefore, ""}, ShowsAnotherPicture, Right},
    {{">a1", ">1a", "", Arrival::DeletesReportedLast, ""}, Right, Right},
    {{">a1", "+c >1a", "", Arrival::TableFirst, ""}, LostPartOrSetting, Right},
    // The work goes on after a merge.
    {{"", ">ac", "", Arrival::TableFirst, ">cf"}, LostPartOrSetting, Right},
    {{"", ">ac", "", Arrival::TableFirst, "S >ca"}, LostPartOrSetting, Right}, // until the next start, as after ">cf"
    {{"", ">ac", "", Arrival::TableFirst, "S >ca S"}, Right, Right},
    {{"", ">ac", "", Arrival::TableFirst, "S >cf S"}, Right, Right},
    {{"", ">ac", "", Arrival::Closed, "+a"}, ShowsAnotherPicture, Right},
    {{"", ">ac", "", Arrival::TableFirst, "C"}, Right, Right},
    {{"", ">ac +a", "", Arrival::TableFirst, "C"}, ShowsAnotherPicture, Right},
    {{"", ">bc >ab", "", Arrival::TableFirst, "C"}, ShowsAnotherPicture, Right},
    {{"", "]ae", "", Arrival::TableFirst, "]ea"}, Right, Right},
    {{"", "]ae", "", Arrival::Closed, "+a"}, ShowsAnotherPicture, Right},
    {{">ac", ">ca", "~d", Arrival::TableFirst, "C"}, Right, Right},
};

void PlayAll(Identity identity)
{
    if (!TestUtils::GitFolder::IsGitInstalled())
        GTEST_SKIP() << "this test runs the git executable; install git or put it on PATH";

    std::vector<MergedOrder> orders;
    std::ranges::transform(kOrders, std::back_inserter(orders), &MarkedOrder::Order);
    const TestUtils::ScopedTempDir folder(TestUtils::MakeUniqueTempDirectory("ge_asset_orders"));
    const std::vector<std::vector<Fault>> faults = PlayMergedOrders(orders, identity, folder.Path());
    ASSERT_EQ(faults.size(), orders.size());

    for (size_t i = 0; i < orders.size(); ++i)
    {
        Outcome worst = Right;
        std::string text;
        for (const Fault& fault : faults[i])
        {
            worst = std::max(worst, fault.Kind);
            text += "\n  " + fault.Text;
        }
        const auto& [before, theirs, ours, arrival, after] = orders[i];
        const Outcome expected = identity == Identity::FromName ? kOrders[i].FromNames : kOrders[i].FromRows;
        EXPECT_STREQ(ToText(worst), ToText(expected))
            << "before: " << before << " | theirs: " << theirs << " | ours: " << ours << " | " << ToText(arrival)
            << " | after: " << after << "\nWhen a change repairs this order, change its mark in kOrders." << text;
    }
}

TEST(AssetDbOrders, WithGuidsFromTheNames)
{
    PlayAll(Identity::FromName);
}

TEST(AssetDbOrders, WithGuidsFromTheRows)
{
    PlayAll(Identity::FromRow);
}

} // namespace
} // namespace GameEngine::AssetOrders

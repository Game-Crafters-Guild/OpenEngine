// A person renames files of a published package, on this computer or on the one of a colleague, and a new version of
// the package arrives or not. Each order of these steps must leave each GUID at its file: the new version gives the
// files their published names back, and nothing else does. A model of this rule was played for all 13,548 orders of up
// to five steps; the ways below are the kinds of orders where the answers of other rules were wrong.
#include "PackageProject.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

using namespace GameEngine;
using namespace GameEngine::PackageTests;

namespace
{
// What the person does with the published files Rock.txt and Tree.txt. The rock gets the name of the tree each time.
enum class Names
{
    OfEachOther,
    OfADeletedOne,
    OfADeletedOneAndANewRock, // A new file of the person has the name Rock.txt then.
};
constexpr const char* kNames[] = {"NamesOfEachOther", "NameOfADeletedOne", "NameOfADeletedOneAndANewRock"};

// The files that the person also edits in the editor.
enum class Edits
{
    None,
    Rock,
    Both,
};
constexpr const char* kEdits[] = {"NoEdit", "TheRockEdited", "BothEdited"};

// The files that have another content in the new version than in the old one. It writes both files.
enum class Changes
{
    None,
    Rock,
    Tree,
    Both,
};
constexpr const char* kChanges[] = {"NothingChanged", "TheRockChanged", "TheTreeChanged", "BothChanged"};

// Where the last start is, and what happened before it.
enum class Way
{
    OnThisComputer,
    AfterACrash,
    AfterAChangeOfBranchAndBack,
    InACopyOfTheProject,
    AfterAProgramWroteBothFiles,
    AfterAPull,
    AfterAPullOfTheNamesAndAPullOfTheRest,
    AfterAPullOfAVersionThatWasThereBeforeTheNames,
    AfterAPullWithoutACache,
    AfterAPullOfFilesThatThisComputerNeverSaw,
};
constexpr const char* kWays[] = {"OnThisComputer",
                                 "AfterACrash",
                                 "AfterAChangeOfBranchAndBack",
                                 "InACopyOfTheProject",
                                 "AfterAProgramWroteBothFiles",
                                 "AfterAPull",
                                 "AfterAPullOfTheNamesAndAPullOfTheRest",
                                 "AfterAPullOfAVersionThatWasThereBeforeTheNames",
                                 "AfterAPullWithoutACache",
                                 "AfterAPullOfFilesThatThisComputerNeverSaw"};

// One order of steps has a folder of its own in the package, so one start plays all orders of a way.
struct Order
{
    Names Name;
    Edits Edit;
    Changes Change;
    std::string Folder;
    GUID Rock;
    GUID Tree;

    std::string RockFile() const { return Folder + "/Rock.txt"; }
    std::string TreeFile() const { return Folder + "/Tree.txt"; }
};

// The GUIDs of a package that was made here come from the paths, and other packages have any GUIDs.
std::vector<Order> AllOrders(bool isNewVersion)
{
    std::vector<Order> orders;
    for (const Names name : {Names::OfEachOther, Names::OfADeletedOne, Names::OfADeletedOneAndANewRock})
    {
        for (const Edits edit : {Edits::None, Edits::Rock, Edits::Both})
        {
            for (const Changes change : {Changes::None, Changes::Rock, Changes::Tree, Changes::Both})
            {
                if (!isNewVersion && change != Changes::None)
                    continue;
                Order order{name, edit, change,
                            std::string(kNames[static_cast<int>(name)]) + "-" + kEdits[static_cast<int>(edit)] + "-" +
                                kChanges[static_cast<int>(change)]};
                const bool isFromPaths = orders.size() % 2 == 0;
                order.Rock = isFromPaths ? AssetRegistry::DeriveGuidForSourcePath("town", order.RockFile())
                                         : GUID::Generate();
                order.Tree = isFromPaths ? AssetRegistry::DeriveGuidForSourcePath("town", order.TreeFile())
                                         : GUID::Generate();
                orders.push_back(std::move(order));
            }
        }
    }
    return orders;
}

// The contents name their order, so no file looks like the one of another order.
std::string RockOf(const Order& order)
{
    return "a rock of " + order.Folder;
}
std::string TreeOf(const Order& order)
{
    return "a tree of " + order.Folder;
}

class PackageUpdateOrder : public ::testing::TestWithParam<std::tuple<Way, bool>>
{
  protected:
    void WriteFirstVersion(PackageProject& computer) const
    {
        std::vector<std::pair<GUID, std::string>> manifest;
        for (const Order& order : m_Orders)
        {
            WriteText(computer.File(order.RockFile()), RockOf(order));
            WriteText(computer.File(order.TreeFile()), TreeOf(order));
            manifest.emplace_back(order.Rock, order.RockFile());
            manifest.emplace_back(order.Tree, order.TreeFile());
        }
        computer.WriteManifest(manifest);
    }

    void GiveNames(const PackageProject& computer, AssetRegistry& registry) const
    {
        for (const Order& order : m_Orders)
        {
            if (order.Name == Names::OfEachOther)
            {
                const std::string stone = order.Folder + "/Stone.txt";
                computer.Rename(registry, order.RockFile(), stone);
                computer.Rename(registry, order.TreeFile(), order.RockFile());
                computer.Rename(registry, stone, order.TreeFile());
                continue;
            }
            computer.Delete(registry, order.TreeFile());
            computer.Rename(registry, order.RockFile(), order.TreeFile());
        }
    }

    void MakeNewFilesAndEdit(const PackageProject& computer, AssetRegistry& registry) const
    {
        for (const Order& order : m_Orders)
        {
            if (order.Name == Names::OfADeletedOneAndANewRock)
                computer.Save(registry, order.RockFile(), "a new rock of the person");
            if (order.Edit != Edits::None)
                computer.Save(registry, order.TreeFile(), RockOf(order) + ", edited");
            if (order.Edit == Edits::Both && order.Name != Names::OfADeletedOne)
                computer.Save(registry, order.RockFile(), "the other file, edited");
        }
    }

    void WriteBothFiles(const PackageProject& computer) const
    {
        for (const Order& order : m_Orders)
        {
            computer.Bring(order.TreeFile(), RockOf(order) + " from another program");
            if (order.Name != Names::OfADeletedOne)
                computer.Bring(order.RockFile(), "the other file from another program");
        }
    }

    void BringNewVersion(PackageProject& computer) const
    {
        computer.RaiseVersion();
        for (const Order& order : m_Orders)
        {
            const bool isNewRock = order.Change == Changes::Rock || order.Change == Changes::Both;
            const bool isNewTree = order.Change == Changes::Tree || order.Change == Changes::Both;
            computer.Bring(order.RockFile(), RockOf(order) + (isNewRock ? " in the new version" : ""));
            computer.Bring(order.TreeFile(), TreeOf(order) + (isNewTree ? " in the new version" : ""));
        }
    }

    void ExpectFiles(const PackageProject& computer, const AssetRegistry& registry, bool hasPublishedNames) const
    {
        for (const Order& order : m_Orders)
        {
            SCOPED_TRACE(order.Folder);
            EXPECT_TRUE(
                computer.IsFileOf(registry, order.Rock, hasPublishedNames ? order.RockFile() : order.TreeFile()));
            if (hasPublishedNames)
                EXPECT_TRUE(computer.IsFileOf(registry, order.Tree, order.TreeFile()));
            else if (order.Name == Names::OfEachOther)
                EXPECT_TRUE(computer.IsFileOf(registry, order.Tree, order.RockFile()));
        }
    }

    const Way m_Way = std::get<0>(GetParam());
    const bool m_IsNewVersion = std::get<1>(GetParam());
    const std::vector<Order> m_Orders = AllOrders(m_IsNewVersion);
};
} // namespace

TEST_P(PackageUpdateOrder, LeavesEachGuidAtItsFile)
{
    PackageProject person;
    PackageProject colleague;
    const bool isPull = m_Way >= Way::AfterAPull;
    const auto nothing = [](AssetRegistry&) {};
    const auto work = [&](AssetRegistry& registry) {
        GiveNames(person, registry);
        MakeNewFilesAndEdit(person, registry);
    };

    WriteFirstVersion(person);
    person.Start(nothing);
    if (m_Way == Way::AfterAPullOfFilesThatThisComputerNeverSaw)
    {
        WriteText(colleague.File("Moss.txt"), "moss");
        colleague.WriteManifest({});
    }
    else if (isPull)
    {
        WriteFirstVersion(colleague);
    }
    if (isPull)
        colleague.Start(nothing);

    const bool isVersionFirst = m_Way == Way::AfterAPullOfAVersionThatWasThereBeforeTheNames;
    if (isVersionFirst && m_IsNewVersion)
        BringNewVersion(person);
    if (m_Way == Way::AfterACrash)
    {
        person.StartAndCrashAfterAWrite(work);
    }
    else if (m_Way == Way::AfterAPullOfTheNamesAndAPullOfTheRest)
    {
        person.Start([&](AssetRegistry& registry) { GiveNames(person, registry); });
        colleague.PullFrom(person);
        colleague.Start(nothing);
        colleague.Start(nothing);
        person.Start([&](AssetRegistry& registry) { MakeNewFilesAndEdit(person, registry); });
    }
    else
    {
        person.Start(work);
    }

    if (m_Way == Way::AfterAChangeOfBranchAndBack)
        person.WriteFilesAgain();
    if (m_Way == Way::InACopyOfTheProject)
        person.GoOnInACopy();
    if (m_Way == Way::AfterAProgramWroteBothFiles)
        WriteBothFiles(person);
    if (m_IsNewVersion && !isVersionFirst)
        BringNewVersion(person);

    PackageProject& last = isPull ? colleague : person;
    if (m_Way == Way::AfterAPullWithoutACache)
        fs::remove_all(colleague.Cache());
    if (isPull)
        colleague.PullFrom(person);
    const bool hasPublishedNames = m_IsNewVersion && !isVersionFirst;
    for (const char* start : {"the first start", "the start after it"})
    {
        SCOPED_TRACE(start);
        last.Start([&](AssetRegistry& registry) { ExpectFiles(last, registry, hasPublishedNames); });
    }
    if (!isPull)
        return;
    SCOPED_TRACE("the person takes the table of the colleague");
    person.PullFrom(colleague);
    person.Start([&](AssetRegistry& registry) { ExpectFiles(person, registry, hasPublishedNames); });
}

namespace
{
// The line of a table that names its format and the version of the package.
std::string FormatLineOf(const std::string& table)
{
    const std::size_t begin = table.find("{\"format\"");
    return table.substr(begin, table.find('\n', begin) - begin);
}

// Two branches of one project: the names that a person gave to two files, and a new version of the package that has
// the same two files.
class PackageUpdateMerge : public ::testing::Test
{
  protected:
    void SetUp() override
    {
        for (PackageProject* computer : {&m_Person, &m_Updater, &m_Merged})
        {
            WriteText(computer->File("Rock.txt"), "rock");
            WriteText(computer->File("Tree.txt"), "tree");
            computer->WriteManifest({{m_Rock, "Rock.txt"}, {m_Tree, "Tree.txt"}});
            computer->Start([](AssetRegistry&) {});
        }
        m_Person.Start([this](AssetRegistry& registry) {
            m_Person.Rename(registry, "Rock.txt", "Stone.txt");
            m_Person.Rename(registry, "Tree.txt", "Rock.txt");
            m_Person.Rename(registry, "Stone.txt", "Tree.txt");
            m_Person.Save(registry, "Tree.txt", "rock, edited");
            m_Person.Save(registry, "Rock.txt", "tree, edited");
        });
        m_Updater.RaiseVersion();
        m_Updater.Start([](AssetRegistry&) {});
        m_Merged.PullFrom(m_Person);
        m_Merged.RaiseVersion();
    }

    void ExpectTheNamesOfThePerson()
    {
        for (const char* start : {"the first start", "the start after it"})
        {
            SCOPED_TRACE(start);
            m_Merged.Start([this](AssetRegistry& registry) {
                EXPECT_TRUE(m_Merged.IsFileOf(registry, m_Rock, "Tree.txt"));
                EXPECT_TRUE(m_Merged.IsFileOf(registry, m_Tree, "Rock.txt"));
            });
        }
    }

    const GUID m_Rock = GUID::Generate();
    const GUID m_Tree = GUID::Generate();
    PackageProject m_Person;
    PackageProject m_Updater;
    PackageProject m_Merged;
};
} // namespace

// Git takes the rows of the one branch and the format line of the other.
TEST_F(PackageUpdateMerge, ANewVersionOfAnotherBranchLeavesTheNamesOfAPerson)
{
    std::string table = ReadText(m_Merged.Table());
    const std::string ofPerson = FormatLineOf(table);
    const std::string ofUpdater = FormatLineOf(ReadText(m_Updater.Table()));
    ASSERT_NE(ofPerson, ofUpdater);
    table.replace(table.find(ofPerson), ofPerson.size(), ofUpdater);
    WriteText(m_Merged.Table(), table);
    ExpectTheNamesOfThePerson();
}

// An editor that does not know the version drops it from the table. No name is taken back then.
TEST_F(PackageUpdateMerge, ATableThatNamesNoVersionKeepsTheNamesOfAPerson)
{
    std::string table = ReadText(m_Merged.Table());
    const std::string ofPerson = FormatLineOf(table);
    table.replace(table.find(ofPerson), ofPerson.size(), "{\"format\":\"assetdb\",\"version\":2}");
    WriteText(m_Merged.Table(), table);
    ExpectTheNamesOfThePerson();
}

INSTANTIATE_TEST_SUITE_P(
    Packages, PackageUpdateOrder,
    ::testing::Combine(::testing::Values(Way::OnThisComputer, Way::AfterACrash, Way::AfterAChangeOfBranchAndBack,
                                         Way::InACopyOfTheProject, Way::AfterAProgramWroteBothFiles, Way::AfterAPull,
                                         Way::AfterAPullOfTheNamesAndAPullOfTheRest,
                                         Way::AfterAPullOfAVersionThatWasThereBeforeTheNames,
                                         Way::AfterAPullWithoutACache, Way::AfterAPullOfFilesThatThisComputerNeverSaw),
                       ::testing::Bool()),
    [](const ::testing::TestParamInfo<std::tuple<Way, bool>>& info) {
        return std::string(kWays[static_cast<int>(std::get<0>(info.param))]) +
               (std::get<1>(info.param) ? "WithANewVersion" : "WithoutANewVersion");
    });

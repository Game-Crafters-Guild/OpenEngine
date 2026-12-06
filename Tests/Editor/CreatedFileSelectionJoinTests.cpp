// The selection that the reveal of a created file makes joins the create's undo step. A selection the user makes
// before the reveal lands, a create that recorded no step, and a second create before the first reveal join nothing.
// The Redo of a create lists the file it wrote back before it selects it.

#include <gtest/gtest.h>

#include "Assets/CreatedFileSelectionJoin.h"
#include "TestTempDir.h"

#include <filesystem>
#include <fstream>
#include <memory>
#include <vector>

namespace GameEngine::Editor
{
namespace
{
const std::filesystem::path kFolder = std::filesystem::path("C:/Project/Assets/Programs");
const std::filesystem::path kCreated = kFolder / "NewAIProgram.scribe";
const std::filesystem::path kOther = kFolder / "Patrol.scribe";
const std::vector<std::filesystem::path> kSelectCreated{kCreated};
const std::vector<std::filesystem::path> kSelectOther{kOther};
constexpr CreatedFileSelectionJoin::NodeId kBefore = 4;
constexpr CreatedFileSelectionJoin::NodeId kCreateStep = 5;
} // namespace

// The reveal selects the created file: that selection joins the step that the create recorded, once.
TEST(CreatedFileSelectionJoin, TheRevealsSelectionOfTheCreatedFileJoinsTheCreatesStep)
{
    CreatedFileSelectionJoin join;
    join.BeginAction(kBefore);
    const std::shared_ptr<void> holder = join.HoldForReveal(kCreated, kCreateStep);
    join.EndAction();

    EXPECT_EQ(join.TakeJoin(kSelectCreated), kCreateStep);
    EXPECT_EQ(join.TakeJoin(kSelectCreated), 0u) << "a second selection of the file joined the create too";
}

// The user selects another file while the reveal waits for a folder listing: that selection is a step of its own, and
// the reveal's selection that lands after it joins nothing, so one Undo never takes the user's selection back.
TEST(CreatedFileSelectionJoin, AUserSelectionBeforeTheRevealDoesNotJoinAndEndsTheJoin)
{
    CreatedFileSelectionJoin join;
    join.BeginAction(kBefore);
    const std::shared_ptr<void> holder = join.HoldForReveal(kCreated, kCreateStep);
    join.EndAction();

    EXPECT_EQ(join.TakeJoin(kSelectOther), 0u);
    EXPECT_EQ(join.TakeJoin(kSelectCreated), 0u) << "the late reveal joined the create after the user's own selection";
}

// A create that recorded no undo step (the step before and after the action is the same) joins nothing.
TEST(CreatedFileSelectionJoin, ACreateThatRecordedNoStepJoinsNothing)
{
    CreatedFileSelectionJoin join;
    join.BeginAction(kBefore);
    const std::shared_ptr<void> holder = join.HoldForReveal(kCreated, kBefore);
    join.EndAction();

    EXPECT_EQ(join.TakeJoin(kSelectCreated), 0u);
}

// A second create before the first reveal lands holds its own file. The first holder's end leaves the second hold,
// and the first reveal's selection joins neither create.
TEST(CreatedFileSelectionJoin, ASecondCreateBeforeTheFirstRevealReplacesTheHold)
{
    CreatedFileSelectionJoin join;
    join.BeginAction(kBefore);
    std::shared_ptr<void> first = join.HoldForReveal(kOther, kCreateStep);
    join.EndAction();
    join.BeginAction(kCreateStep);
    const std::shared_ptr<void> second = join.HoldForReveal(kCreated, kCreateStep + 1);
    join.EndAction();

    first.reset();
    EXPECT_EQ(join.TakeJoin(kSelectCreated), kCreateStep + 1) << "the end of the first holder ended the second hold";

    join.BeginAction(kBefore);
    first = join.HoldForReveal(kOther, kCreateStep);
    join.EndAction();
    join.BeginAction(kCreateStep);
    const std::shared_ptr<void> third = join.HoldForReveal(kCreated, kCreateStep + 1);
    join.EndAction();
    EXPECT_EQ(join.TakeJoin(kSelectOther), 0u) << "the first reveal's selection joined the second create";
}

// When the reveal ends (its holder dies) before any selection, a later selection of the file joins nothing.
TEST(CreatedFileSelectionJoin, TheEndOfTheRevealEndsTheJoin)
{
    CreatedFileSelectionJoin join;
    join.BeginAction(kBefore);
    std::shared_ptr<void> holder = join.HoldForReveal(kCreated, kCreateStep);
    join.EndAction();
    holder.reset();

    EXPECT_EQ(join.TakeJoin(kSelectCreated), 0u);
}

// A reveal outside a folder menu action (no BeginAction) joins nothing.
TEST(CreatedFileSelectionJoin, ARevealOutsideAFolderMenuActionJoinsNothing)
{
    CreatedFileSelectionJoin join;
    const std::shared_ptr<void> holder = join.HoldForReveal(kCreated, kCreateStep);

    EXPECT_EQ(join.TakeJoin(kSelectCreated), 0u);
}

// The Redo of a create replays the selection of the file it wrote back before the panel lists it: the panel lists the
// folder on screen and then selects the file.
TEST(CreatedFileSelectionJoin, TheRedoOfACreateListsTheFileItWroteBackBeforeItSelectsIt)
{
    const TestUtils::ScopedTempDir directory{TestUtils::MakeUniqueTempDirectory("CreatedFileSelectionJoin")};
    const std::filesystem::path redone = directory.Path() / "NewAIProgram.scribe";
    std::ofstream(redone) << "{}\n";
    const std::vector<std::filesystem::path> selection{redone};

    EXPECT_EQ(CreatedFileSelectionJoin::FileToListBeforeSelect(selection, false, directory.Path()), redone);
}

// A selection that is listed, of more than one file, of a file that is not on disk, or of a file in a folder that is
// not on screen lists nothing.
TEST(CreatedFileSelectionJoin, AnyOtherReplayedSelectionListsNothing)
{
    const TestUtils::ScopedTempDir directory{TestUtils::MakeUniqueTempDirectory("CreatedFileSelectionJoin")};
    const std::filesystem::path onDisk = directory.Path() / "NewAIProgram.scribe";
    const std::filesystem::path other = directory.Path() / "Patrol.scribe";
    std::ofstream(onDisk) << "{}\n";
    std::ofstream(other) << "{}\n";
    const std::vector<std::filesystem::path> one{onDisk};
    const std::vector<std::filesystem::path> two{onDisk, other};
    const std::vector<std::filesystem::path> removed{directory.Path() / "Removed.scribe"};

    EXPECT_TRUE(CreatedFileSelectionJoin::FileToListBeforeSelect(one, true, directory.Path()).empty());
    EXPECT_TRUE(CreatedFileSelectionJoin::FileToListBeforeSelect(two, false, directory.Path()).empty());
    EXPECT_TRUE(CreatedFileSelectionJoin::FileToListBeforeSelect(removed, false, directory.Path()).empty());
    EXPECT_TRUE(CreatedFileSelectionJoin::FileToListBeforeSelect(one, false, directory.Path() / "Elsewhere").empty());
}

} // namespace GameEngine::Editor

#include <gtest/gtest.h>

#include "Inspectors/Texture/TextureCoveragePolicyRows.h"

#include "Inspectors/InspectorUIHelpers.h"
#include "UI/Controls/FloatField.h"
#include "UI/Controls/Label.h"
#include "UI/Controls/Toggle.h"
#include "UI/UIElement.h"
#include "UndoRedo/IEditorCommand.h"
#include "UndoRedo/UndoRedoService.h"

#include <memory>
#include <string>
#include <vector>

using GameEngine::TextureCookCompression;
using GameEngine::TextureCookUsage;
using GameEngine::UIElement;
using GameEngine::Editor::AddTextureCoveragePolicyRows;
using GameEngine::Editor::CommitTextureCoverageCutoff;
using GameEngine::Editor::ReadTextureCoveragePolicy;
using GameEngine::Editor::TextureCoveragePolicyInputs;
using GameEngine::Editor::TextureCoveragePolicyRows;

namespace
{

TextureCoveragePolicyInputs EnabledOn(TextureCookCompression compression, TextureCookUsage usage)
{
    TextureCoveragePolicyInputs inputs;
    inputs.Enabled = "1";
    inputs.Cutoff = "0.5";
    inputs.Compression = compression;
    inputs.Usage = usage;
    return inputs;
}

// Every refusal has to name the action AND the consequence: an author who reads only the first
// half fixes nothing, and one who reads only the second half does not know what to change.
void ExpectActionableRefusal(const std::string& notice)
{
    EXPECT_FALSE(notice.empty());
    EXPECT_NE(notice.find("Preserve Alpha Coverage"), std::string::npos);
    EXPECT_NE(notice.find("this texture will not load"), std::string::npos);
}

// One metadata write the undo stack records. The log holds the keys whose writes are in force.
class RecordedMetaWrite final : public GameEngine::Editor::IEditorCommand
{
  public:
    RecordedMetaWrite(std::vector<std::string>& log, std::string key) : m_Log(log), m_Key(std::move(key)) {}
    const char* GetName() const override { return "Change Import Setting"; }
    void Do() override { m_Log.push_back(m_Key); }
    void Undo() override { m_Log.pop_back(); }

  private:
    std::vector<std::string>& m_Log;
    std::string m_Key;
};

// A person's on that the settings carry says that the value is set here and stays.
TEST(TextureCoveragePolicyRowsTests, APersonsOnSaysItIsSetHere)
{
    for (const auto compression : {TextureCookCompression::Auto, TextureCookCompression::BC7,
                                   TextureCookCompression::None})
    {
        const auto state = ReadTextureCoveragePolicy(EnabledOn(compression, TextureCookUsage::Color));
        EXPECT_TRUE(state.Enabled);
        EXPECT_TRUE(state.Satisfied);
        EXPECT_TRUE(state.PersonsChoice);
        EXPECT_NE(state.Notice.find("set here"), std::string::npos) << state.Notice;
        EXPECT_NE(state.Notice.find("no longer follows the materials"), std::string::npos) << state.Notice;
    }
}

// Nothing stored: the policy is off and no material made it a default, so there is nothing to say.
TEST(TextureCoveragePolicyRowsTests, NoStoredValueShowsNoCaption)
{
    const auto state = ReadTextureCoveragePolicy(TextureCoveragePolicyInputs{});
    EXPECT_FALSE(state.Enabled);
    EXPECT_FALSE(state.PersonsChoice);
    EXPECT_TRUE(state.Notice.empty());
}

TEST(TextureCoveragePolicyRowsTests, EachRefusalNamesTheActionAndTheConsequence)
{
    for (const auto compression : {TextureCookCompression::BC1, TextureCookCompression::BC4,
                                   TextureCookCompression::BC5, TextureCookCompression::BC6H})
    {
        const auto state = ReadTextureCoveragePolicy(EnabledOn(compression, TextureCookUsage::Color));
        EXPECT_FALSE(state.Satisfied);
        ExpectActionableRefusal(state.Notice);
        EXPECT_NE(state.Notice.find("Auto, BC7 or Uncompressed"), std::string::npos);
    }

    const auto normal = ReadTextureCoveragePolicy(
        EnabledOn(TextureCookCompression::BC7, TextureCookUsage::Normal));
    EXPECT_FALSE(normal.Satisfied);
    ExpectActionableRefusal(normal.Notice);
    EXPECT_NE(normal.Notice.find("Usage"), std::string::npos);

    // Auto alone is fine and Mask alone is fine; only the pair resolves to a format that drops
    // alpha, which is exactly the combination an author reaches by leaving both on Auto.
    const auto maskUnderAuto = ReadTextureCoveragePolicy(
        EnabledOn(TextureCookCompression::Auto, TextureCookUsage::Mask));
    EXPECT_FALSE(maskUnderAuto.Satisfied);
    ExpectActionableRefusal(maskUnderAuto.Notice);
    EXPECT_TRUE(
        ReadTextureCoveragePolicy(EnabledOn(TextureCookCompression::BC7, TextureCookUsage::Mask))
            .Satisfied);

    auto highDynamicRange = EnabledOn(TextureCookCompression::None, TextureCookUsage::Color);
    highDynamicRange.SourceIsHighDynamicRange = true;
    const auto hdrState = ReadTextureCoveragePolicy(highDynamicRange);
    EXPECT_FALSE(hdrState.Satisfied);
    ExpectActionableRefusal(hdrState.Notice);
}

// A person's choice the settings cannot carry offers both ways out: change the setting, or turn
// coverage off.
TEST(TextureCoveragePolicyRowsTests, ARefusedChoiceOffersToTurnCoverageOff)
{
    const auto state = ReadTextureCoveragePolicy(EnabledOn(TextureCookCompression::BC1, TextureCookUsage::Color));
    EXPECT_FALSE(state.Satisfied);
    EXPECT_NE(state.Notice.find("Or turn Preserve Alpha Coverage off."), std::string::npos) << state.Notice;
}

// The Mask default says that it is on and why, and it never takes the texture offline: a
// compression that drops alpha turns it off and the notice says so.
TEST(TextureCoveragePolicyRowsTests, TheMaskDefaultSaysItIsOnAndTurnsOffWhereItCannotApply)
{
    auto inputs = EnabledOn(TextureCookCompression::Auto, TextureCookUsage::Color);
    inputs.Enabled = GameEngine::kTextureAlphaCoverageDefault;
    const auto on = ReadTextureCoveragePolicy(inputs);
    EXPECT_TRUE(on.Enabled);
    EXPECT_TRUE(on.IsDefault);
    EXPECT_TRUE(on.Satisfied);
    EXPECT_FALSE(on.PersonsChoice);
    EXPECT_NE(on.Notice.find("On by default"), std::string::npos) << on.Notice;
    EXPECT_NE(on.Notice.find("distant cut-outs keep"), std::string::npos) << on.Notice;
    EXPECT_NE(on.Notice.find("Coverage Cutoff follows the lowest Alpha Cutoff of the Mask materials that use "
                             "this texture; a value typed here stays"),
              std::string::npos)
        << on.Notice;

    inputs.Compression = TextureCookCompression::BC1;
    const auto off = ReadTextureCoveragePolicy(inputs);
    EXPECT_FALSE(off.Enabled);
    EXPECT_TRUE(off.Satisfied);
    EXPECT_TRUE(off.DefaultHeldOff);
    EXPECT_EQ(off.Notice.find("will not load"), std::string::npos) << off.Notice;
    EXPECT_NE(off.Notice.find("distant cut-outs thin out"), std::string::npos) << off.Notice;
    EXPECT_NE(off.Notice.find("Set Compression to Auto, BC7 or Uncompressed to turn it on"), std::string::npos)
        << off.Notice;
}

// While settings hold the default off, the toggle is switched off: turning it on would only stop
// the texture from loading. The caption names the setting to change instead.
TEST(TextureCoveragePolicyRowsTests, TheToggleIsSwitchedOffWhileSettingsHoldTheDefaultOff)
{
    UIElement root;
    TextureCoveragePolicyInputs current = EnabledOn(TextureCookCompression::BC1, TextureCookUsage::Color);
    current.Enabled = GameEngine::kTextureAlphaCoverageDefault;
    TextureCoveragePolicyRows rows = AddTextureCoveragePolicyRows(
        &root, true, [&current]() { return current; }, [](bool) {}, [](float) {});
    ASSERT_NE(rows.Enable, nullptr);
    EXPECT_FALSE(rows.Enable->IsEnabled());
    // The whole row draws switched off, as the Coverage Cutoff row does.
    UIElement* row = GameEngine::InspectorUI::RowOfControl(rows.Enable);
    ASSERT_NE(row, nullptr);
    EXPECT_FALSE(row->IsEnabled());

    current.Compression = TextureCookCompression::BC7;
    rows.Refresh();
    EXPECT_TRUE(rows.Enable->IsEnabled());
    EXPECT_TRUE(row->IsEnabled());
}

// A person's choice carries the Inspector's override marks on both rows; the default does not.
TEST(TextureCoveragePolicyRowsTests, APersonsChoiceCarriesTheOverrideMarks)
{
    UIElement root;
    TextureCoveragePolicyInputs current = EnabledOn(TextureCookCompression::BC7, TextureCookUsage::Color);
    current.Enabled = GameEngine::kTextureAlphaCoverageDefault;
    TextureCoveragePolicyRows rows = AddTextureCoveragePolicyRows(
        &root, true, [&current]() { return current; }, [](bool) {}, [](float) {});
    UIElement* enableLabel = GameEngine::InspectorUI::RowLabel(GameEngine::InspectorUI::RowOfControl(rows.Enable));
    UIElement* cutoffLabel = GameEngine::InspectorUI::RowLabel(GameEngine::InspectorUI::RowOfControl(rows.Cutoff));
    ASSERT_NE(enableLabel, nullptr);
    ASSERT_NE(cutoffLabel, nullptr);
    EXPECT_FALSE(enableLabel->HasClass("inspector-label-overridden"));

    for (const char* choice : {"1", "0"})
    {
        current.Enabled = choice;
        rows.Refresh();
        EXPECT_TRUE(enableLabel->HasClass("inspector-label-overridden")) << choice;
        EXPECT_TRUE(cutoffLabel->HasClass("inspector-label-overridden")) << choice;
    }
    current.Enabled = GameEngine::kTextureAlphaCoverageDefault;
    rows.Refresh();
    EXPECT_FALSE(enableLabel->HasClass("inspector-label-overridden"));
}

// The default's note sits under the two rows it explains, in the caption style, with the space
// that ends the block; a refusal of a person's choice keeps the warning style and the space.
TEST(TextureCoveragePolicyRowsTests, TheDefaultNoteIsACaptionUnderTheRowsAndARefusalIsAWarning)
{
    UIElement root;
    TextureCoveragePolicyInputs current = EnabledOn(TextureCookCompression::BC7, TextureCookUsage::Color);
    current.Enabled = GameEngine::kTextureAlphaCoverageDefault;
    TextureCoveragePolicyRows rows = AddTextureCoveragePolicyRows(
        &root, true, [&current]() { return current; }, [](bool) {}, [](float) {});
    ASSERT_NE(rows.Notice, nullptr);
    ASSERT_FALSE(root.GetChildren().empty());
    EXPECT_EQ(root.GetChildren().back().get(), rows.Notice);
    EXPECT_TRUE(rows.Notice->HasClass("inspector-field-caption"));
    EXPECT_TRUE(rows.Notice->HasClass("texture-coverage-notice"));
    EXPECT_FALSE(rows.Notice->HasClass("inspector-warning"));

    current.Enabled = "1";
    current.Compression = TextureCookCompression::BC1;
    rows.Refresh();
    EXPECT_TRUE(rows.Notice->HasClass("inspector-warning"));
    EXPECT_TRUE(rows.Notice->HasClass("texture-coverage-notice"));
    EXPECT_FALSE(rows.Notice->HasClass("inspector-field-caption"));
}

// A cutoff set under the default also stores the policy as on. Both writes are one edit, so one
// undo takes both back.
TEST(TextureCoveragePolicyRowsTests, ACutoffEditUnderTheDefaultIsOneUndoStep)
{
    GameEngine::Editor::UndoRedoService undo;
    std::vector<std::string> inForce;
    const auto commit = [&undo, &inForce](const char* key, std::string) {
        undo.Execute(std::make_unique<RecordedMetaWrite>(inForce, key));
    };

    CommitTextureCoverageCutoff(&undo, GameEngine::kTextureAlphaCoverageDefault, 0.3f, commit);
    ASSERT_EQ(inForce.size(), 2u);
    EXPECT_EQ(inForce[0], GameEngine::kTextureAlphaCoverageMetaKey);
    EXPECT_EQ(inForce[1], GameEngine::kTextureAlphaCutoffMetaKey);
    EXPECT_EQ(undo.GetUndoCount(), 1u);

    undo.Undo();
    EXPECT_TRUE(inForce.empty());

    CommitTextureCoverageCutoff(&undo, "1", 0.3f, commit);
    ASSERT_EQ(inForce.size(), 1u);
    EXPECT_EQ(inForce[0], GameEngine::kTextureAlphaCutoffMetaKey);
}

TEST(TextureCoveragePolicyRowsTests, AnUnreadableStoredValueIsNamedRatherThanReadAsOff)
{
    TextureCoveragePolicyInputs inputs;
    inputs.Enabled = "yes";
    const auto state = ReadTextureCoveragePolicy(inputs);
    EXPECT_FALSE(state.Satisfied);
    ExpectActionableRefusal(state.Notice);
}

// A person's off says what the picture loses, and the cutoff row still reads its stored value.
TEST(TextureCoveragePolicyRowsTests, APersonsOffSaysWhatItCostsAndStillReadsItsCutoff)
{
    TextureCoveragePolicyInputs inputs;
    inputs.Enabled = "0";
    inputs.Cutoff = "0.538";
    inputs.Compression = TextureCookCompression::BC1;  // would refuse, if the policy were on
    const auto state = ReadTextureCoveragePolicy(inputs);
    EXPECT_FALSE(state.Enabled);
    EXPECT_TRUE(state.Satisfied);
    EXPECT_TRUE(state.PersonsChoice);
    EXPECT_NE(state.Notice.find("Off, set here"), std::string::npos) << state.Notice;
    EXPECT_FLOAT_EQ(state.Cutoff, 0.538f);
}

// The regression this whole block exists for: the notice used to be built once, and the
// Compression and Usage rows wrote without re-deriving it, so an author could select BC1 with
// the policy on, see nothing, and find out at the next load. The notice must follow the values.
TEST(TextureCoveragePolicyRowsTests, TheNoticeFollowsAWriteFromAnotherRowWithoutARebuild)
{
    UIElement root;
    TextureCoveragePolicyInputs current = EnabledOn(TextureCookCompression::BC7,
                                                    TextureCookUsage::Color);
    TextureCoveragePolicyRows rows = AddTextureCoveragePolicyRows(
        &root, true, [&current]() { return current; }, [](bool) {}, [](float) {});
    ASSERT_NE(rows.Notice, nullptr);
    ASSERT_TRUE(static_cast<bool>(rows.Refresh));

    const std::string carried = rows.Notice->GetText();
    EXPECT_FALSE(rows.Notice->HasClass("hidden"));
    EXPECT_EQ(carried.find("will not load"), std::string::npos) << carried;

    // The Compression row wrote BC1 and called back.
    current.Compression = TextureCookCompression::BC1;
    rows.Refresh();
    EXPECT_FALSE(rows.Notice->HasClass("hidden"));
    ExpectActionableRefusal(rows.Notice->GetText());

    // ...and back to a format that can carry it.
    current.Compression = TextureCookCompression::BC7;
    rows.Refresh();
    EXPECT_EQ(rows.Notice->GetText(), carried);

    // The Usage row is the other way in.
    current.Usage = TextureCookUsage::Normal;
    rows.Refresh();
    EXPECT_FALSE(rows.Notice->HasClass("hidden"));
    ExpectActionableRefusal(rows.Notice->GetText());
}

// The cook ignores a stored cutoff while the policy is off, so a write there would spend a
// recook and an upload on a value nothing reads. The row says so by being switched off, and
// the block's own write guard reads the same policy state this asserts.
TEST(TextureCoveragePolicyRowsTests, TheCutoffRowIsSwitchedOffWhileThePolicyIsOff)
{
    UIElement root;
    TextureCoveragePolicyInputs current;
    current.Enabled = "0";
    current.Cutoff = "0.25";

    TextureCoveragePolicyRows rows = AddTextureCoveragePolicyRows(
        &root, true, [&current]() { return current; }, [](bool) {}, [](float) {});
    ASSERT_NE(rows.Cutoff, nullptr);

    EXPECT_FALSE(rows.Cutoff->IsEnabled());
    EXPECT_FLOAT_EQ(rows.Cutoff->GetValue(), 0.25f);

    current.Enabled = "1";
    rows.Refresh();
    EXPECT_TRUE(rows.Cutoff->IsEnabled());

    current.Enabled = "0";
    rows.Refresh();
    EXPECT_FALSE(rows.Cutoff->IsEnabled());
}

// A source that refuses metadata writes outranks the policy's own gate: turning the policy
// on cannot hand back a live cutoff field on an asset nothing here can save, and the enable
// toggle that would turn it on is off too.
TEST(TextureCoveragePolicyRowsTests, AReadOnlySourceKeepsBothRowsSwitchedOff)
{
    UIElement root;
    TextureCoveragePolicyInputs current = EnabledOn(TextureCookCompression::BC7,
                                                    TextureCookUsage::Color);

    TextureCoveragePolicyRows rows = AddTextureCoveragePolicyRows(
        &root, false, [&current]() { return current; }, [](bool) {}, [](float) {});
    ASSERT_NE(rows.Cutoff, nullptr);
    ASSERT_NE(rows.Enable, nullptr);

    EXPECT_FALSE(rows.Enable->IsEnabled());
    EXPECT_FALSE(rows.Cutoff->IsEnabled());

    rows.Refresh();
    EXPECT_FALSE(rows.Enable->IsEnabled());
    EXPECT_FALSE(rows.Cutoff->IsEnabled());
}

TEST(TextureCoveragePolicyRowsTests, ANullParentIsIgnored)
{
    const TextureCoveragePolicyRows rows = AddTextureCoveragePolicyRows(
        nullptr, true, []() { return TextureCoveragePolicyInputs{}; }, [](bool) {}, [](float) {});
    EXPECT_EQ(rows.Notice, nullptr);
    EXPECT_FALSE(static_cast<bool>(rows.Refresh));
}

} // namespace

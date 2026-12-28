// The component clipboard text names each type so that a paste finds it again, and carries the layout of its bytes, so
// a paste after a hot reload gives each field its copied value or refuses with the fix.

#include "Inspectors/ComponentClipboard/ComponentClipboardText.h"

#include "ComponentRelayoutFixture.h"
#include "Components/Name.h"
#include "Components/SceneEntityTag.h"
#include "ECS/ECSTemplates.h"
#include "ECS/World.h"
#include "EngineLogCapture.h"
#include "Inspectors/ComponentClipboard/ComponentPaste.h"
#include "Types/StringUtils.h"
#include "UndoRedo/UndoRedoService.h"

#include <gtest/gtest.h>

#include <cstring>
#include <string>
#include <vector>

using namespace GameEngine;
using ECS::Test::RelayoutComponent;

namespace
{
// A copy as the Inspector makes it.
Editor::CopiedComponent Copy(const RelayoutComponent& component, const std::vector<float>& values)
{
    return {Editor::ComponentClipboardName(component.Id()), ECS::LayoutFingerprint(component.Id()),
            RelayoutComponent::Bytes(values)};
}

std::string CopyText(const RelayoutComponent& component, const std::vector<float>& values)
{
    const Editor::CopiedComponent copied = Copy(component, values);
    return Editor::EncodeComponentClipboard({&copied, 1});
}

struct LoggedPaste
{
    Editor::ComponentClipboardPaste Paste;
    std::vector<std::string> Warnings;
};

LoggedPaste PasteWithLog(const std::string& text)
{
    LoggedPaste result;
    TestLog::ScopedEngineLogCapture capture(&result.Warnings, Logger::LogLevel::Warning);
    result.Paste = Editor::ResolveComponentPaste(text);
    Logger::Log::Flush();
    return result;
}
} // namespace

// A browser on Windows writes each line break of the text as "\r\n" and gives it back so.
TEST(ComponentClipboardText, SeveralComponentsRoundTripWithTheLineBreaksOfEachSystem)
{
    const std::vector<Editor::CopiedComponent> copied = {
        {"Stats", 0x12u, {0x00, 0xff}, {}, {"editor", "3.4"}},
        {"Tag", 0xfedcba9876543210u, {0x7a}, {{0x01, 0x02}}, {"editor", "3.4"}}};
    const std::string text = Editor::EncodeComponentClipboard(copied);
    for (const std::string& given : {text, Join(Split(text, '\n'), "\r\n")})
    {
        SCOPED_TRACE(given);
        std::vector<Editor::CopiedComponent> read;
        ASSERT_TRUE(Editor::DecodeComponentClipboard(given, read));
        ASSERT_EQ(read.size(), 2u);
        for (std::size_t index = 0; index < read.size(); ++index)
        {
            EXPECT_EQ(read[index].Name, copied[index].Name);
            EXPECT_EQ(read[index].Layout, copied[index].Layout);
            EXPECT_EQ(read[index].Bytes, copied[index].Bytes);
            EXPECT_EQ(read[index].Spline.Config, copied[index].Spline.Config);
            EXPECT_EQ(read[index].Origin.Session, copied[index].Origin.Session);
            EXPECT_EQ(read[index].Origin.World, copied[index].Origin.World);
        }
    }
}

TEST(ComponentClipboardText, TextWithoutALayoutOrCutShortIsNotAComponent)
{
    std::vector<Editor::CopiedComponent> read;
    for (const char* text : {"", "hello", "GE_COMPONENTS|", "GE_COMPONENT|Stats|00ff", "GE_COMPONENTS|Stats|00ff\n",
                             "GE_COMPONENTS|Stats|12|00|\n", "GE_COMPONENTS|Stats|12|00f||editor|3.4\n",
                             "GE_COMPONENTS|Stats|12|00zz||editor|3.4\n", "GE_COMPONENTS|Stats|12|00|zz|editor|3.4\n",
                             "GE_COMPONENTS|Stats|12|00||editor|3.4"})
        EXPECT_FALSE(Editor::DecodeComponentClipboard(text, read)) << text;
}

TEST(ComponentClipboardText, ACopyFromBeforeAReloadPastesByFieldName)
{
    ECS::World world;
    RelayoutComponent stats("ClipboardTest::Reloaded", {{"Health"}, {"Armor"}});
    const std::string first = CopyText(stats, {10.0f, 20.0f});
    EXPECT_EQ(Editor::ResolveComponentPaste(first).Components.at(0).Bytes, RelayoutComponent::Bytes({10.0f, 20.0f}));

    stats.Relayout(world, {{"Armor"}, {"Health"}});
    const std::string second = CopyText(stats, {30.0f, 40.0f});
    stats.Relayout(world, {{"Health"}, {"Speed", 5.0f}, {"Armor"}});

    const auto swapped = Editor::ResolveComponentPaste(first);
    ASSERT_EQ(swapped.Components.size(), 1u);
    EXPECT_EQ(swapped.Components[0].Bytes, RelayoutComponent::Bytes({10.0f, 5.0f, 20.0f}));
    EXPECT_TRUE(swapped.Refusal.empty());
    EXPECT_EQ(Editor::ResolveComponentPaste(second).Components.at(0).Bytes,
              RelayoutComponent::Bytes({40.0f, 5.0f, 30.0f}));
}

// A script component registers a type name and no title. The Inspector shows the name as words, which name no type.
TEST(ComponentClipboardText, AComponentWithNoRegisteredTitlePastes)
{
    RelayoutComponent stats("ClipboardTest.ScriptStats", {{"Health"}, {"Armor"}});
    const auto paste = Editor::ResolveComponentPaste(CopyText(stats, {10.0f, 20.0f}));
    ASSERT_EQ(paste.Components.size(), 1u);
    EXPECT_EQ(paste.Components[0].TypeId, stats.Id());
    EXPECT_EQ(paste.Components[0].Bytes, RelayoutComponent::Bytes({10.0f, 20.0f}));
    EXPECT_EQ(paste.Titles, std::vector<std::string>{"Script Stats"});
    EXPECT_TRUE(paste.Refusal.empty()) << paste.Refusal;
}

TEST(ComponentClipboardText, APasteOfSeveralPastesEachKnownTypeAndNamesTheOthers)
{
    RelayoutComponent stats("ClipboardTest.StatsOfSeveral", {{"Health"}});
    const ECS::ComponentTypeId nameId = ECS::GetComponentTypeId<Components::Name>();
    ASSERT_EQ(Editor::ComponentClipboardName(nameId), "Name");
    const std::vector<Editor::CopiedComponent> copied = {
        {"Name", ECS::LayoutFingerprint(nameId), std::vector<std::uint8_t>(sizeof(Components::Name))},
        {"ClipboardTest.Unloaded", 0x12u, {0x00}},
        Copy(stats, {10.0f}),
        {"ClipboardTest.AlsoUnloaded", 0x12u, {0x00}}};

    const auto [paste, warnings] = PasteWithLog(Editor::EncodeComponentClipboard(copied));

    ASSERT_EQ(paste.Components.size(), 2u);
    EXPECT_EQ(paste.Components[0].TypeId, nameId);
    EXPECT_EQ(paste.Components[1].TypeId, stats.Id());
    EXPECT_NE(paste.Refusal.find("ClipboardTest.Unloaded, ClipboardTest.AlsoUnloaded"), std::string::npos)
        << paste.Refusal;
    ASSERT_EQ(warnings.size(), 1u);
    EXPECT_NE(warnings[0].find(paste.Refusal), std::string::npos) << warnings[0];
}

// The text can come from another editor, whose addresses mean nothing here: the next read of the id would crash.
TEST(ComponentClipboardText, AComponentThatHoldsAnAddressIsRefusedWithTheFix)
{
    const ECS::ComponentTypeId tagId = ECS::GetComponentTypeId<Components::SceneEntityTag>();
    const Components::SceneEntityTag tag = Components::MakeSceneEntityTag("crate.lid");
    Editor::CopiedComponent copied{Editor::ComponentClipboardName(tagId), ECS::LayoutFingerprint(tagId),
                                   std::vector<std::uint8_t>(sizeof(tag))};
    std::memcpy(copied.Bytes.data(), &tag, sizeof(tag));

    const auto [paste, warnings] = PasteWithLog(Editor::EncodeComponentClipboard({&copied, 1}));

    EXPECT_TRUE(paste.Components.empty());
    EXPECT_EQ(paste.Refusal, "Not pasted: Scene Entity Tag. The copied text names memory of the editor that made the "
                             "copy. Set the values by hand.");
    EXPECT_EQ(warnings.size(), 1u);
}

// The text of an editor that has another build of the component.
TEST(ComponentClipboardText, ACopyInAnUnknownLayoutIsRefusedWithTheFix)
{
    RelayoutComponent here("ClipboardTest::Here", {{"Health"}, {"Armor"}});
    RelayoutComponent elsewhere("ClipboardTest::Elsewhere", {{"Armor"}, {"Health"}});
    Editor::CopiedComponent copied = Copy(elsewhere, {10.0f, 20.0f});
    copied.Name = Editor::ComponentClipboardName(here.Id());
    const auto paste = Editor::ResolveComponentPaste(Editor::EncodeComponentClipboard({&copied, 1}));
    EXPECT_TRUE(paste.Components.empty());
    EXPECT_NE(paste.Refusal.find("Here"), std::string::npos) << paste.Refusal;
    EXPECT_NE(paste.Refusal.find("Copy the component again"), std::string::npos) << paste.Refusal;
}

// Text that was edited by hand or damaged: the layout is known, now or from before a reload, and the bytes do not fill
// it.
TEST(ComponentClipboardText, BytesThatDoNotFillTheirLayoutAreRefusedWithTheReason)
{
    ECS::World world;
    RelayoutComponent stats("ClipboardTest::Damaged", {{"Health"}, {"Armor"}});
    const std::string shortText = CopyText(stats, {10.0f});
    const std::string longText = CopyText(stats, {10.0f, 20.0f, 30.0f});
    const ECS::EntityHandle entity = world.CreateEntity();
    Editor::UndoRedoService undo;
    const auto expectRefused = [&](const std::string& text) {
        const auto [paste, warnings] = PasteWithLog(text);
        Editor::CommitComponentPaste(world, &undo, nullptr, entity, "Paste", paste.Components, nullptr, nullptr);
        EXPECT_EQ(undo.GetUndoCount(), 0u) << text;
        EXPECT_NE(paste.Refusal.find("Damaged. The copied text holds a wrong number of bytes"), std::string::npos)
            << paste.Refusal;
        ASSERT_EQ(warnings.size(), 1u) << text;
        EXPECT_NE(warnings[0].find(paste.Refusal), std::string::npos) << warnings[0];
    };
    expectRefused(CopyText(stats, {}));
    expectRefused(shortText);
    expectRefused(longText);

    stats.Relayout(world, {{"Armor"}, {"Health"}});
    expectRefused(shortText);
    expectRefused(longText);
}

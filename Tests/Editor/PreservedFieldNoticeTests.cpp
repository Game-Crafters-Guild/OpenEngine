#include <gtest/gtest.h>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <string_view>
#include <vector>

#include "AIECS/Components/AiAgent.h"
#include "Components/Hierarchy.h"
#include "Components/Name.h"
#include "Components/Navigation/NavigationAgent.h"
#include "Components/Transform.h"
#include "ECS/Component/ComponentFieldRegistry.h"
#include "ECS/Component/ComponentRegistry.h"
#include "ECS/ECSTemplates.h"
#include "ECS/Entity.h"
#include "ECS/Query.h"
#include "ECS/UnresolvedComponentStore.h"
#include "ECS/World.h"
#include "Editor/Hierarchy/HierarchyEnableState.h"
#include "EditorChangeNotifications.h"
#include "EditorContext.h"
#include "InspectorLayoutFixture.h"
#include "InspectorRegistry.h"
#include "Inspectors/DefaultComponentInspector.h"
#include "Inspectors/LostSourceNotice.h"
#include "Inspectors/PreservedFieldNotice.h"
#include "Scene/SceneIO.h"
#include "TestTempDir.h"
#include "UI/Controls/Button.h"
#include "UI/Controls/InspectorNotice.h"
#include "UI/Controls/Label.h"
#include "UI/UIElement.h"
#include "UI/UIEvents.h"
#include "UndoRedo/UndoRedoService.h"

using GameEngine::Button;
using GameEngine::kEventButtonClick;
using GameEngine::Label;
using GameEngine::UIElement;
using GameEngine::UIEvent;
using GameEngine::ECS::ComponentTypeId;
using GameEngine::ECS::Entity;
using GameEngine::ECS::EntityHandle;
using GameEngine::ECS::PreservedField;
using GameEngine::ECS::World;
using GameEngine::EditorUI::InspectorNotice;
using InspectorLayoutTesting::FindByClass;

using GameEngine::Editor::AddPreservedComponentFieldsNotice;
using GameEngine::Editor::AddPreservedFieldNotice;

namespace
{

ComponentTypeId NameType()
{
    return GameEngine::ECS::GetComponentTypeId<GameEngine::Components::Name>();
}

ComponentTypeId TransformType()
{
    return GameEngine::ECS::GetComponentTypeId<GameEngine::Components::Transform>();
}

// Records one field of `component` as unreadable-but-preserved, exactly as a degraded load leaves
// it: authored spellings kept verbatim, the raw text alongside.
void PreserveField(World& world, EntityHandle entity, ComponentTypeId typeId,
                   const char* component, const char* field, const char* rawText)
{
    PreservedField pf;
    pf.Component = component;
    pf.Field = field;
    pf.RawText = rawText;
    pf.TypeId = typeId;
    world.GetUnresolvedComponents().AddField(entity, std::move(pf));
}

// The notices the host was given, in the order they were emitted.
std::vector<InspectorNotice*> NoticesIn(const UIElement& parent)
{
    std::vector<InspectorNotice*> out;
    for (const auto& child : parent.GetChildren())
    {
        if (auto* notice = dynamic_cast<InspectorNotice*>(child.get()))
            out.push_back(notice);
    }
    return out;
}

std::vector<std::string> NoticeTextsIn(const UIElement& parent)
{
    std::vector<std::string> out;
    for (InspectorNotice* notice : NoticesIn(parent))
    {
        if (const auto* label = dynamic_cast<const Label*>(FindByClass(notice, "inspector-notice-text")))
            out.push_back(label->GetText());
    }
    return out;
}

// The discard buttons, in the order the notices were emitted: each notice's action while it is shown.
std::vector<Button*> DiscardButtonsIn(const UIElement& parent)
{
    std::vector<Button*> out;
    for (InspectorNotice* notice : NoticesIn(parent))
    {
        auto* action = dynamic_cast<Button*>(FindByClass(notice, "inspector-notice-action"));
        if (action && !action->HasClass("hidden") && action->GetText() == "Discard preserved value")
            out.push_back(action);
    }
    return out;
}

void Click(Button& button)
{
    UIEvent e{};
    e.Id = kEventButtonClick;
    e.Target = &button;
    e.CurrentTarget = &button;
    button.DispatchEvent(e);
}

} // namespace

// The gap this notice closes. A component with a registered custom inspector never reaches the
// reflection-driven path, so the per-field notice below is never emitted for it: the row shows the
// fallback, looks chosen, and a save writes the authored text instead. Nothing said so.
TEST(PreservedFieldNotice, ComponentLevelNoticeCarriesTheAuthoredTextAndNamesTheField)
{
    World world;
    Entity fence = world.Create();
    fence.Set(GameEngine::Components::Name{});
    world.ProcessCommands();

    PreserveField(world, fence.GetHandle(), NameType(), "SplineFence", "SpanGrade", "Cantilevered");

    UIElement host;
    AddPreservedComponentFieldsNotice(&host, world, fence.GetHandle(), NameType(), nullptr, {});

    const std::vector<std::string> warnings = NoticeTextsIn(host);
    ASSERT_EQ(warnings.size(), 1u) << "one notice per preserved field of this component";
    EXPECT_NE(warnings[0].find("Cantilevered"), std::string::npos)
        << "the authored text is the thing the user cannot see anywhere else:\n"
        << warnings[0];
    EXPECT_NE(warnings[0].find("SpanGrade"), std::string::npos)
        << "hoisted to the component, nothing else says which field is meant:\n"
        << warnings[0];
    EXPECT_NE(warnings[0].find("could not be read"), std::string::npos) << warnings[0];

    EXPECT_EQ(DiscardButtonsIn(host).size(), 1u) << "and the one action that resolves it";
}

// A healthy component must get no banner at all — one on ordinary content teaches the user to
// ignore every one of them.
TEST(PreservedFieldNotice, ComponentWithNothingPreservedGetsNoNotice)
{
    World world;
    Entity clean = world.Create();
    clean.Set(GameEngine::Components::Name{});
    world.ProcessCommands();

    UIElement host;
    AddPreservedComponentFieldsNotice(&host, world, clean.GetHandle(), NameType(), nullptr, {});

    EXPECT_TRUE(host.GetChildren().empty());
}

// Keeps the line `field` = `rawText` of `typeId` on `entity` as a load keeps a line whose field the
// component does not have yet.
static void KeepAwaitedLine(World& world, EntityHandle entity, ComponentTypeId typeId, const char* field, const char* rawText)
{
    PreservedField awaited;
    awaited.Component = "Name";
    awaited.Field = field;
    awaited.RawText = rawText;
    awaited.TypeId = typeId;
    awaited.AwaitsField = true;
    world.GetUnresolvedComponents().AddField(entity, std::move(awaited));
}

// A kept line of a field the component does not have yet shows the line and that the save keeps it,
// and its "Remove line" action takes the line out of the store.
TEST(PreservedFieldNotice, AKeptLineOfAMissingFieldShowsTheLineAndRemoveLineTakesItOut)
{
    World world;
    Entity fence = world.Create();
    fence.Set(GameEngine::Components::Name{});
    world.ProcessCommands();
    KeepAwaitedLine(world, fence.GetHandle(), NameType(), "Nickname", "\"Gate\"");

    bool refreshed = false;
    UIElement host;
    GameEngine::Editor::AddAwaitedFieldNotices(&host, world, fence.GetHandle(), NameType(), nullptr,
                                               [&refreshed]() { refreshed = true; });

    const std::vector<std::string> texts = NoticeTextsIn(host);
    ASSERT_EQ(texts.size(), 1u);
    EXPECT_EQ(texts[0], "The line \"Nickname = \"Gate\"\" is kept: this component has no field named Nickname. A "
                        "save writes the line back, and the value applies when your code adds the field.");
    const std::vector<InspectorNotice*> notices = NoticesIn(host);
    auto* action = dynamic_cast<Button*>(FindByClass(notices[0], "inspector-notice-action"));
    ASSERT_NE(action, nullptr);
    EXPECT_EQ(action->GetText(), "Remove line");
    Click(*action);
    EXPECT_EQ(world.GetUnresolvedComponents().FieldsFor(fence.GetHandle()), nullptr);
    EXPECT_TRUE(refreshed);
}

// A component type with the one reflected 32-bit field Count, as a game module registers it.
static ComponentTypeId CountProbeType()
{
    static const ComponentTypeId type = []
    {
        const ComponentTypeId id =
            GameEngine::ECS::ComponentRegistry::RegisterBlobComponent("NoticeCountProbe", sizeof(std::int32_t));
        const GameEngine::ECS::FieldInfo fields[] = {GameEngine::ECS::FieldInfo{
            "Count", 0, sizeof(std::int32_t), GameEngine::ECS::FieldTypeId::Int32}};
        GameEngine::ECS::ComponentFieldRegistry::RegisterOwned(id, fields, "NoticeCountProbe");
        return id;
    }();
    return type;
}

// Remove line and Discard preserved value each take authored text out of the next save, so each is a step that changes
// the component, and its undo gives the text back. The notice of a kept line names the field nearest to its name.
TEST(PreservedFieldNotice, RemoveLineAndDiscardAreStepsThatGiveTheTextBack)
{
    World world;
    Entity post = world.Create();
    world.ProcessCommands();
    ASSERT_TRUE(world.ApplyComponentBytesImmediate(post.GetHandle(), CountProbeType(),
                                                   std::vector<std::uint8_t>(sizeof(std::int32_t))));
    PreserveField(world, post.GetHandle(), CountProbeType(), "NoticeCountProbe", "Count", "many");
    KeepAwaitedLine(world, post.GetHandle(), CountProbeType(), "Cuont", "3");

    using GameEngine::Editor::EditorChangeNotifications;
    EditorChangeNotifications notifications;
    int commits = 0;
    int rebuilds = 0;
    const auto changed = notifications.SubscribeComponentChanged(
        [&commits, &rebuilds](const EditorChangeNotifications::ComponentChangedEvent& event)
        {
            EXPECT_EQ(event.componentType, CountProbeType());
            commits += event.kind == EditorChangeNotifications::ChangeKind::Commit;
            rebuilds += event.kind == EditorChangeNotifications::ChangeKind::InspectorRebuild;
        });
    GameEngine::Editor::UndoRedoService undo;
    GameEngine::EditorContext editorContext;
    editorContext.UndoRedo = &undo;
    editorContext.ChangeNotifications = &notifications;
    UIElement host;
    AddPreservedComponentFieldsNotice(&host, world, post.GetHandle(), CountProbeType(), &editorContext, {});

    const std::vector<std::string> texts = NoticeTextsIn(host);
    ASSERT_EQ(texts.size(), 2u);
    EXPECT_NE(texts[1].find("no field named Cuont (did you mean 'Count'?)."), std::string::npos) << texts[1];
    std::vector<Button*> actions;
    for (InspectorNotice* notice : NoticesIn(host))
        actions.push_back(dynamic_cast<Button*>(FindByClass(notice, "inspector-notice-action")));
    ASSERT_EQ(actions.size(), 2u);
    for (Button* action : actions)
    {
        ASSERT_NE(action, nullptr);
        Click(*action);
    }
    EXPECT_EQ(commits, 2);
    EXPECT_EQ(rebuilds, 2) << "each notice goes away";
    EXPECT_EQ(world.GetUnresolvedComponents().FieldsFor(post.GetHandle()), nullptr);
    ASSERT_EQ(undo.GetUndoCount(), 2u);
    undo.Undo();
    undo.Undo();
    notifications.Unsubscribe(changed);
    const std::vector<PreservedField>* lines = world.GetUnresolvedComponents().FieldsFor(post.GetHandle());
    ASSERT_NE(lines, nullptr);
    EXPECT_EQ(lines->size(), 2u);
}

// Discard changes what a reader of the component finds, so each reader that follows its writes sees it. No other
// component of the object counts as written. The object has its place in the Hierarchy, as each one in the editor has: a
// step gives it one, and a component that comes to an object counts as a write of each component.
TEST(PreservedFieldNotice, ADiscardedValueCountsAsAWriteOfItsComponent)
{
    World world;
    Entity fence = world.Create();
    fence.Set(GameEngine::Components::Name{});
    fence.Set(GameEngine::Components::Transform{});
    fence.Set(GameEngine::Components::HierarchyOrder{});
    world.ProcessCommands();
    PreserveField(world, fence.GetHandle(), NameType(), "Name", "Value", "Cantilevered");
    UIElement host;
    AddPreservedComponentFieldsNotice(&host, world, fence.GetHandle(), NameType(), nullptr, {});
    const std::vector<Button*> buttons = DiscardButtonsIn(host);
    ASSERT_EQ(buttons.size(), 1u);

    const auto nameVersion = world.GetEntityColumnVersion(fence.GetHandle(), NameType());
    const auto transformVersion = world.GetEntityColumnVersion(fence.GetHandle(), TransformType());
    Click(*buttons[0]);
    EXPECT_GT(world.GetEntityColumnVersion(fence.GetHandle(), NameType()), nameVersion);
    EXPECT_EQ(world.GetEntityColumnVersion(fence.GetHandle(), TransformType()), transformVersion);
}

// The reflection inspector's section notice shows only kept lines of a missing field: a value that
// could not be read has its notice over its own row.
TEST(PreservedFieldNotice, TheSectionNoticeOfTheReflectionInspectorLeavesReadFailuresToTheirRows)
{
    World world;
    Entity fence = world.Create();
    fence.Set(GameEngine::Components::Name{});
    world.ProcessCommands();
    PreserveField(world, fence.GetHandle(), NameType(), "Name", "Value", "Cantilevered");
    KeepAwaitedLine(world, fence.GetHandle(), NameType(), "Nickname", "\"Gate\"");

    UIElement host;
    GameEngine::Editor::AddAwaitedFieldNotices(&host, world, fence.GetHandle(), NameType(), nullptr, {});

    EXPECT_EQ(NoticesIn(host).size(), 1u);
}

// The store is keyed per entity, not per component, so a notice that did not filter would report
// another component's unreadable value inside this section.
TEST(PreservedFieldNotice, OnlyTheSectionsOwnComponentIsListed)
{
    World world;
    Entity e = world.Create();
    e.Set(GameEngine::Components::Name{});
    world.ProcessCommands();

    PreserveField(world, e.GetHandle(), NameType(), "SplineFence", "SpanGrade", "Cantilevered");
    PreserveField(world, e.GetHandle(), TransformType(), "HLODVolume", "CellSize", "notanumber");

    UIElement host;
    AddPreservedComponentFieldsNotice(&host, world, e.GetHandle(), NameType(), nullptr, {});

    const std::vector<std::string> warnings = NoticeTextsIn(host);
    ASSERT_EQ(warnings.size(), 1u);
    EXPECT_NE(warnings[0].find("SpanGrade"), std::string::npos) << warnings[0];
    EXPECT_EQ(warnings[0].find("notanumber"), std::string::npos)
        << "another component's preserved value has no business in this section:\n"
        << warnings[0];
}

// Every preserved field of the component gets its own notice and its own discard: one button that
// discarded all of them would make the fine-grained decision impossible to express.
TEST(PreservedFieldNotice, EachPreservedFieldGetsItsOwnNoticeAndDiscard)
{
    World world;
    Entity e = world.Create();
    e.Set(GameEngine::Components::Name{});
    world.ProcessCommands();

    PreserveField(world, e.GetHandle(), NameType(), "SplineFence", "SpanGrade", "Cantilevered");
    PreserveField(world, e.GetHandle(), NameType(), "SplineFence", "Seed", "0xdecaf");

    UIElement host;
    AddPreservedComponentFieldsNotice(&host, world, e.GetHandle(), NameType(), nullptr, {});

    EXPECT_EQ(NoticeTextsIn(host).size(), 2u);
    EXPECT_EQ(DiscardButtonsIn(host).size(), 2u);
}

// Discarding is the only way to say "the fallback is what I want" in a way a save can act on, so
// the button has to reach the store — and tell the panel to rebuild, or the notice it just retired
// stays on screen.
TEST(PreservedFieldNotice, DiscardingFromTheComponentNoticeRetiresTheOverride)
{
    World world;
    Entity fence = world.Create();
    fence.Set(GameEngine::Components::Name{});
    world.ProcessCommands();

    PreserveField(world, fence.GetHandle(), NameType(), "SplineFence", "SpanGrade", "Cantilevered");

    bool refreshed = false;
    UIElement host;
    AddPreservedComponentFieldsNotice(&host, world, fence.GetHandle(), NameType(), nullptr,
                                      [&refreshed]() { refreshed = true; });

    std::vector<Button*> buttons = DiscardButtonsIn(host);
    ASSERT_EQ(buttons.size(), 1u);

    const auto* before = world.GetUnresolvedComponents().FieldsFor(fence.GetHandle());
    ASSERT_NE(before, nullptr) << "precondition: the override is in the store before the click";

    Click(*buttons[0]);

    EXPECT_EQ(world.GetUnresolvedComponents().FieldsFor(fence.GetHandle()), nullptr)
        << "the discard must reach the store, not just the widget";
    EXPECT_TRUE(refreshed) << "the panel has to rebuild or the retired notice stays on screen";
}

// The reflection-driven path is untouched: its per-field notice sits over the row it describes, so
// it does NOT repeat the field name the row already carries.
TEST(PreservedFieldNotice, PerFieldNoticeStillCoversTheReflectionPath)
{
    World world;
    Entity volume = world.Create();
    volume.Set(GameEngine::Components::Name{});
    world.ProcessCommands();

    PreserveField(world, volume.GetHandle(), NameType(), "HLODVolume", "CellSize", "notanumber");

    UIElement host;
    AddPreservedFieldNotice(&host, world, volume.GetHandle(), NameType(), "CellSize", nullptr, {});

    const std::vector<std::string> warnings = NoticeTextsIn(host);
    ASSERT_EQ(warnings.size(), 1u);
    EXPECT_NE(warnings[0].find("notanumber"), std::string::npos) << warnings[0];
    EXPECT_NE(warnings[0].find("The field below"), std::string::npos)
        << "the inline form points at the row underneath it:\n"
        << warnings[0];
    EXPECT_EQ(DiscardButtonsIn(host).size(), 1u);
}

// Authored spelling is what the file and the inspector carry; the loader's own matching is
// case-insensitive, and a notice that was stricter would show a discard that finds nothing.
TEST(PreservedFieldNotice, PerFieldLookupMatchesTheAuthoredSpellingCaseInsensitively)
{
    World world;
    Entity e = world.Create();
    e.Set(GameEngine::Components::Name{});
    world.ProcessCommands();

    PreserveField(world, e.GetHandle(), NameType(), "SplineFence", "spangrade", "Cantilevered");

    UIElement host;
    AddPreservedFieldNotice(&host, world, e.GetHandle(), NameType(), "SpanGrade", nullptr, {});

    EXPECT_EQ(NoticeTextsIn(host).size(), 1u);
}

// An AI Agent shows no field, so its section has one notice for the whole component. The field rows add no second one.
TEST(PreservedFieldNotice, AComponentThatShowsNoFieldGetsNoNoticeFromItsFieldRows)
{
    World world;
    const EntityHandle agent = world.CreateEntity();
    world.AddComponentImmediate(agent, GameEngine::Components::AiAgent{});
    const ComponentTypeId type = GameEngine::ECS::GetComponentTypeId<GameEngine::Components::AiAgent>();
    ASSERT_FALSE(GameEngine::ECS::ComponentFieldRegistry::Get(type).empty());
    PreserveField(world, agent, type, "AiAgent", "cadence", "fast");
    UIElement host;
    GameEngine::InspectorContext context;
    context.Parent = &host;
    context.World = &world;
    context.Entity = agent;
    EXPECT_FALSE(GameEngine::RenderDefaultComponentInspector(context, type));
    EXPECT_TRUE(NoticesIn(host).empty());
    AddPreservedComponentFieldsNotice(&host, world, agent, type, nullptr, {});
    EXPECT_EQ(NoticesIn(host).size(), 1u);
}

// A link whose id names no object of the scene: the notice says that a save keeps it and what to do.
TEST(PreservedFieldNotice, AKeptLinkThatNamesNoObjectSaysWhatASaveDoes)
{
    const GameEngine::TestUtils::ScopedTempDir directory{
        GameEngine::TestUtils::MakeUniqueTempDirectory("KeptPlainLinkNotice")};
    const std::filesystem::path file = directory.Path() / "main.scene";
    std::ofstream(file, std::ios::binary) << "[scene name=\"Main\" version=1]\n"
                                             "[entity id=\"guard\"]\nNavigationAgent.Surface = \"gone\"\n";
    World world;
    const auto read = GameEngine::Scene::ReadSceneInto(world, file, {}, {});
    ASSERT_TRUE(read);
    ASSERT_EQ(read.Degradation.skips.size(), 1u);
    UIElement row;
    AddPreservedFieldNotice(&row, world, read.Degradation.skips.front().entityHandle,
                            GameEngine::ECS::GetComponentTypeId<GameEngine::Components::NavigationAgent>(), "Surface",
                            nullptr, {});
    EXPECT_EQ(NoticeTextsIn(row),
              std::vector<std::string>{"No object had the id 'gone' when the scene opened. The link is kept, and a save "
                                       "writes it back. Set the field, or discard the link. For a project of "
                                       "an older engine, run convert_project.py on the project."});
}

// A link to an object that the subscene does not have: the notice says that it is kept and how to use it. The switch of
// the subscene in the Hierarchy goes into the file, and neither the switch nor its undo changes the link.
TEST(PreservedFieldNotice, AKeptLinkIntoASubsceneSaysWhyItIsEmptyAndStaysThroughAnUndoneSwitch)
{
    const GameEngine::TestUtils::ScopedTempDir directory{
        GameEngine::TestUtils::MakeUniqueTempDirectory("KeptLinkNotice")};
    const std::filesystem::path file = directory.Path() / "main.scene";
    std::ofstream(directory.Path() / "village.scene", std::ios::binary) << "[scene name=\"Village\" version=1]\n";
    std::ofstream(file, std::ios::binary) << "[scene name=\"Main\" version=1]\n"
                                             "[resource id=\"v\" path=\"village.scene\"]\n"
                                             "[entity id=\"guard\"]\nNavigationAgent.Surface = \"village.wall\"\n"
                                             "[subscene id=\"village\" source=\"v\"]\nenabled = false\n";
    World world;
    ASSERT_TRUE(GameEngine::Scene::ReadSceneInto(world, file, {}, {}));
    const auto save = [&world, &file]
    {
        EXPECT_TRUE(GameEngine::Scene::WriteSceneFile(world, file, {}));
        std::ifstream in(file, std::ios::binary);
        return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    };
    const std::string saved = save();
    EXPECT_NE(saved.find("NavigationAgent.Surface = \"village.wall\""), std::string::npos) << saved;

    EntityHandle guard;
    world.Query<GameEngine::ECS::Read<GameEngine::Components::NavigationAgent>>().Each(
        [&guard](EntityHandle entity, const GameEngine::Components::NavigationAgent&) { guard = entity; });
    const ComponentTypeId agent = GameEngine::ECS::GetComponentTypeId<GameEngine::Components::NavigationAgent>();
    UIElement row;
    AddPreservedFieldNotice(&row, world, guard, agent, "Surface", nullptr, {});
    EXPECT_EQ(NoticeTextsIn(row),
              std::vector<std::string>{"The subscene 'village' had no object with the id 'village.wall' when the scene "
                                       "opened. The link is kept. Open the scene again, set the "
                                       "field, or repair the file of the subscene. For a project of an "
                                       "older engine, run convert_project.py on the project."});

    EntityHandle village;
    for (const GameEngine::ECS::PreservedField& line : *world.GetUnresolvedComponents().FieldsFor(guard))
        village = line.NamedEntities.front().second;
    GameEngine::Editor::UndoRedoService undo;
    GameEngine::Editor::CommitEntityEnabledToggle(world, &undo, nullptr, {&village, 1}, true);
    ASSERT_EQ(undo.GetUndoCount(), 1u);
    const std::string switchedOn = save();
    EXPECT_NE(switchedOn.find("NavigationAgent.Surface = \"village.wall\""), std::string::npos) << switchedOn;
    EXPECT_EQ(switchedOn.find("enabled = false"), std::string::npos) << switchedOn;
    undo.Undo();
    EXPECT_EQ(save(), saved);
}

static std::vector<std::string> LostSourceNoticesOf(World& world, EntityHandle entity)
{
    UIElement host;
    GameEngine::InspectorContext context{};
    context.Parent = &host;
    context.World = &world;
    context.Entity = entity;
    GameEngine::Editor::AddLostSourceNotice(context);
    return NoticeTextsIn(host);
}

// The arrow of a scene is under a wall that the village no longer has. The Inspector says why the arrow is off, until a
// person switches it on. It says nothing on another object.
TEST(LostSourceNotice, AnObjectWhoseParentIsGoneSaysWhyItIsOff)
{
    const GameEngine::TestUtils::ScopedTempDir directory{
        GameEngine::TestUtils::MakeUniqueTempDirectory("LostSourceNotice")};
    const std::filesystem::path file = directory.Path() / "main.scene";
    std::ofstream(directory.Path() / "village.scene", std::ios::binary)
        << "[scene name=\"Village\" version=1]\n[entity id=\"gate\"]\n";
    std::ofstream(file, std::ios::binary) << "[scene name=\"Main\" version=1]\n"
                                             "[resource id=\"v\" path=\"village.scene\"]\n"
                                             "[entity id=\"arrow\" parent=\"village.wall\"]\n"
                                             "[subscene id=\"village\" source=\"v\"]\n";
    World world;
    const auto read = GameEngine::Scene::ReadSceneInto(world, file, {}, {});
    ASSERT_TRUE(read);
    ASSERT_EQ(read.Degradation.skips.size(), 1u);
    const EntityHandle arrow = read.Degradation.skips.front().entityHandle;
    EXPECT_EQ(LostSourceNoticesOf(world, arrow),
              std::vector<std::string>{"There was no object \"village.wall\" when the scene opened. "
                                       "This object is switched off, because its place is relative to that parent. "
                                       "Repair the file of the subscene or the prefab and open the scene again, or "
                                       "give this object another parent and a place, and switch it on."});
    EXPECT_TRUE(LostSourceNoticesOf(world, world.GetComponent<GameEngine::Components::Parent>(arrow)->Entity).empty());
    Entity(&world, arrow).SetEnabled(true);
    EXPECT_TRUE(LostSourceNoticesOf(world, arrow).empty());
}

// A scene places a prefab that is gone. The Inspector says at the instance why it has no parts.
TEST(LostSourceNotice, AnInstanceWithoutItsPrefabSaysWhyItHasNoParts)
{
    const GameEngine::TestUtils::ScopedTempDir directory{
        GameEngine::TestUtils::MakeUniqueTempDirectory("LostSourceNotice")};
    const std::filesystem::path file = directory.Path() / "main.scene";
    std::ofstream(file, std::ios::binary) << "[scene name=\"Main\" version=1]\n"
                                             "[resource id=\"c\" path=\"crate.prefab\"]\n"
                                             "[prefab id=\"crate\" source=\"c\"]\n";
    World world;
    const auto read = GameEngine::Scene::ReadSceneInto(world, file, {.ProjectRoot = directory.Path()}, {});
    ASSERT_TRUE(read);
    ASSERT_EQ(read.Degradation.skips.size(), 1u);
    EXPECT_EQ(LostSourceNoticesOf(world, read.Degradation.skips.front().entityHandle),
              std::vector<std::string>{"This object is an instance of a prefab that did not load, so its parts are not "
                                       "here. A save keeps the instance and its changes. Repair the prefab and open "
                                       "the scene again, or delete this object. The cause: main.scene:3: Prefab file "
                                       "not found at crate.prefab. The prefab on line 3 uses resource \"c\", which line 2 "
                                       "declares. Restore the file, change line 2, or remove the prefab on line 3, "
                                       "then open the scene again."});
}

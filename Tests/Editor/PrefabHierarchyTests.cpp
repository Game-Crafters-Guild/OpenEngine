// The prefab instance in the editor's views: the Scene View's pick climbs to the instance root,
// the instance root's Hierarchy row shows the prefab glyph over the glyph of its mesh, and the
// row's class tints the glyph and badges a member's glyph through the editor's own stylesheets.

#include <gtest/gtest.h>

#include "Editor/EditorTreeTitleIconVars.h"
#include "Editor/Entities/EditorComponentTraits.h"
#include "Editor/Hierarchy/HierarchyEntity/HierarchyEntityIcon.h"
#include "Editor/Registries/EditorPluginRegistry.h"
#include "Editor/Shortcuts/EditorShortcuts.h"
#include "RecordingContextMenu.h"
#include "Picking/PickRootResolver.h"
#include "EditorChangeNotifications.h"
#include "EditorContext.h"
#include "EngineLogCapture.h"
#include "MissingAssetTracker.h"
#include "Prefabs/PrefabHierarchyRows.h"
#include "Prefabs/PrefabService.h"

#include "AssetCore/GUID.h"
#include "AssetDatabase/IAssetStore.h"
#include "Assets/AssetManager.h"
#include "Assets/AssetRegistry.h"
#include "Components/AssetRef.h"
#include "Components/Hierarchy.h"
#include "Components/Name.h"
#include "Components/PrefabInstance.h"
#include "Components/Rendering/MeshRenderer.h"
#include "Components/SceneLostPrefab.h"
#include "Components/Transform.h"
#include "Core/DeferredActionQueue.h"
#include "Core/Engine.h"
#include "ECS/ECSTemplates.h"
#include "ECS/Entity.h"
#include "ECS/World.h"
#include "Memory/AllocationCountScope.h"
#include "Scene/SceneIO.h"
#include "Types/PathUtils.h"
#include "Types/StringUtils.h"
#include "UI/Parsers/CSSParser.h"
#include "UI/UIElement.h"
#include "UI/UIManager.h"
#include "UI/UIStyle.h"
#include "UIRgTestHarness.h"

#include <chrono>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <memory>
#include <span>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

namespace
{

using GameEngine::GUID;
using GameEngine::Components::MeshRenderer;
using GameEngine::Components::ModelRef;
using GameEngine::Components::Parent;
using GameEngine::Components::PrefabInstance;
using GameEngine::ECS::EntityHandle;
using GameEngine::ECS::World;

// The theme sheets in theme.css import order.
constexpr const char* kThemeSheets[] = {
    "Assets/UI/theme/tokens.css",
    "Assets/UI/theme/core.css",
    "Assets/UI/theme/views.css",
    "Assets/UI/theme/widgets.css",
};
constexpr uint32_t kPrefabTeal = 0xFF2EC4B6u;   // --ui_color_prefab
constexpr uint32_t kErrorRed = 0xFFFF6B6Bu;     // --ui_color_error_text
constexpr uint32_t kNeutralGlyph = 0xFFC8C8C8u; // the Hierarchy's neutral glyph tint

std::string ReadEditorFile(const std::string& relativePath)
{
    std::ifstream in(std::filesystem::path(GE_EDITOR_SOURCE_DIR) / relativePath, std::ios::binary);
    std::ostringstream text;
    text << in.rdbuf();
    return text.str();
}

// The glyph and the title of one Hierarchy row, laid out under a real UIManager.
struct HierarchyRowElements
{
    GameEngine::UIElement* Icon = nullptr;
    GameEngine::UIElement* Title = nullptr;
};

// Adds the editor's theme sheets to `ui` in theme.css import order.
void AddThemeSheets(GameEngine::UIManager& ui)
{
    for (const char* sheetPath : kThemeSheets)
    {
        GameEngine::Stylesheet sheet{};
        ASSERT_TRUE(GameEngine::UIParsing::CSSParser::ParseStylesFromString(ReadEditorFile(sheetPath), sheet))
            << "stylesheet did not parse: " << sheetPath;
        ui.AddStylesheet(std::make_shared<const GameEngine::Stylesheet>(std::move(sheet)));
    }
}

// Makes a Hierarchy row with the classes `rowClasses` and a glyph of kind `iconClass` the root of
// `ui`, and resolves its styles. The elements live until the next call.
HierarchyRowElements ShowHierarchyRow(GameEngine::UIManager& ui, std::initializer_list<const char*> rowClasses,
                                      const char* iconClass)
{
    auto panel = std::make_unique<GameEngine::UIElement>();
    panel->AddClass("hierarchy-panel");
    auto view = std::make_unique<GameEngine::UIElement>();
    auto tree = std::make_unique<GameEngine::UIElement>();
    tree->AddClass("tree");
    auto row = std::make_unique<GameEngine::UIElement>();
    row->AddClass("tree-item");
    for (const char* rowClass : rowClasses)
        row->AddClass(rowClass);
    auto title = std::make_unique<GameEngine::UIElement>();
    title->AddClass("tree-title");
    title->AddClass("tree-title-no-icon");
    auto icon = std::make_unique<GameEngine::UIElement>();
    icon->AddClass("hierarchy-preview-icon");
    icon->AddClass("entity-icon");
    icon->AddClass(iconClass);
    const HierarchyRowElements elements{icon.get(), title.get()};
    row->AddChild(std::move(title));
    row->AddChild(std::move(icon));
    tree->AddChild(std::move(row));
    view->AddChild(std::move(tree));
    panel->AddChild(std::move(view));
    ui.SetRoot(std::move(panel));
    ui.Update(1.0f / 60.0f, /*interactive=*/true);
    return elements;
}

// The glyph tint a Hierarchy row with `rowClasses` resolves for a glyph of kind `iconClass`.
uint32_t ResolveHierarchyGlyphTint(GameEngine::UIManager& ui, std::initializer_list<const char*> rowClasses,
                                   const char* iconClass)
{
    return ShowHierarchyRow(ui, rowClasses, iconClass).Icon->GetResolvedStyle().Visual.BackgroundImage.Tint;
}

// Sets the Hierarchy icon size on the tree view that ShowHierarchyRow made, as the Hierarchy settings do.
void SetHierarchyIconSize(GameEngine::UIManager& ui, float iconSizePx)
{
    GameEngine::ApplyTreeTitleIconLayoutVars(ui.GetRootElement()->GetChildren().front().get(), iconSizePx);
    ui.Update(1.0f / 60.0f, /*interactive=*/true);
}

// The smallest Hierarchy icon size that carries the member badge.
constexpr float kSmallestBadgedIconPx = 20.0f;

// True when `title` draws the teal member badge.
bool ShowsMemberBadge(const GameEngine::UIElement& title)
{
    const GameEngine::BackgroundImageStyle& image = title.GetResolvedStyle().Visual.BackgroundImage;
    return image.HasImage && image.Source.Value.ends_with("prefab-member-badge.svg") && image.Tint == kPrefabTeal;
}

GameEngine::Editor::EditorChangeNotifications& HierarchyNotifications()
{
    static GameEngine::Editor::EditorChangeNotifications s_Notifications;
    return s_Notifications;
}

void DecorateEntityRow(World& world, EntityHandle entity, GameEngine::UIElement& row)
{
    GameEngine::Editor::HierarchyRowParts parts{row, nullptr};
    GameEngine::Editor::ApplyHierarchyRowDecorations(world, entity, parts);
}

EntityHandle FirstChildOfParent(World& world, EntityHandle parent)
{
    EntityHandle child;
    world.Query<GameEngine::ECS::Read<Parent>>().IncludeDisabled().Each(
        [&child, parent](EntityHandle entity, const Parent& link)
        {
            if (link.Entity == parent && !child.IsValid())
                child = entity;
        });
    return child;
}

class PrefabHierarchyTests : public ::testing::Test
{
  protected:
    void SetUp() override
    {
        // The prefab menu reads the asset registry, so the engine must run.
        GameEngine::EngineCore& engine = GameEngine::EngineCore::GetInstance();
        if (!engine.IsInitialized())
        {
            GameEngine::ApplicationConfig config{};
            config.AssetDirectory = ".";
            config.WorkspaceDirectory = ".";
            config.EnableEditor = true;
            ASSERT_TRUE(engine.Initialize(config));
        }
        GameEngine::Editor::RegisterPrefabEditor(HierarchyNotifications(), nullptr, nullptr, {}, {});
        m_AssetFolder = engine.GetAssetManager().GetAssetRoot() /
                        ("ge_prefab_hierarchy_" +
                         std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    }

    void TearDown() override
    {
        std::error_code error;
        std::filesystem::remove_all(m_AssetFolder, error);
    }

    std::filesystem::path WriteAsset(const std::string& relativePath, std::string_view text)
    {
        const std::filesystem::path path = (m_AssetFolder / relativePath).lexically_normal();
        std::filesystem::create_directories(path.parent_path());
        std::ofstream(path, std::ios::binary) << text;
        EXPECT_TRUE(GameEngine::EngineCore::GetInstance().GetAssetManager().GetRegistry().RegisterAssetByPath(path).IsOk());
        return path;
    }

    // Tells the asset manager's listeners that `file` came or went, as the file watcher's report does. The asset table
    // keeps the row of a file that went, as the table of a project with a history does.
    static void ReportFile(const std::filesystem::path& file, bool isThere)
    {
        GameEngine::AssetManager& assets = GameEngine::EngineCore::GetInstance().GetAssetManager();
        GameEngine::AssetRegistry& registry = assets.GetRegistry();
        if (isThere)
            EXPECT_TRUE(registry.RegisterAssetByPath(file).IsOk());
        const GUID guid = registry.GetAssetGUID(file);
        EXPECT_FALSE(guid.IsNull());
        if (!isThere)
        {
            EXPECT_TRUE(registry.TryUnregisterAssetByPath(file));
            GameEngine::AssetDatabase::AssetRecord row;
            row.guid = guid;
            row.path = GameEngine::PathToUtf8(file.lexically_relative(registry.GetAssetRoot()));
            row.type = GameEngine::AssetType::Prefab;
            row.missing = true;
            EXPECT_TRUE(registry.ProjectSourcePinned()->Store->UpsertAsset(row));
        }
        assets.FilesChanged.Invoke(std::span(&guid, 1));
    }

    EntityHandle PlacePrefabAtOrigin(World& world, const std::filesystem::path& file)
    {
        GameEngine::Components::Transform transform{};
        transform.SetIdentity();
        return GameEngine::Editor::PrefabService(GameEngine::EngineCore::GetInstance().GetAssetManager())
            .Place(world, file, transform, {});
    }

    std::uint64_t MeasureDecorateAllocations(const std::filesystem::path& prefabFile, std::size_t instanceCount,
                                             std::size_t unrelatedParentPairs)
    {
        World world;
        std::vector<EntityHandle> roots;
        std::vector<EntityHandle> lids;
        roots.reserve(instanceCount);
        lids.reserve(instanceCount);
        for (std::size_t instanceIndex = 0; instanceIndex < instanceCount; ++instanceIndex)
        {
            const EntityHandle root = PlacePrefabAtOrigin(world, prefabFile);
            EXPECT_TRUE(root.IsValid());
            const EntityHandle lid = FirstChildOfParent(world, root);
            EXPECT_TRUE(lid.IsValid());
            roots.push_back(root);
            lids.push_back(lid);
        }
        for (std::size_t pairIndex = 0; pairIndex < unrelatedParentPairs; ++pairIndex)
        {
            const EntityHandle parent = world.CreateEntity();
            const EntityHandle child = world.CreateEntity();
            world.AddComponentImmediate(child, Parent{parent});
        }

        GameEngine::UIElement row;
        DecorateEntityRow(world, roots.front(), row);
        EXPECT_TRUE(row.HasClass("hierarchy-prefab-root"));

        GameEngine::Memory::AllocationCountScope scope(GameEngine::Memory::CountWindow::ThisThread);
        for (std::size_t instanceIndex = 1; instanceIndex < roots.size(); ++instanceIndex)
        {
            DecorateEntityRow(world, roots[instanceIndex], row);
            EXPECT_TRUE(row.HasClass("hierarchy-prefab-root"));
            EXPECT_FALSE(row.HasClass("hierarchy-prefab-overridden"));
            EXPECT_FALSE(row.HasClass("hierarchy-prefab-added"));

            DecorateEntityRow(world, lids[instanceIndex], row);
            EXPECT_TRUE(row.HasClass("hierarchy-prefab-member"));
            EXPECT_FALSE(row.HasClass("hierarchy-prefab-overridden"));
            EXPECT_FALSE(row.HasClass("hierarchy-prefab-added"));
        }
        return scope.Count();
    }

    // An entity that renders `model`, under `parent` when it is valid.
    EntityHandle CreateModelEntity(const GUID& model, EntityHandle parent)
    {
        const EntityHandle e = m_World.CreateEntity();
        MeshRenderer renderer{};
        renderer.modelAssetGuid = ModelRef(model);
        m_World.AddComponentImmediate(e, renderer);
        if (parent.IsValid())
            m_World.AddComponentImmediate(e, Parent{parent});
        return e;
    }

    EntityHandle CreateInstanceRoot(const GUID& model, EntityHandle parent)
    {
        const EntityHandle e = CreateModelEntity(model, parent);
        m_World.AddComponentImmediate(e, PrefabInstance{GUID::Generate()});
        return e;
    }

    World m_World;
    std::filesystem::path m_AssetFolder;
};

TEST_F(PrefabHierarchyTests, APickInsideAnInstanceClimbsToItsRoot)
{
    // The root renders another model than its children, so the model rule alone stops below it.
    const GUID crateModel = GUID::Generate();
    const GUID lidModel = GUID::Generate();
    const EntityHandle root = CreateInstanceRoot(crateModel, {});
    const EntityHandle lid = CreateModelEntity(lidModel, root);
    const EntityHandle handle = CreateModelEntity(lidModel, lid);

    EXPECT_EQ(GameEngine::Editor::Picking::ResolvePickRoot(m_World, handle), root);
    EXPECT_EQ(GameEngine::Editor::Picking::ResolvePickRoot(m_World, root), root);
}

TEST_F(PrefabHierarchyTests, APickInsideANestedInstanceClimbsToTheOutermostRoot)
{
    const GUID houseModel = GUID::Generate();
    const GUID porchModel = GUID::Generate();
    const EntityHandle house = CreateInstanceRoot(houseModel, {});
    const EntityHandle porch = CreateInstanceRoot(porchModel, house);
    const EntityHandle step = CreateModelEntity(porchModel, porch);

    EXPECT_EQ(GameEngine::Editor::Picking::ResolvePickRoot(m_World, step), house);
}

TEST_F(PrefabHierarchyTests, AnInstanceRootRowShowsThePrefabGlyphOverItsModel)
{
    const EntityHandle root = CreateInstanceRoot(GUID::Generate(), {});
    const EntityHandle plain = CreateModelEntity(GUID::Generate(), {});
    GameEngine::UIElement rootRow;
    GameEngine::UIElement plainRow;

    GameEngine::Editor::ApplyHierarchyEntityIconClasses(&m_World, &rootRow, root);
    GameEngine::Editor::ApplyHierarchyEntityIconClasses(&m_World, &plainRow, plain);

    EXPECT_TRUE(rootRow.HasClass("hierarchy-entity-prefab"));
    EXPECT_FALSE(rootRow.HasClass("hierarchy-entity-model"));
    EXPECT_TRUE(GameEngine::Editor::EntityIconIsCssOnly(rootRow));
    EXPECT_TRUE(plainRow.HasClass("hierarchy-entity-model"));
}

TEST(PrefabHierarchyGlyphTint, TheRowClassTintsTheInstanceGlyph)
{
    GameEngine::Rendering::IDevice* device = SharedHeadlessDevice();
    if (!device)
        GTEST_SKIP() << "no Vulkan device";
    GameEngine::UIManager ui(device);
    AddThemeSheets(ui);
    if (HasFatalFailure())
        return;

    EXPECT_EQ(ResolveHierarchyGlyphTint(ui, {"hierarchy-prefab-root"}, "hierarchy-entity-prefab"), kPrefabTeal);
    EXPECT_EQ(ResolveHierarchyGlyphTint(ui, {"hierarchy-prefab-missing"}, "hierarchy-entity-prefab"), kErrorRed);
    EXPECT_EQ(ResolveHierarchyGlyphTint(ui, {}, "hierarchy-entity-empty"), kNeutralGlyph);
}

// A member rests in the full teal with the badge on its glyph, also when selected; the root has no badge.
TEST(PrefabHierarchyGlyphTint, AMemberRowShowsAFullTealNameAndABadgeOnItsGlyph)
{
    GameEngine::Rendering::IDevice* device = SharedHeadlessDevice();
    if (!device)
        GTEST_SKIP() << "no Vulkan device";
    GameEngine::UIManager ui(device);
    AddThemeSheets(ui);
    if (HasFatalFailure())
        return;

    const HierarchyRowElements member = ShowHierarchyRow(ui, {"hierarchy-prefab-member"}, "hierarchy-entity-shape-cube");
    SetHierarchyIconSize(ui, kSmallestBadgedIconPx);
    EXPECT_EQ(member.Title->GetResolvedStyle().Visual.LocalOpacity, 1.0f);
    EXPECT_EQ(member.Title->GetResolvedStyle().Visual.Color, kPrefabTeal);
    EXPECT_TRUE(ShowsMemberBadge(*member.Title));
    // The badge is the prefab cube in miniature: three face paths and a hexagon outline. It has no
    // round shape, so it does not read as the round override dot in the gutter.
    const std::string badge = ReadEditorFile("Assets/Icons/prefab-member-badge.svg");
    EXPECT_EQ(GameEngine::CountOccurrences(badge, "<path"), 4u) << "three cube faces and the outline";
    const std::string_view text = badge;
    for (std::size_t at = text.find("<path"); at != std::string_view::npos; at = text.find("<path", at + 1))
    {
        const std::size_t data = text.find(" d=\"", at) + 4;
        const std::string_view pathData = text.substr(data, text.find('"', data) - data);
        EXPECT_EQ(pathData.find_first_of("AaCcQqSsTt"), std::string_view::npos) << "a curve in the path: " << pathData;
    }
    EXPECT_EQ(badge.find("<rect"), std::string::npos);
    EXPECT_EQ(badge.find("<circle"), std::string::npos);
    EXPECT_EQ(badge.find("<ellipse"), std::string::npos);
    // The badge is at the left edge of the title, so that edge must be inside the glyph.
    EXPECT_GT(member.Title->GetLayoutX(), member.Icon->GetLayoutX());
    EXPECT_LT(member.Title->GetLayoutX(), member.Icon->GetLayoutX() + member.Icon->GetLayoutWidth());

    const HierarchyRowElements selected =
        ShowHierarchyRow(ui, {"hierarchy-prefab-member", "selected"}, "hierarchy-entity-shape-cube");
    SetHierarchyIconSize(ui, kSmallestBadgedIconPx);
    EXPECT_EQ(selected.Title->GetResolvedStyle().Visual.LocalOpacity, 1.0f);
    EXPECT_EQ(selected.Title->GetResolvedStyle().Visual.Color, kPrefabTeal);
    EXPECT_TRUE(ShowsMemberBadge(*selected.Title));

    const HierarchyRowElements root = ShowHierarchyRow(ui, {"hierarchy-prefab-root"}, "hierarchy-entity-prefab");
    EXPECT_FALSE(root.Title->GetResolvedStyle().Visual.BackgroundImage.HasImage);
}

// At every icon size from 20 px up the badge sits on the glyph's bottom-right corner, grows with the
// glyph, and leaves the name where a row without the badge puts it.
TEST(PrefabHierarchyGlyphTint, TheMemberBadgeFollowsTheGlyphAtEveryIconSize)
{
    GameEngine::Rendering::IDevice* device = SharedHeadlessDevice();
    if (!device)
        GTEST_SKIP() << "no Vulkan device";
    GameEngine::UIManager ui(device);
    AddThemeSheets(ui);
    if (HasFatalFailure())
        return;

    float smallerBadgePx = 0.0f;
    for (const float iconSizePx : {kSmallestBadgedIconPx, 32.0f, 64.0f})
    {
        SCOPED_TRACE(iconSizePx);
        const HierarchyRowElements plain = ShowHierarchyRow(ui, {}, "hierarchy-entity-shape-cube");
        SetHierarchyIconSize(ui, iconSizePx);
        const float plainNameX = plain.Title->GetLayoutX() + plain.Title->GetLayoutPadding().Left;

        const HierarchyRowElements member = ShowHierarchyRow(ui, {"hierarchy-prefab-member"}, "hierarchy-entity-shape-cube");
        SetHierarchyIconSize(ui, iconSizePx);
        const GameEngine::BackgroundImageStyle& badge = member.Title->GetResolvedStyle().Visual.BackgroundImage;
        ASSERT_TRUE(ShowsMemberBadge(*member.Title));
        EXPECT_EQ(badge.SizeX, badge.SizeY);
        EXPECT_GT(badge.SizeX, smallerBadgePx) << "the badge grows with the glyph";
        smallerBadgePx = badge.SizeX;

        const float glyphRight = member.Icon->GetLayoutX() + member.Icon->GetLayoutWidth();
        const float glyphBottom = member.Icon->GetLayoutY() + member.Icon->GetLayoutHeight();
        const float badgeLeft = member.Title->GetLayoutX();
        const float badgeBottom = member.Title->GetLayoutY() + member.Title->GetLayoutHeight();
        const float nameX = badgeLeft + member.Title->GetLayoutPadding().Left;
        EXPECT_EQ(member.Icon->GetLayoutWidth(), iconSizePx);
        EXPECT_LT(badgeLeft, glyphRight) << "the badge starts on the glyph";
        EXPECT_GT(badgeLeft + badge.SizeX, glyphRight) << "the badge ends past the glyph's edge";
        EXPECT_LT(badgeLeft + badge.SizeX, nameX) << "the badge ends before the name";
        EXPECT_NEAR(badgeBottom, glyphBottom, 0.5f) << "the badge sits on the glyph's bottom edge";
        EXPECT_NEAR(nameX, plainNameX, 0.5f) << "the name does not move";
    }
}

// Under 20 px the badge is too small to read as a cube and reads as a second dot beside the override
// dot, so it is not drawn: the teal name alone marks the member, and the name stays where it is.
TEST(PrefabHierarchyGlyphTint, UnderTwentyPixelsAMemberRowShowsNoBadge)
{
    GameEngine::Rendering::IDevice* device = SharedHeadlessDevice();
    if (!device)
        GTEST_SKIP() << "no Vulkan device";
    GameEngine::UIManager ui(device);
    AddThemeSheets(ui);
    if (HasFatalFailure())
        return;

    for (const float iconSizePx : {16.0f, kSmallestBadgedIconPx - 1.0f})
    {
        SCOPED_TRACE(iconSizePx);
        const HierarchyRowElements plain = ShowHierarchyRow(ui, {}, "hierarchy-entity-shape-cube");
        SetHierarchyIconSize(ui, iconSizePx);
        const float plainNameX = plain.Title->GetLayoutX() + plain.Title->GetLayoutPadding().Left;

        const HierarchyRowElements member = ShowHierarchyRow(ui, {"hierarchy-prefab-member"}, "hierarchy-entity-shape-cube");
        SetHierarchyIconSize(ui, iconSizePx);
        EXPECT_FALSE(member.Title->GetResolvedStyle().Visual.BackgroundImage.HasImage);
        EXPECT_EQ(member.Title->GetResolvedStyle().Visual.Color, kPrefabTeal) << "the name still marks the member";
        EXPECT_NEAR(member.Title->GetLayoutX() + member.Title->GetLayoutPadding().Left, plainNameX, 0.5f);
    }

    const HierarchyRowElements member = ShowHierarchyRow(ui, {"hierarchy-prefab-member"}, "hierarchy-entity-shape-cube");
    SetHierarchyIconSize(ui, kSmallestBadgedIconPx);
    EXPECT_TRUE(ShowsMemberBadge(*member.Title)) << "the badge shows from 20 px up";
}

// The Hierarchy menu of `entity`, with the entries of the prefabs alone.
void BuildPrefabMenu(GameEngine::ECS::World& world, EntityHandle entity, EditorTesting::RecordingContextMenu& menu)
{
    GameEngine::ContextMenuBuilder builder;
    for (GameEngine::Editor::IEditorPlugin* plugin : GameEngine::Editor::EditorPluginRegistry::Get().GetPlugins())
    {
        if (std::string_view(plugin->GetDescriptor().Id) == "prefabs")
            plugin->BuildHierarchyContextMenu(builder, {&world, entity, true, nullptr});
    }
    builder.Build(&menu);
}

} // namespace

// The menu on an instance offers Create Prefab, disabled there with the reason, and no entry without a command.
TEST_F(PrefabHierarchyTests, TheMenuOnAnInstanceListsCreatePrefabAndNoUnimplementedEntry)
{
    const EntityHandle root = CreateInstanceRoot(GUID::Generate(), {});
    EditorTesting::RecordingContextMenu menu;
    BuildPrefabMenu(m_World, root, menu);

    std::vector<std::string> titles;
    for (const auto& row : menu.Rows)
        titles.push_back(row.Title);
    const std::vector<std::string> expected{"Create Prefab\xe2\x80\xa6", "Select Prefab", "Unpack", "Unpack Completely"};
    EXPECT_EQ(titles, expected);
    for (const auto& row : menu.Rows)
        EXPECT_NE(row.CommandId, 0u) << row.Title;
    EXPECT_FALSE(menu.IsEnabled("Create Prefab\xe2\x80\xa6")) << "an instance is a prefab already";
    EXPECT_NE(menu.TooltipOf("Create Prefab\xe2\x80\xa6").find("is part of a prefab instance. Unpack the instance"),
              std::string::npos)
        << "the disabled entry says why and what to do";
    EXPECT_FALSE(menu.IsEnabled("Select Prefab")) << "the prefab file of this instance is not in the project";
    EXPECT_TRUE(menu.IsEnabled("Unpack"));
    EXPECT_TRUE(menu.IsEnabled("Unpack Completely"));
    EXPECT_EQ(menu.ShortcutOf("Create Prefab\xe2\x80\xa6"),
              GameEngine::Editor::CatalogShortcutLabel("Hierarchy", "Create Prefab"));

    const EntityHandle member = CreateModelEntity(GUID::Generate(), root);
    EditorTesting::RecordingContextMenu memberMenu;
    BuildPrefabMenu(m_World, member, memberMenu);
    EXPECT_FALSE(memberMenu.IsEnabled("Unpack")) << "a member is no instance root";
}

// Binding prefab rows costs each instance's subtree after the parent index warms once: unrelated
// parented entities in the world add no allocations to decorating the remaining bound rows.
TEST_F(PrefabHierarchyTests, DecoratingPrefabRowsCostDoesNotGrowWithUnrelatedParentedEntities)
{
    constexpr std::size_t kInstanceCount = 10;
    constexpr std::size_t kUnrelatedParentPairs = 400;
    constexpr std::string_view kCrateText = "[prefab version=1]\n"
                                            "[entity id=\"root\"]\n"
                                            "[entity id=\"lid\" parent=\"root\"]\n"
                                            "Name.value = \"Lid\"\n";
    const std::filesystem::path crateFile = WriteAsset("Props/Crate.prefab", kCrateText);

    // Warm the description cache capacity before comparing a small world with a bystander-heavy world.
    (void)MeasureDecorateAllocations(crateFile, kInstanceCount, 0);

    const std::uint64_t allocationsAlone = MeasureDecorateAllocations(crateFile, kInstanceCount, 0);
    const std::uint64_t allocationsWithBystanders =
        MeasureDecorateAllocations(crateFile, kInstanceCount, kUnrelatedParentPairs);
    EXPECT_EQ(allocationsWithBystanders, allocationsAlone)
        << "unrelated parented entities added allocations to DecoratePrefabRow";
}

// A prefab file that goes, and one that comes back as it was, changes no instance. The panels hear of both, also for a
// prefab that was renamed in this session. The row of a missing prefab names its last path, also when another one was
// missing before.
TEST_F(PrefabHierarchyTests, ARowFollowsItsPrefabFileThatGoesAndComesBack)
{
    constexpr std::string_view kText = "[prefab version=1]\n[entity id=\"root\"]\n";
    GameEngine::EngineCore& engine = GameEngine::EngineCore::GetInstance();
    World* world = engine.EnsurePrimaryWorld();
    ASSERT_NE(world, nullptr);
    const std::filesystem::path crate = WriteAsset("Props/Crate.prefab", kText);
    const std::filesystem::path spokes = WriteAsset("Props/Spokes.prefab", kText);
    const GUID crateGuid = engine.GetAssetManager().ResolveAssetGuid(crate);
    const GUID wheelGuid = engine.GetAssetManager().ResolveAssetGuid(spokes);
    const EntityHandle crateRoot = PlacePrefabAtOrigin(*world, crate);
    const EntityHandle wheelRoot = PlacePrefabAtOrigin(*world, spokes);
    ASSERT_TRUE(crateRoot.IsValid() && wheelRoot.IsValid());
    const std::filesystem::path wheel = spokes.parent_path() / "Wheel.prefab";
    std::filesystem::rename(spokes, wheel);
    ASSERT_TRUE(engine.GetAssetManager().GetRegistry().TryRenameAssetPath(spokes, wheel));
    GameEngine::UIElement crateRow;
    GameEngine::UIElement crateTitle;
    GameEngine::UIElement wheelRow;
    GameEngine::UIElement wheelTitle;
    int refreshes = 0;
    // The Hierarchy panel decorates each of its rows again when it hears of a structure change.
    const auto token = HierarchyNotifications().SubscribeWorldStructureChanged(
        [&](const GameEngine::Editor::EditorChangeNotifications::WorldStructureChangedEvent& change)
        {
            if (change.world != world)
                return;
            ++refreshes;
            GameEngine::Editor::HierarchyRowParts crateParts{crateRow, &crateTitle};
            GameEngine::Editor::HierarchyRowParts wheelParts{wheelRow, &wheelTitle};
            GameEngine::Editor::ApplyHierarchyRowDecorations(*world, crateRoot, crateParts);
            GameEngine::Editor::ApplyHierarchyRowDecorations(*world, wheelRoot, wheelParts);
        });

    ReportFile(crate, /*isThere=*/false);
    EXPECT_TRUE(crateRow.HasClass("hierarchy-prefab-missing"));
    EXPECT_TRUE(wheelRow.HasClass("hierarchy-prefab-root"));
    ReportFile(wheel, /*isThere=*/false);
    EXPECT_TRUE(wheelRow.HasClass("hierarchy-prefab-missing"));
    const std::string wheelText = "/Wheel.prefab (" + wheelGuid.ToString() + ")";
    EXPECT_NE(wheelTitle.GetTooltip().find(wheelText), std::string::npos)
        << wheelTitle.GetTooltip();
    ReportFile(wheel, /*isThere=*/true);
    EXPECT_FALSE(wheelRow.HasClass("hierarchy-prefab-missing"));
    EXPECT_TRUE(wheelRow.HasClass("hierarchy-prefab-root"));
    EXPECT_EQ(wheelTitle.GetTooltip(), "");
    const int before = refreshes;
    ReportFile(WriteAsset("Props/Unused.prefab", kText), /*isThere=*/true);
    EXPECT_EQ(refreshes, before) << "no instance uses that prefab";

    HierarchyNotifications().Unsubscribe(token);
    world->Clear();
    EXPECT_TRUE(engine.GetAssetManager().GetRegistry().ProjectSourcePinned()->Store->RemoveAsset(crateGuid));
}

// The row of an instance whose prefab did not load says why, and so does Create Prefab, which is off there. An object
// under it is no part of a prefab.
TEST_F(PrefabHierarchyTests, TheRowOfAnInstanceWithoutItsPrefabSaysWhy)
{
    GameEngine::Components::SceneLostPrefab lost;
    lost.SourcePath = GameEngine::Memory::ProcessLifetimeText("Props/Crate.prefab");
    lost.Reason = GameEngine::Memory::ProcessLifetimeText("Main.scene:3: Prefab file not found at Props/Crate.prefab.");
    const EntityHandle root = m_World.CreateEntity();
    m_World.AddComponentImmediate(root, lost);
    const EntityHandle child = m_World.CreateEntity();
    m_World.AddComponentImmediate(child, Parent{root});

    GameEngine::UIElement row;
    GameEngine::UIElement title;
    GameEngine::Editor::HierarchyRowParts parts{row, &title};
    GameEngine::Editor::ApplyHierarchyRowDecorations(m_World, root, parts);
    EXPECT_TRUE(row.HasClass("hierarchy-prefab-missing"));
    EXPECT_EQ(title.GetTooltip(), GameEngine::Scene::DescribeLostPrefab(m_World, root));
    EXPECT_NE(title.GetTooltip().find("Prefab file not found at Props/Crate.prefab."), std::string::npos);
    EditorTesting::RecordingContextMenu menu;
    BuildPrefabMenu(m_World, root, menu);
    EXPECT_FALSE(menu.IsEnabled("Create Prefab\xe2\x80\xa6"));
    EXPECT_EQ(menu.TooltipOf("Create Prefab\xe2\x80\xa6"), title.GetTooltip());
    GameEngine::Editor::ApplyHierarchyRowDecorations(m_World, child, parts);
    EXPECT_FALSE(row.HasClass("hierarchy-prefab-missing"));
    EXPECT_FALSE(row.HasClass("hierarchy-prefab-member"));
    EXPECT_EQ(title.GetTooltip(), "");
}

// One batch of changed files has a prefab of the scene and a material. The refresh of the prefab's rows does not scan
// the scene, so the log names the two assets that are gone.
TEST_F(PrefabHierarchyTests, AnAssetThatGoesWithAPrefabFileIsNamedInTheLog)
{
    GameEngine::EngineCore& engine = GameEngine::EngineCore::GetInstance();
    GameEngine::AssetManager& assets = engine.GetAssetManager();
    World* world = engine.EnsurePrimaryWorld();
    ASSERT_NE(world, nullptr);
    const std::filesystem::path crate = WriteAsset("Props/Crate.prefab", "[prefab version=1]\n[entity id=\"root\"]\n");
    const std::filesystem::path bronze = WriteAsset("Materials/Bronze.material", "{}");
    ASSERT_TRUE(PlacePrefabAtOrigin(*world, crate).IsValid());
    ASSERT_TRUE(assets.GetRegistry().RegisterAssetByPath(bronze).IsOk());
    const GUID gone[] = {assets.ResolveAssetGuid(crate), assets.GetRegistry().GetAssetGUID(bronze)};
    GameEngine::Components::MeshRenderer renderer;
    renderer.materialAssetGuid = GameEngine::Components::MaterialRef(gone[1]);
    world->AddComponentImmediate(world->CreateEntity(), renderer);
    GameEngine::EditorContext context{};
    context.World = world;
    context.Assets = &assets;
    context.ChangeNotifications = &HierarchyNotifications();
    GameEngine::DeferredActionQueue preUiActions;
    GameEngine::MissingAssetTracker tracker;
    tracker.Bind(&context, &preUiActions);
    tracker.RescanActive();
    ASSERT_EQ(tracker.GetMissingCount(), 0u);
    const uint32_t version = tracker.GetVersion();

    std::vector<std::string> lines;
    GameEngine::TestLog::ScopedEngineLogCapture capture(&lines, Logger::LogLevel::Warning);
    for (const std::filesystem::path& file : {crate, bronze})
    {
        EXPECT_TRUE(std::filesystem::remove(file));
        EXPECT_TRUE(assets.GetRegistry().TryUnregisterAssetByPath(file));
    }
    assets.FilesChanged.Invoke(gone);
    preUiActions.FlushOnce();

    Logger::Log::Flush();
    EXPECT_EQ(tracker.GetVersion(), version + 1) << "one batch of files scans the scene once";
    for (const char* const line : {"Crate.prefab' is gone", "Bronze.material' is gone"})
        EXPECT_EQ(GameEngine::TestLog::CountLinesContaining(lines, line), 1u) << line;
    world->Clear();
}

// Nested prefabs, added entities, reparenting, member destruction, overrides and world switches all
// decorate with current parent lists and no stale markers.
TEST_F(PrefabHierarchyTests, DecoratingPrefabRowsReflectsParentEditsNestedPrefabsAndWorldSwitches)
{
    WriteAsset("Props/Wheel.prefab", "[prefab version=1]\n"
                                     "[entity id=\"root\"]\n"
                                     "[entity id=\"hub\" parent=\"root\"]\n"
                                     "Name.value = \"Hub\"\n");
    const std::string wheelPath = m_AssetFolder.filename().generic_string() + "/Props/Wheel.prefab";
    const std::filesystem::path cartFile =
        WriteAsset("Props/Cart.prefab", "[prefab version=1]\n"
                                        "[resource id=\"wheel\" path=\"" +
                                            wheelPath +
                                            "\"]\n"
                                            "[entity id=\"root\"]\n"
                                            "[prefab id=\"wheel\" source=\"wheel\" parent=\"root\"]\n");

    World world;
    const EntityHandle plain = world.CreateEntity();
    const EntityHandle cart = PlacePrefabAtOrigin(world, cartFile);
    ASSERT_TRUE(cart.IsValid());
    const EntityHandle wheel = FirstChildOfParent(world, cart);
    ASSERT_TRUE(wheel.IsValid());
    const EntityHandle hub = FirstChildOfParent(world, wheel);
    ASSERT_TRUE(hub.IsValid());

    GameEngine::UIElement row;
    DecorateEntityRow(world, plain, row);
    EXPECT_FALSE(row.HasClass("hierarchy-prefab-root"));
    EXPECT_FALSE(row.HasClass("hierarchy-prefab-member"));
    EXPECT_FALSE(row.HasClass("hierarchy-prefab-overridden"));
    EXPECT_FALSE(row.HasClass("hierarchy-prefab-added"));

    DecorateEntityRow(world, cart, row);
    EXPECT_TRUE(row.HasClass("hierarchy-prefab-root"));
    EXPECT_FALSE(row.HasClass("hierarchy-prefab-member"));

    DecorateEntityRow(world, wheel, row);
    EXPECT_TRUE(row.HasClass("hierarchy-prefab-root"));
    EXPECT_TRUE(row.HasClass("hierarchy-prefab-member"));

    DecorateEntityRow(world, hub, row);
    EXPECT_TRUE(row.HasClass("hierarchy-prefab-member"));
    EXPECT_FALSE(row.HasClass("hierarchy-prefab-overridden"));

    // Add a child and grandchild under the nested member, then notify structure change.
    const EntityHandle added = world.CreateEntity();
    world.AddComponentImmediate(added, Parent{hub});
    const EntityHandle underAdded = world.CreateEntity();
    world.AddComponentImmediate(underAdded, Parent{added});
    GameEngine::Editor::EditorChangeNotifications::WorldStructureChangedEvent structureChange{};
    structureChange.world = &world;
    HierarchyNotifications().NotifyWorldStructureChanged(structureChange);

    DecorateEntityRow(world, added, row);
    EXPECT_TRUE(row.HasClass("hierarchy-prefab-added"));
    EXPECT_FALSE(row.HasClass("hierarchy-prefab-member"));
    DecorateEntityRow(world, underAdded, row);
    EXPECT_FALSE(row.HasClass("hierarchy-prefab-added"));
    EXPECT_FALSE(row.HasClass("hierarchy-prefab-member"));

    // Reparent the added child out of the prefab via a Parent write grant.
    world.GetComponentForWrite<Parent>(added)->Entity = plain;
    HierarchyNotifications().NotifyWorldStructureChanged(structureChange);
    DecorateEntityRow(world, added, row);
    EXPECT_FALSE(row.HasClass("hierarchy-prefab-added"));
    EXPECT_FALSE(row.HasClass("hierarchy-prefab-member"));

    // Override a field on the nested member, then destroy it so its parent marks RemovedChild.
    GameEngine::Components::Name* hubName = world.GetComponentForWrite<GameEngine::Components::Name>(hub);
    ASSERT_NE(hubName, nullptr);
    *hubName = GameEngine::Components::Name{};
    std::string_view("Axle").copy(hubName->value, sizeof(hubName->value) - 1);
    HierarchyNotifications().NotifyComponentCommit<GameEngine::Components::Name>(&world, hub);
    DecorateEntityRow(world, hub, row);
    EXPECT_TRUE(row.HasClass("hierarchy-prefab-overridden"));

    world.DestroyEntityImmediate(hub);
    HierarchyNotifications().NotifyWorldStructureChanged(structureChange);
    DecorateEntityRow(world, wheel, row);
    EXPECT_TRUE(row.HasClass("hierarchy-prefab-overridden"));

    // Switch to another world with a clean instance: no stale markers from the first world.
    World otherWorld;
    const EntityHandle otherCart = PlacePrefabAtOrigin(otherWorld, cartFile);
    ASSERT_TRUE(otherCart.IsValid());
    const EntityHandle otherWheel = FirstChildOfParent(otherWorld, otherCart);
    ASSERT_TRUE(otherWheel.IsValid());
    DecorateEntityRow(otherWorld, otherWheel, row);
    EXPECT_TRUE(row.HasClass("hierarchy-prefab-root"));
    EXPECT_TRUE(row.HasClass("hierarchy-prefab-member"));
    EXPECT_FALSE(row.HasClass("hierarchy-prefab-overridden"));
}

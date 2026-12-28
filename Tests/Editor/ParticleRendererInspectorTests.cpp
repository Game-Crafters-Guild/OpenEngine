// The Particle Renderer inspector's Sheet row: shown for a Lit renderer with one quiet notice that tells the truth for
// each state of its Particle Sheet, and the texture and grid rows a ready sheet takes over.

#include "Inspectors/Particles/ParticleRendererInspector.h"
#include "Inspectors/Particles/ParticleSheet/ParticleSheetRegistration.h"
#include "InspectorRegistry.h"

#include "AssetCore/Asset.h"
#include "AssetCore/AssetTypes.h"
#include "AssetCore/GUID.h"
#include "Assets/AssetManager.h"
#include "Assets/AssetRegistry.h"
#include "Components/Rendering/ParticleRenderer.h"
#include "Components/Rendering/Particles.h"
#include "Core/Application.h"
#include "Core/Engine.h"
#include "Editor/Registries/EditorMenuRegistry.h"
#include "ECS/ECSTemplates.h"
#include "ECS/World.h"
#include "Particles/Assets/ParticleSheet/ParticleSheetAsset.h"
#include "Scripting/ScriptsConfig.h"
#include "UI/Controls/Button.h"
#include "UI/Controls/InspectorNotice.h"
#include "UI/Controls/Label.h"
#include "UI/UIElement.h"

#include "InspectorLayoutFixture.h"
#include "TestTempDir.h"
#include "UIElementSearch.h"

#include <algorithm>
#include <filesystem>
#include <format>
#include <fstream>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

using namespace GameEngine;
using EditorTesting::FindLabel;
using InspectorLayoutTesting::FindByClass;

namespace
{
// A notice as the user reads it: its kind, its text, and its action when it shows one.
struct NoticeView
{
    std::string Text;
    bool Information = false;
    Button* Action = nullptr;
};

void CollectNotices(UIElement& root, std::vector<NoticeView>& out)
{
    if (auto* notice = dynamic_cast<EditorUI::InspectorNotice*>(&root))
    {
        NoticeView view;
        if (const auto* text = dynamic_cast<const Label*>(FindByClass(notice, "inspector-notice-text")))
            view.Text = text->GetText();
        view.Information = notice->HasClass("inspector-notice-information");
        auto* action = dynamic_cast<Button*>(FindByClass(notice, "inspector-notice-action"));
        view.Action = action && !action->HasClass("hidden") ? action : nullptr;
        out.push_back(view);
        return;
    }
    for (const auto& child : root.GetChildren())
        CollectNotices(*child, out);
}

// Where `label` stands in `labels`, or the end.
size_t PlaceOf(const std::vector<std::string>& labels, std::string_view label)
{
    return static_cast<size_t>(std::ranges::find(labels, label) - labels.begin());
}

void Click(Button& button)
{
    UIEvent event{};
    event.Id = kEventButtonClick;
    event.Target = &button;
    event.CurrentTarget = &button;
    button.DispatchEvent(event);
}

class ParticleRendererInspectorTest : public ::testing::Test
{
  protected:
    static void SetUpTestSuite()
    {
        EngineCore& engine = EngineCore::GetInstance();
        if (!engine.IsInitialized())
        {
            ScriptsConfig scripts{};
            scripts.disableClr = true;
            scripts.enableHotReload = false;
            scripts.enableAsyncHotReload = false;
            scripts.enableAutoProjectGeneration = false;
            engine.SetScriptsConfig(scripts);
            ApplicationConfig config{};
            config.AssetDirectory = ".";
            config.WorkspaceDirectory = ".";
            config.EnableEditor = true;
            ASSERT_TRUE(engine.Initialize(config));
        }
        ParticleInspectors::RegisterParticleRendererInspector();
    }

    void SetUp() override
    {
        m_TempDir = std::make_unique<TestUtils::ScopedTempDir>(
            TestUtils::MakeUniqueTempDirectory("ge_particle_renderer_inspector"));
        m_Entity = m_World.CreateEntity();
        m_World.AddComponentImmediate(m_Entity, Components::ParticleEmitter3D{});
    }

    void TearDown() override
    {
        AssetRegistry& registry = EngineCore::GetInstance().GetAssetManager().GetRegistry();
        for (const GUID& guid : m_RegisteredGuids)
            registry.UnregisterAsset(guid);
        m_TempDir.reset();
    }

    // A registry record of `type` for a file named `name` in the test folder, written with `text`.
    GUID Register(const std::string& name, AssetType type, const std::string& text = {})
    {
        const std::filesystem::path path = m_TempDir->Path() / name;
        std::ofstream(path, std::ios::binary) << text;
        AssetMetadata metadata{};
        metadata.Guid = GUID::Generate();
        metadata.Type = type;
        metadata.Name = path.stem().string();
        metadata.Extension = path.extension().string();
        metadata.Path = path;
        EXPECT_TRUE(EngineCore::GetInstance().GetAssetManager().GetRegistry().RegisterAssetMetadata(metadata));
        m_RegisteredGuids.push_back(metadata.Guid);
        return metadata.Guid;
    }

    GUID Texture(const std::string& name) { return Register(name, AssetType::Texture); }

    // A loaded Particle Sheet named `name` that names `color` (or no color texture) and two light maps in `packing`.
    GUID LoadedSheet(const std::string& name, const std::string& color, const std::string& lightMapA,
                     const std::string& lightMapB, const std::string& packing = "SignedAxes")
    {
        const std::string text = R"({"source":"Imported","contrast":1,"imported":{)" +
                                 (color.empty() ? std::string() : R"("color":")" + color + R"(",)") +
                                 R"("lightMapA":")" + lightMapA + R"(","lightMapB":")" + lightMapB +
                                 R"(","packing":")" + packing + R"(","columns":4,"rows":4,"frameCount":0}})";
        const GUID guid = Register(name + ".particlesheet", AssetType::ParticleSheet, text);
        auto asset =
            std::make_shared<Particles::ParticleSheetAsset>(guid, m_TempDir->Path() / (name + ".particlesheet"));
        EXPECT_TRUE(asset->LoadFromData({reinterpret_cast<const uint8*>(text.data()), text.size()}));
        EngineCore::GetInstance().GetAssetManager().RegisterLoadedAsset(guid, asset);
        return guid;
    }

    // Builds the inspector of a renderer with `lighting` and `sheet` under a fresh parent.
    UIElement& Build(Components::ParticleLightingMode lighting, const GUID& sheet = GUID::Null())
    {
        Components::ParticleRenderer renderer;
        renderer.Lighting = lighting;
        renderer.Sheet.Set(sheet);
        m_World.AddComponentImmediate(m_Entity, renderer);
        m_Parent = std::make_unique<UIElement>("div");
        InspectorContext context{};
        context.Parent = m_Parent.get();
        context.World = &m_World;
        context.Entity = m_Entity;
        context.OpenAsset = [this](const std::filesystem::path& path) { m_Opened.push_back(path); };
        InspectorFn* inspector = InspectorRegistry::Get().TryGetComponentInspector<Components::ParticleRenderer>();
        EXPECT_NE(inspector, nullptr);
        if (inspector)
            (*inspector)(context);
        return *m_Parent;
    }

    // Where the Lighting row stands once the inspector of a renderer with `lighting` is laid out; none with no device.
    std::optional<float> LightingRowY(Components::ParticleLightingMode lighting)
    {
        Build(lighting);
        InspectorLayoutTesting::InspectorLayoutFixture layout;
        UIElement* root = m_Parent.get();
        if (!layout.Build(std::move(m_Parent)))
            return std::nullopt;
        const UIElement* row = EditorTesting::FindLabelRow(*root, "Lighting");
        return row ? std::optional<float>(row->GetLayoutY()) : std::nullopt;
    }

    std::unique_ptr<TestUtils::ScopedTempDir> m_TempDir;
    ECS::World m_World{nullptr};
    ECS::EntityHandle m_Entity;
    std::unique_ptr<UIElement> m_Parent;
    std::vector<GUID> m_RegisteredGuids;
    std::vector<std::filesystem::path> m_Opened;
};
} // namespace

// Unlit shows no Sheet row and no notice: the sheet is not read.
TEST_F(ParticleRendererInspectorTest, AnUnlitRendererShowsNoSheetRow)
{
    UIElement& inspector = Build(Components::ParticleLightingMode::Unlit);
    EXPECT_NE(FindLabel(inspector, "Lighting"), nullptr);
    EXPECT_EQ(FindLabel(inspector, "Sheet"), nullptr);
    std::vector<NoticeView> notices;
    CollectNotices(inspector, notices);
    EXPECT_TRUE(notices.empty());
    EXPECT_NE(FindLabel(inspector, "Texture"), nullptr);
}

// The Sheet row and its notice sit under the Lighting row in the Material and Texture section, so choosing Lit adds
// rows below the control: the Lighting row stands at the same place before and after.
TEST_F(ParticleRendererInspectorTest, ChoosingLitAddsTheSheetRowUnderTheLightingRow)
{
    std::vector<std::string> labels;
    EditorTesting::CollectLabelTexts(Build(Components::ParticleLightingMode::Lit), labels);
    ASSERT_LT(PlaceOf(labels, "Sheet"), labels.size());
    EXPECT_LT(PlaceOf(labels, "Material"), PlaceOf(labels, "Lighting"));
    EXPECT_LT(PlaceOf(labels, "Lighting"), PlaceOf(labels, "Sheet"));
    EXPECT_LT(PlaceOf(labels, "Sheet"), PlaceOf(labels, "Texture"));

    const std::optional<float> unlit = LightingRowY(Components::ParticleLightingMode::Unlit);
    if (!unlit)
        GTEST_SKIP() << "no layout: no Vulkan device for the layout fixture";
    const std::optional<float> lit = LightingRowY(Components::ParticleLightingMode::Lit);
    ASSERT_TRUE(lit);
    EXPECT_FLOAT_EQ(*lit, *unlit) << "the Lighting row moved when Lit was chosen";
}

// Lit with no sheet shows the Sheet row and one quiet information notice with no action: what the particle does now,
// and how to make a sheet. The renderer's own texture and grid rows stay.
TEST_F(ParticleRendererInspectorTest, ALitRendererWithoutASheetSaysHowToMakeOne)
{
    UIElement& inspector = Build(Components::ParticleLightingMode::Lit);
    EXPECT_NE(FindLabel(inspector, "Sheet"), nullptr);
    std::vector<NoticeView> notices;
    CollectNotices(inspector, notices);
    ASSERT_EQ(notices.size(), 1u);
    EXPECT_EQ(notices[0].Text, "Lit the same from every side. To light it from each side, assign a Particle Sheet. To "
                               "make one, select its light maps in the Assets panel, right-click them, and choose "
                               "Create > Particle Sheet from Textures.");
    EXPECT_TRUE(notices[0].Information);
    EXPECT_EQ(notices[0].Action, nullptr);
    EXPECT_NE(FindLabel(inspector, "Texture"), nullptr);
    EXPECT_NE(FindLabel(inspector, "Columns"), nullptr);
}

// The no-sheet notice names the create item by the path that the Assets panel's menu shows for two textures, word for
// word.
TEST_F(ParticleRendererInspectorTest, TheNoSheetNoticeNamesTheCreateItemAsTheMenuShowsIt)
{
    ParticleInspectors::RegisterParticleSheetCreation();
    const std::vector<std::filesystem::path> textures = {m_TempDir->Path() / "A_pos.png",
                                                         m_TempDir->Path() / "A_neg.png"};
    std::string menuPath;
    const Editor::EditorMenuRegistry& registry = Editor::EditorMenuRegistry::Get();
    for (const Editor::EditorAssetMenuItemSnapshot& item : registry.AssetMenuSnapshot(textures))
        if (item.Path.find("Particle Sheet") != std::string::npos)
            menuPath = item.Path;
    ASSERT_FALSE(menuPath.empty()) << "the create item does not show for two textures";
    for (size_t slash = menuPath.find('/'); slash != std::string::npos; slash = menuPath.find('/', slash))
        menuPath.replace(slash, 1, " > ");
    UIElement& inspector = Build(Components::ParticleLightingMode::Lit);
    std::vector<NoticeView> notices;
    CollectNotices(inspector, notices);
    ASSERT_EQ(notices.size(), 1u);
    EXPECT_NE(notices[0].Text.find("choose " + menuPath + "."), std::string::npos)
        << notices[0].Text << " does not name " << menuPath;
}

// Lit with a ready sheet that has a color texture: the sheet's cells replace the texture and grid rows, and the notice
// names the sheet with an Open action that opens its file.
TEST_F(ParticleRendererInspectorTest, ALitRendererWithASheetTakesItsCellsAndOpensIt)
{
    const GUID sheet = LoadedSheet("Puff", Texture("Puff_Color.png").ToString(), Texture("Puff_pos.png").ToString(),
                                   Texture("Puff_neg.png").ToString());
    UIElement& inspector = Build(Components::ParticleLightingMode::Lit, sheet);
    for (const char* row : {"Texture", "Columns", "Rows", "Frame Count"})
        EXPECT_EQ(FindLabel(inspector, row), nullptr) << row;
    EXPECT_NE(FindLabel(inspector, "Frame Rate"), nullptr);
    std::vector<NoticeView> notices;
    CollectNotices(inspector, notices);
    ASSERT_EQ(notices.size(), 1u);
    EXPECT_EQ(notices[0].Text, "The texture, the grid, and the light from each side come from Puff.");
    ASSERT_NE(notices[0].Action, nullptr);
    Click(*notices[0].Action);
    ASSERT_EQ(m_Opened.size(), 1u);
    EXPECT_TRUE(std::filesystem::equivalent(m_Opened[0], m_TempDir->Path() / "Puff.particlesheet")) << m_Opened[0];
}

// A sheet with no color texture gives the grid and the light; the notice says what the particles show instead, by the
// channel layout: the material's texture or the procedural shape, or the shape of Light Map A's opacity.
TEST_F(ParticleRendererInspectorTest, ASheetWithNoColorTextureSaysWhatTheParticlesShow)
{
    const std::string material = "It has no color texture, so the particles show the material's texture or the "
                                 "procedural shape.";
    const std::string opacity = "It has no color texture: the particles take their shape from Light Map A's opacity.";
    for (const auto& [packing, says] : {std::pair{"SignedAxes", material}, std::pair{"RightTopBackRgba", opacity},
                                        std::pair{"TopLeftRightBottomBackFront", material}})
    {
        const GUID lightMapA = Texture(std::string(packing) + "_pos.png");
        const GUID lightMapB = Texture(std::string(packing) + "_neg.png");
        const GUID sheet =
            LoadedSheet(std::string("Flat") + packing, {}, lightMapA.ToString(), lightMapB.ToString(), packing);
        UIElement& inspector = Build(Components::ParticleLightingMode::Lit, sheet);
        std::vector<NoticeView> notices;
        CollectNotices(inspector, notices);
        ASSERT_EQ(notices.size(), 1u) << packing;
        EXPECT_EQ(notices[0].Text, std::format("The grid and the light from each side come from Flat{}. {}", packing,
                                               says))
            << packing;
    }
}

// A sheet whose light maps name no registered asset still gives the cells, and its notice names both maps.
TEST_F(ParticleRendererInspectorTest, ASheetWhoseLightMapsAreMissingSaysSo)
{
    const GUID sheet = LoadedSheet("Gone", Texture("Gone_Color.png").ToString(), GUID::Generate().ToString(),
                                   GUID::Generate().ToString());
    UIElement& inspector = Build(Components::ParticleLightingMode::Lit, sheet);
    EXPECT_EQ(FindLabel(inspector, "Texture"), nullptr);
    std::vector<NoticeView> notices;
    CollectNotices(inspector, notices);
    ASSERT_EQ(notices.size(), 1u);
    EXPECT_EQ(notices[0].Text, "Lit the same from every side: Light Map A and Light Map B of Gone are missing. Pick "
                               "both light maps in Gone.");
    EXPECT_NE(notices[0].Action, nullptr);
}

// A light map whose file is gone, while the registry keeps its record, is missing too, and the notice names that one
// map with its texture's name.
TEST_F(ParticleRendererInspectorTest, ALightMapWhoseFileIsGoneIsMissing)
{
    const GUID lightMapB = Texture("Gone_neg.png");
    const GUID sheet =
        LoadedSheet("Deleted", {}, Texture("Gone_pos.png").ToString(), lightMapB.ToString());
    std::filesystem::remove(m_TempDir->Path() / "Gone_neg.png");
    UIElement& inspector = Build(Components::ParticleLightingMode::Lit, sheet);
    std::vector<NoticeView> notices;
    CollectNotices(inspector, notices);
    ASSERT_EQ(notices.size(), 1u);
    EXPECT_EQ(notices[0].Text, "Lit the same from every side: Light Map B (Gone_neg) of Deleted is missing. Pick a "
                               "light map for Light Map B in Deleted.");
}

// A sheet file that does not parse: the notice says so and opens the file, whose inspector shows why.
TEST_F(ParticleRendererInspectorTest, ASheetThatDoesNotLoadOpensToShowWhy)
{
    const GUID sheet = Register("Broken.particlesheet", AssetType::ParticleSheet, "{ not json");
    EngineCore::GetInstance().GetAssetManager().RegisterLoadedAsset(
        sheet, std::make_shared<Particles::ParticleSheetAsset>(sheet, m_TempDir->Path() / "Broken.particlesheet"));
    UIElement& inspector = Build(Components::ParticleLightingMode::Lit, sheet);
    std::vector<NoticeView> notices;
    CollectNotices(inspector, notices);
    ASSERT_EQ(notices.size(), 1u);
    EXPECT_EQ(notices[0].Text, "Lit the same from every side: Broken does not load. Open it to see why.");
    ASSERT_NE(notices[0].Action, nullptr);
    Click(*notices[0].Action);
    EXPECT_EQ(m_Opened.size(), 1u);
}

// A sheet that is still loading shows no notice yet; the inspector rebuilds when it loads.
TEST_F(ParticleRendererInspectorTest, ASheetThatIsLoadingShowsNoNoticeYet)
{
    const GUID sheet = Register("Later.particlesheet", AssetType::ParticleSheet);
    UIElement& inspector = Build(Components::ParticleLightingMode::Lit, sheet);
    EXPECT_NE(FindLabel(inspector, "Sheet"), nullptr);
    std::vector<NoticeView> notices;
    CollectNotices(inspector, notices);
    EXPECT_TRUE(notices.empty());
}

// The grass inspector's Root Color row: Auto (RootColor == kTerrainGrassAutoRootColor, derived from
// Tip Color) or an authored colour. The row must never turn Auto into an explicit colour behind the
// user's back: the swatch shows the derived colour, so a preview or a cancel that wrote the displayed
// colour back would author it.
//
// BOUNDARY: the inspector is built in process over a live World, the picker is a stub that keeps
// the callbacks it is handed, and events go through UIElement::DispatchEvent, as in
// TerrainMaterialLibraryInspectorTests. Hit-testing, UIManager routing and the native picker window
// are not covered.

#include <gtest/gtest.h>

#include "InspectorRegistry.h"
#include "Inspectors/EditWindows/EntityEditWindows.h"
#include "Terrain/TerrainInspector.h"

#include "Components/Terrain/TerrainGrass.h"
#include "Core/Application.h"
#include "Core/Engine.h"
#include "ECS/ECSTemplates.h"
#include "ECS/Entity.h"
#include "ECS/World.h"
#include "UI/Controls/Button.h"
#include "UI/Controls/Label.h"
#include "UI/Controls/Toggle.h"
#include "UI/UIElement.h"
#include "UI/UIEvents.h"
#include "UIElementSearch.h"
#include "UndoRedo/UndoRedoService.h"
#include "UndoStepAt.h"

#include <cstdint>
#include <optional>
#include <string>

using namespace GameEngine;
using Components::TerrainGrass;

namespace
{

constexpr const char* kAutoCaption = "Auto (from ground)";
constexpr const char* kAutoFromTipCaption = "Auto (from tip color)";
constexpr const char* kAuthoredCaption = "Root";
constexpr const char* kAutoButtonId = "terrain-grass-root-color-auto";
constexpr std::uint32_t kAuthoredRoot = 0xFF233712u;
constexpr std::uint32_t kPickedRoot = 0xFF102030u;

Label* FindCaption(UIElement& element, const std::string& text)
{
    if (auto* label = dynamic_cast<Label*>(&element); label && label->HasClass("inspector-text") && label->GetText() == text)
        return label;
    for (const auto& child : element.GetChildren())
        if (Label* found = FindCaption(*child, text))
            return found;
    return nullptr;
}

using EditorTesting::FindFirst;

// The toggle on the inspector row whose label reads `text`.
Toggle* FindRowToggle(UIElement& element, const std::string& text)
{
    if (auto* label = dynamic_cast<Label*>(&element); label && label->GetText() == text)
    {
        UIElement* row = label->GetParent() ? label->GetParent()->GetParent() : nullptr;
        return row ? FindFirst<Toggle>(*row) : nullptr;
    }
    for (const auto& child : element.GetChildren())
        if (Toggle* found = FindRowToggle(*child, text))
            return found;
    return nullptr;
}

void Dispatch(UIElement& element, EventId id)
{
    UIEvent e{};
    e.Id = id;
    e.Button = 0;
    e.Target = &element;
    e.CurrentTarget = &element;
    element.DispatchEvent(e);
}

class TerrainGrassRootColorRowTest : public ::testing::Test
{
protected:
    // The grass inspector's texture rows are asset fields, which read the engine's asset registry.
    static void SetUpTestSuite()
    {
        EngineCore& engine = EngineCore::GetInstance();
        if (!engine.IsInitialized())
        {
            ApplicationConfig config{};
            config.AssetDirectory = ".";
            config.WorkspaceDirectory = ".";
            config.EnableEditor = true;
            ASSERT_TRUE(engine.Initialize(config));
        }
    }

    void Build(const TerrainGrass& grass)
    {
        RegisterTerrainInspector();
        entity = world.Create(grass).GetHandle();
        InspectorFn* inspector = InspectorRegistry::Get().TryGetComponentInspector<TerrainGrass>();
        ASSERT_NE(inspector, nullptr);
        InspectorContext ctx;
        ctx.Parent = &parent;
        ctx.World = &world;
        ctx.Entity = entity;
        ctx.Undo = &undo;
        ctx.OpenColorPickerWindow = [this](std::uint32_t argb, float, ColorPickerCallbacks callbacks)
        {
            openedArgb = argb;
            Editor::EditWindowScope* scope = callbacks.scope;
            picker = scope->Bind(std::move(callbacks));
        };
        editWindows.Serve(ctx);
        ctx.RequestInspectorRefresh = [this] { ++refreshes; };
        (*inspector)(ctx);
    }

    // Opens the picker from the Root Color row's caption, as a left mouse-down on it does.
    void OpenRootPicker(const std::string& caption)
    {
        Label* label = FindCaption(parent, caption);
        ASSERT_NE(label, nullptr) << "the Root Color row shows no '" << caption << "' caption";
        Dispatch(*label, kEventMouseDown);
        ASSERT_TRUE(picker.has_value()) << "the Root Color caption did not open the picker";
    }

    std::uint32_t RootColor() const { return world.GetComponent<TerrainGrass>(entity)->RootColor; }

    ECS::World world{nullptr};
    ECS::EntityHandle entity{};
    Editor::UndoRedoService undo;
    Editor::EntityEditWindows editWindows;
    UIElement parent{"div"};
    std::optional<ColorPickerCallbacks> picker;
    std::uint32_t openedArgb = 0;
    int refreshes = 0;
};

TEST_F(TerrainGrassRootColorRowTest, ADefaultComponentShowsAutoAndOffersNoAutoButton)
{
    Build(TerrainGrass{});
    EXPECT_NE(FindCaption(parent, kAutoCaption), nullptr) << "an Auto root does not say Auto";
    EXPECT_EQ(FindCaption(parent, kAuthoredCaption), nullptr);
    EXPECT_EQ(parent.FindById(HashStringId(kAutoButtonId)), nullptr)
        << "the Auto button is offered on a root that is already Auto";
}

TEST_F(TerrainGrassRootColorRowTest, ThePickerOpensAtTheDerivedRootAndApplyAuthorsIt)
{
    const TerrainGrass grass{};
    Build(grass);
    ASSERT_NO_FATAL_FAILURE(OpenRootPicker(kAutoCaption));
    EXPECT_EQ(openedArgb, Components::TerrainGrassResolvedRootColor(grass))
        << "the picker opened on a colour other than the resolved Root Color";

    picker->onApply(kPickedRoot, 1.0f);
    EXPECT_EQ(RootColor(), kPickedRoot) << "applying a colour did not author the root";
}

TEST_F(TerrainGrassRootColorRowTest, CancelAfterAPreviewLeavesTheRootAuto)
{
    Build(TerrainGrass{});
    ASSERT_NO_FATAL_FAILURE(OpenRootPicker(kAutoCaption));

    picker->onValueChanging(kPickedRoot, 1.0f);
    EXPECT_EQ(RootColor(), kPickedRoot) << "the preview did not reach the component";
    picker->onCancel();
    EXPECT_EQ(RootColor(), Components::kTerrainGrassAutoRootColor)
        << "cancel wrote the displayed colour back and turned Auto into an authored root";
}

TEST_F(TerrainGrassRootColorRowTest, APickIsOneUndoStep)
{
    Build(TerrainGrass{});
    ASSERT_NO_FATAL_FAILURE(OpenRootPicker(kAutoCaption));
    picker->onValueChanging(kAuthoredRoot, 1.0f);
    picker->onApply(kPickedRoot, 1.0f);
    ASSERT_EQ(undo.GetUndoCount(), 1u);
    EXPECT_STREQ(Editor::UndoStepAt(undo, 0).GetName(), "Change Root Color");
    undo.Undo();
    EXPECT_EQ(RootColor(), Components::kTerrainGrassAutoRootColor);
    undo.Redo();
    EXPECT_EQ(RootColor(), kPickedRoot);
}

// Play begins while the picker shows a color that nobody applied. Play records the open edit first, so the color is a
// step of the history. A picker that ends in another way takes its preview back.
TEST_F(TerrainGrassRootColorRowTest, APreviewIsAStepOrGoesWhenThePickerIsClosed)
{
    Build(TerrainGrass{});
    ASSERT_NO_FATAL_FAILURE(OpenRootPicker(kAutoCaption));
    picker->onValueChanging(kPickedRoot, 1.0f);
    undo.CommitPendingEdit(); // PlayModeManager::EnterPlayMode
    editWindows.Update(/*isInPlay*/ true);
    picker.reset(); // the closed window
    EXPECT_EQ(RootColor(), kPickedRoot);
    ASSERT_EQ(undo.GetUndoCount(), 1u);
    undo.Undo();
    ASSERT_EQ(RootColor(), Components::kTerrainGrassAutoRootColor);

    ASSERT_NO_FATAL_FAILURE(OpenRootPicker(kAutoCaption));
    picker->onValueChanging(kPickedRoot, 1.0f);
    editWindows.Update(/*isInPlay*/ false);
    picker.reset();
    EXPECT_EQ(RootColor(), Components::kTerrainGrassAutoRootColor) << "a preview without a step stays in the scene";
}

TEST_F(TerrainGrassRootColorRowTest, TheAutoButtonClearsAnAuthoredRoot)
{
    TerrainGrass grass{};
    grass.RootColor = kAuthoredRoot;
    Build(grass);
    EXPECT_NE(FindCaption(parent, kAuthoredCaption), nullptr) << "an authored root does not say Root";
    EXPECT_EQ(FindCaption(parent, kAutoCaption), nullptr) << "an authored root claims to be Auto";

    auto* button = dynamic_cast<Button*>(parent.FindById(HashStringId(kAutoButtonId)));
    ASSERT_NE(button, nullptr) << "an authored root offers no way back to Auto";
    Dispatch(*button, kEventButtonClick);
    EXPECT_EQ(RootColor(), Components::kTerrainGrassAutoRootColor) << "the Auto button left the root authored";
}

// With Splat Root Color off an automatic root is the tip in shade, and the row says so; turning
// Splat Root Color on rebuilds the inspector, so the row's caption follows the toggle.
TEST_F(TerrainGrassRootColorRowTest, TheAutoCaptionNamesWhereTheRootComesFrom)
{
    TerrainGrass grass{};
    grass.UseSplatRootColor = false;
    Build(grass);
    EXPECT_NE(FindCaption(parent, kAutoFromTipCaption), nullptr) << "an Auto root without the ground does not say tip color";
    EXPECT_EQ(FindCaption(parent, kAutoCaption), nullptr);

    Toggle* splat = FindRowToggle(parent, "Splat Root Color");
    ASSERT_NE(splat, nullptr) << "no Splat Root Color toggle";
    splat->SetValue(true);
    EXPECT_TRUE(world.GetComponent<TerrainGrass>(entity)->UseSplatRootColor);
    EXPECT_EQ(refreshes, 1) << "the Root Color caption keeps naming the tip after Splat Root Color turns on";
}

} // namespace

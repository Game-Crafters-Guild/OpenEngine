// The terrain inspectors' edits as undo steps: a drag or a typed value of a terrain area's Weight, a drag of the
// grass's Root Fade, and a click of the terrain's Cast Shadows or Receive Shadows toggle, each record one step that
// Undo reverts. The Weight box shows the clamped value after typing, and Escape during a Weight or a Root Fade drag
// keeps the value.
//
// BOUNDARY: the registered inspectors are built in process over a live World. A drag is driven through
// the slider's own notifications (value changing, then value changed at the release, or the cancel that
// Escape sends), a typed value through the box's text editor and Enter, and a click through
// Toggle::SetChecked; no pointer event runs.
#include <gtest/gtest.h>

#include "InspectorRegistry.h"
#include "Terrain/TerrainInspector.h"
#include "Terrain/TerrainModifier/TerrainModifierInspectors.h"

#include "Components/Terrain/Terrain.h"
#include "Components/Terrain/TerrainGrass.h"
#include "Components/Terrain/TerrainModifierVolume.h"
#include "Core/Application.h"
#include "Core/Engine.h"
#include "ECS/ECSTemplates.h"
#include "ECS/Entity.h"
#include "ECS/World.h"
#include "EditorChangeNotifications.h"
#include "Input/KeyCodes.h"
#include "UI/Controls/FloatField.h"
#include "UI/Controls/Label.h"
#include "UI/Controls/Slider.h"
#include "UI/Controls/TextField.h"
#include "UI/Controls/Toggle.h"
#include "UI/UIElement.h"
#include "UIElementSearch.h"
#include "UndoRedo/UndoRedoService.h"

#include <string>
#include <string_view>

using namespace GameEngine;

namespace
{

constexpr float kWeightBefore = 0.25f;
constexpr float kWeightDragged = 0.75f;
constexpr float kWeightMax = 1.0f;
// The default grass's Root Fade, and the ends of a drag of both thumbs.
const Components::TerrainGrass kRootFadeBefore{};
constexpr float kRootFadeDraggedStart = 0.1f;
constexpr float kRootFadeDraggedEnd = 0.6f;

using EditorTesting::FindFirst;
using EditorTesting::FindLabel;

// Types `text` into the box the way a keyboard does, then presses Enter.
void TypeAndCommit(FloatField& box, const std::string& text)
{
    TextInput* editor = FindFirst<TextInput>(box);
    ASSERT_NE(editor, nullptr);
    editor->SetValue("");
    for (const char letter : text)
        editor->OnChar(static_cast<unsigned char>(letter));
    editor->OnKey(Input::kKeyCode_Enter, 0, nullptr);
}

// The control of type T in the inspector row whose label reads `text`.
template <typename T>
T* FindRowControl(UIElement& root, std::string_view text)
{
    UIElement* row = FindLabel(root, text);
    while (row && !row->HasClass("inspector-row"))
        row = row->GetParent();
    return row ? FindFirst<T>(*row) : nullptr;
}

class TerrainInspectorUndoTest : public ::testing::Test
{
  protected:
    // The terrain inspector's asset rows read the engine's asset registry.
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

    // Builds the registered section of `TComponent` on `entity` into `parent`.
    template <typename TComponent>
    void Inspect(ECS::EntityHandle entity)
    {
        InspectorFn* inspector = InspectorRegistry::Get().TryGetComponentInspector<TComponent>();
        ASSERT_NE(inspector, nullptr);
        InspectorContext context;
        context.Parent = &parent;
        context.World = &world;
        context.Entity = entity;
        context.ChangeNotifications = &notifications;
        context.Undo = &undo;
        context.RequestInspectorRefresh = [] {};
        (*inspector)(context);
    }

    // Builds the terrain area inspector for a new area whose Weight is kWeightBefore.
    ECS::EntityHandle InspectArea()
    {
        RegisterTerrainModifierInspectors();
        Components::TerrainModifierVolume volume{};
        volume.Weight = kWeightBefore;
        const ECS::EntityHandle entity = world.Create(volume).GetHandle();
        Inspect<Components::TerrainModifierVolume>(entity);
        return entity;
    }

    float StoredWeight(ECS::EntityHandle entity)
    {
        return world.GetComponent<Components::TerrainModifierVolume>(entity)->Weight;
    }

    // Builds the grass inspector for a new terrain with the default grass.
    ECS::EntityHandle InspectGrass()
    {
        RegisterTerrainInspector();
        const ECS::EntityHandle entity = world.Create(Components::Terrain{}, Components::TerrainGrass{}).GetHandle();
        Inspect<Components::TerrainGrass>(entity);
        return entity;
    }

    const Components::TerrainGrass& StoredRootFade(ECS::EntityHandle entity)
    {
        return *world.GetComponent<Components::TerrainGrass>(entity);
    }

    // Clicks the terrain's toggle `label` once: one undo step, and Undo puts the flag back.
    void ExpectToggleClickIsOneUndoStep(std::string_view label, bool Components::Terrain::*flag)
    {
        RegisterTerrainInspector();
        const ECS::EntityHandle entity = world.Create(Components::Terrain{}).GetHandle();
        const bool before = world.GetComponent<Components::Terrain>(entity)->*flag;
        ASSERT_NO_FATAL_FAILURE(Inspect<Components::Terrain>(entity));
        Toggle* toggle = FindRowControl<Toggle>(parent, label);
        ASSERT_NE(toggle, nullptr) << "the terrain inspector shows no " << label << " toggle";

        toggle->SetChecked(!before);

        ASSERT_EQ(world.GetComponent<Components::Terrain>(entity)->*flag, !before) << "the click wrote no flag";
        EXPECT_EQ(undo.GetUndoCount(), 1u) << "a click of " << label << " is one undo step";
        undo.Undo();
        EXPECT_EQ(world.GetComponent<Components::Terrain>(entity)->*flag, before) << "Undo keeps the clicked flag";
    }

    ECS::World world{nullptr};
    Editor::UndoRedoService undo;
    Editor::EditorChangeNotifications notifications;
    UIElement parent{"div"};
};

} // namespace

TEST_F(TerrainInspectorUndoTest, AWeightSliderDragIsOneUndoStep)
{
    ECS::EntityHandle entity;
    ASSERT_NO_FATAL_FAILURE(entity = InspectArea());
    Slider* weight = FindRowControl<Slider>(parent, "Weight");
    ASSERT_NE(weight, nullptr) << "the terrain area inspector shows no Weight slider";

    for (const float step : {0.5f, kWeightDragged})
    {
        weight->SetValueWithoutNotify(step);
        weight->NotifyValueChanging();
    }
    weight->NotifyValueChanged();

    ASSERT_EQ(StoredWeight(entity), kWeightDragged);
    EXPECT_EQ(undo.GetUndoCount(), 1u) << "a drag of the Weight slider is one undo step";
    undo.Undo();
    EXPECT_EQ(StoredWeight(entity), kWeightBefore) << "Undo keeps the dragged Weight";
}

TEST_F(TerrainInspectorUndoTest, ATypedWeightIsOneUndoStep)
{
    ECS::EntityHandle entity;
    ASSERT_NO_FATAL_FAILURE(entity = InspectArea());
    FloatField* box = FindRowControl<FloatField>(parent, "Weight");
    ASSERT_NE(box, nullptr) << "the terrain area inspector shows no Weight box";

    ASSERT_NO_FATAL_FAILURE(TypeAndCommit(*box, "0.75"));

    ASSERT_EQ(StoredWeight(entity), kWeightDragged);
    EXPECT_EQ(undo.GetUndoCount(), 1u) << "a typed Weight is one undo step";
    undo.Undo();
    EXPECT_EQ(StoredWeight(entity), kWeightBefore) << "Undo keeps the typed Weight";
}

TEST_F(TerrainInspectorUndoTest, TheWeightBoxShowsTheClampedValueAfterTyping)
{
    ECS::EntityHandle entity;
    ASSERT_NO_FATAL_FAILURE(entity = InspectArea());
    FloatField* box = FindRowControl<FloatField>(parent, "Weight");
    ASSERT_NE(box, nullptr) << "the terrain area inspector shows no Weight box";

    ASSERT_NO_FATAL_FAILURE(TypeAndCommit(*box, "2"));

    ASSERT_EQ(StoredWeight(entity), kWeightMax);
    EXPECT_EQ(box->GetValue(), kWeightMax) << "the box shows the stored Weight, not the typed number";
    FloatField shown;
    shown.SetValue(kWeightMax);
    TextInput* boxText = FindFirst<TextInput>(*box);
    TextInput* shownText = FindFirst<TextInput>(shown);
    ASSERT_NE(boxText, nullptr);
    ASSERT_NE(shownText, nullptr);
    EXPECT_EQ(boxText->GetValue(), shownText->GetValue()) << "the box text reads the stored Weight";
}

TEST_F(TerrainInspectorUndoTest, EscapeDuringAWeightDragKeepsTheValue)
{
    ECS::EntityHandle entity;
    ASSERT_NO_FATAL_FAILURE(entity = InspectArea());
    Slider* weight = FindRowControl<Slider>(parent, "Weight");
    ASSERT_NE(weight, nullptr) << "the terrain area inspector shows no Weight slider";
    weight->SetValueWithoutNotify(kWeightDragged);
    weight->NotifyValueChanging();
    ASSERT_EQ(StoredWeight(entity), kWeightDragged) << "the drag previews the Weight";

    ASSERT_TRUE(weight->NotifyCancelled()) << "the Weight slider has no cancel for Escape";

    EXPECT_EQ(StoredWeight(entity), kWeightBefore) << "Escape keeps the Weight from before the drag";
    EXPECT_EQ(undo.GetUndoCount(), 0u) << "a cancelled drag records no undo step";
}

TEST_F(TerrainInspectorUndoTest, ARootFadeDragIsOneUndoStepThatPutsBothEndsBack)
{
    ECS::EntityHandle entity;
    ASSERT_NO_FATAL_FAILURE(entity = InspectGrass());
    Slider* fade = FindRowControl<Slider>(parent, "Root Fade");
    ASSERT_NE(fade, nullptr) << "the grass inspector shows no Root Fade slider";

    for (const float end : {0.4f, kRootFadeDraggedEnd})
    {
        fade->SetRangeValuesWithoutNotify(kRootFadeDraggedStart, end);
        fade->NotifyValueChanging();
    }
    fade->NotifyValueChanged();

    ASSERT_FLOAT_EQ(StoredRootFade(entity).RootFadeStart, kRootFadeDraggedStart);
    ASSERT_FLOAT_EQ(StoredRootFade(entity).RootFadeEnd, kRootFadeDraggedEnd);
    EXPECT_EQ(undo.GetUndoCount(), 1u) << "a drag of the Root Fade slider is one undo step";
    undo.Undo();
    EXPECT_FLOAT_EQ(StoredRootFade(entity).RootFadeStart, kRootFadeBefore.RootFadeStart)
        << "Undo keeps the dragged low end";
    EXPECT_FLOAT_EQ(StoredRootFade(entity).RootFadeEnd, kRootFadeBefore.RootFadeEnd) << "Undo keeps the dragged high end";
}

TEST_F(TerrainInspectorUndoTest, EscapeDuringARootFadeDragKeepsBothEnds)
{
    ECS::EntityHandle entity;
    ASSERT_NO_FATAL_FAILURE(entity = InspectGrass());
    Slider* fade = FindRowControl<Slider>(parent, "Root Fade");
    ASSERT_NE(fade, nullptr) << "the grass inspector shows no Root Fade slider";
    fade->SetRangeValuesWithoutNotify(kRootFadeDraggedStart, kRootFadeDraggedEnd);
    fade->NotifyValueChanging();
    ASSERT_FLOAT_EQ(StoredRootFade(entity).RootFadeEnd, kRootFadeDraggedEnd) << "the drag previews the Root Fade";

    ASSERT_TRUE(fade->NotifyCancelled()) << "the Root Fade slider has no cancel for Escape";

    EXPECT_FLOAT_EQ(StoredRootFade(entity).RootFadeStart, kRootFadeBefore.RootFadeStart);
    EXPECT_FLOAT_EQ(StoredRootFade(entity).RootFadeEnd, kRootFadeBefore.RootFadeEnd)
        << "Escape keeps the Root Fade from before the drag";
    EXPECT_EQ(undo.GetUndoCount(), 0u) << "a cancelled drag records no undo step";
}

TEST_F(TerrainInspectorUndoTest, ACastShadowsClickIsOneUndoStep)
{
    ExpectToggleClickIsOneUndoStep("Cast Shadows", &Components::Terrain::CastShadows);
}

TEST_F(TerrainInspectorUndoTest, AReceiveShadowsClickIsOneUndoStep)
{
    ExpectToggleClickIsOneUndoStep("Receive Shadows", &Components::Terrain::ReceiveShadows);
}

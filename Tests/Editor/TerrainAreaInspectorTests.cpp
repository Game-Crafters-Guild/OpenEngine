// The terrain area inspector: an effect added through the volume's Add Effect starts with the values
// its Add Component preset gives, and the Paint Layer rows read the terrain a new paint area paints.
//
// BOUNDARY: the inspector is built in process under a UIManager root; Add Effect is clicked with
// Button::TriggerClick and its picker driven by key events. Hit-testing and layout are not covered.
#include <gtest/gtest.h>

#include "InspectorRegistry.h"
#include "Inspectors/EditWindows/EntityEditWindows.h"
#include "Inspectors/ComponentPresets.h"
#include "Terrain/TerrainBrush/TerrainBrushTool.h"
#include "Terrain/TerrainModifier/TerrainModifierInspectors.h"

#include "AssetCore/GUID.h"
#include "Components/Terrain/Terrain.h"
#include "Components/Terrain/TerrainModifierEffects.h"
#include "Components/Terrain/TerrainModifierVolume.h"
#include "Core/Application.h"
#include "Core/Engine.h"
#include "ECS/ECSTemplates.h"
#include "ECS/Entity.h"
#include "ECS/World.h"
#include "EditorChangeNotifications.h"
#include "Input/KeyCodes.h"
#include "TerrainECS/TerrainModifierComponents.h"
#include "UI/Controls/Button.h"
#include "UI/Controls/InspectorNotice.h"
#include "UI/Controls/Label.h"
#include "UI/Controls/SearchDialog.h"
#include "UI/UIElement.h"
#include "UI/UIEvents.h"
#include "UI/UIManager.h"
#include "UI/UiDispatcher.h"
#include "UIElementSearch.h"
#include "UndoRedo/UndoRedoService.h"

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

using namespace GameEngine;

namespace
{
constexpr std::uint32_t kBrushChannel = 2;

using EditorTesting::FindFirst;

Button* FindButton(UIElement& element, const std::string& text)
{
    if (auto* button = dynamic_cast<Button*>(&element); button && button->GetText() == text)
        return button;
    for (const auto& child : element.GetChildren())
        if (Button* found = FindButton(*child, text))
            return found;
    return nullptr;
}

std::string AllText(const UIElement& element)
{
    std::string text;
    if (const auto* label = dynamic_cast<const Label*>(&element))
        text = label->GetText();
    for (const auto& child : element.GetChildren())
        text += AllText(*child);
    return text;
}

bool HasNoticeWith(const UIElement& element, const std::string& text)
{
    if (dynamic_cast<const EditorUI::InspectorNotice*>(&element) && AllText(element).find(text) != std::string::npos)
        return true;
    for (const auto& child : element.GetChildren())
        if (HasNoticeWith(*child, text))
            return true;
    return false;
}

void SendKey(UIElement& element, int key)
{
    UIEvent event{};
    event.Id = kEventKeyDown;
    event.Key = key;
    event.Target = &element;
    event.CurrentTarget = &element;
    element.OnEvent(event);
}

// Every effect type is in the picker until the volume carries it, in TerrainEffectTypes order.
int PickerIndexOf(ECS::ComponentTypeId effect)
{
    int index = 0;
    for (const TerrainECS::TerrainEffectTypeInfo& info : TerrainECS::TerrainEffectTypes())
    {
        if (info.TypeId == effect)
            return index;
        ++index;
    }
    return -1;
}

Components::Terrain TerrainWithOneMaterial()
{
    Components::Terrain terrain{};
    terrain.MaterialLibraryGuid.Set(GUID("8a1c2d3e-4f50-4617-8293-a4b5c6d7e8f9"));
    for (std::uint8_t& slot : terrain.LayerRoleSlot)
        slot = 0;
    return terrain;
}

class TerrainAreaInspectorTest : public ::testing::Test
{
  protected:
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

    void SetUp() override
    {
        RegisterTerrainModifierInspectors();
        Editor::SceneTools::TerrainBrushTool::GetSettings().SetPaintLayer(kBrushChannel);
        manager.SetRoot(std::make_unique<UIElement>());
        auto section = std::make_unique<UIElement>("div");
        parent = section.get();
        manager.GetRootElement()->AddChild(std::move(section));
    }

    // Builds the section of `TComponent` on `entity` into `parent`.
    template <typename TComponent>
    void Inspect(ECS::EntityHandle entity)
    {
        parent->RemoveAllChildren();
        InspectorFn* inspector = InspectorRegistry::Get().TryGetComponentInspector<TComponent>();
        ASSERT_NE(inspector, nullptr);
        InspectorContext ctx;
        ctx.Parent = parent;
        ctx.World = &world;
        ctx.Entity = entity;
        ctx.ChangeNotifications = &notifications;
        ctx.Undo = &undo;
        editWindows.Serve(ctx);
        (*inspector)(ctx);
    }

    // The Add Effect picker of `volume`, opened by its button.
    SearchDialog* OpenAddEffect(ECS::EntityHandle volume)
    {
        Inspect<Components::TerrainModifierVolume>(volume);
        Button* addEffect = FindButton(*parent, "Add Effect");
        EXPECT_NE(addEffect, nullptr);
        if (!addEffect)
            return nullptr;
        addEffect->TriggerClick();
        auto* picker = FindFirst<SearchDialog>(*manager.GetRootElement());
        EXPECT_NE(picker, nullptr) << "Add Effect opened no picker";
        manager.GetDispatcher()->Drain(); // The picker's results arrive through the dispatcher.
        return picker;
    }

    void Pick(SearchDialog& picker, ECS::ComponentTypeId effect)
    {
        for (int step = 0; step < PickerIndexOf(effect); ++step)
            SendKey(picker, Input::kKeyCode_Down);
        SendKey(picker, Input::kKeyCode_Enter);
        manager.GetDispatcher()->Drain();
    }

    // A new volume with `effect` added through its Add Effect picker.
    ECS::EntityHandle AddThroughAddEffect(ECS::ComponentTypeId effect)
    {
        const ECS::EntityHandle entity = world.Create(Components::TerrainModifierVolume{}).GetHandle();
        if (SearchDialog* picker = OpenAddEffect(entity))
            Pick(*picker, effect);
        return entity;
    }

    // A new entity with the Add Component preset that carries `effect`.
    ECS::EntityHandle AddThroughPreset(ECS::ComponentTypeId effect)
    {
        const ECS::EntityHandle entity = world.CreateEntity();
        std::vector<uint8_t> firstAdd;
        for (const Editor::TerrainAreaPreset& area : Editor::TerrainAreaPresets())
            if (area.EffectTypeId == effect)
                Editor::ApplyTerrainAreaPreset(world, entity, area, firstAdd);
        return entity;
    }

    ECS::World world{nullptr};
    Editor::EditorChangeNotifications notifications;
    Editor::UndoRedoService undo;
    Editor::EntityEditWindows editWindows;
    UIManager manager{nullptr};
    UIElement* parent = nullptr;
};

} // namespace

TEST_F(TerrainAreaInspectorTest, AddEffectStartsEachEffectWithItsPresetValues)
{
    world.Create(Components::Terrain{});

    const auto paintId = ECS::GetComponentTypeId<Components::TerrainPaintLayerEffect>();
    const auto offsetId = ECS::GetComponentTypeId<Components::TerrainHeightOffsetEffect>();
    const auto grassId = ECS::GetComponentTypeId<Components::TerrainGrassEffect>();
    const ECS::EntityHandle paintArea = AddThroughAddEffect(paintId);
    const ECS::EntityHandle paintPresetArea = AddThroughPreset(paintId);
    const ECS::EntityHandle offsetArea = AddThroughAddEffect(offsetId);
    const ECS::EntityHandle offsetPresetArea = AddThroughPreset(offsetId);
    const ECS::EntityHandle grassArea = AddThroughAddEffect(grassId);
    const ECS::EntityHandle grassPresetArea = AddThroughPreset(grassId);

    const auto* paint = world.GetComponent<Components::TerrainPaintLayerEffect>(paintArea);
    const auto* paintPreset = world.GetComponent<Components::TerrainPaintLayerEffect>(paintPresetArea);
    ASSERT_NE(paint, nullptr) << "Add Effect added no Paint Layer";
    ASSERT_NE(paintPreset, nullptr);
    EXPECT_EQ(paint->Replace, paintPreset->Replace);
    EXPECT_EQ(paint->LayerIndex, paintPreset->LayerIndex);

    const auto* offset = world.GetComponent<Components::TerrainHeightOffsetEffect>(offsetArea);
    const auto* offsetPreset = world.GetComponent<Components::TerrainHeightOffsetEffect>(offsetPresetArea);
    ASSERT_NE(offset, nullptr) << "Add Effect added no Height Offset";
    ASSERT_NE(offsetPreset, nullptr);
    EXPECT_FLOAT_EQ(offset->Offset, offsetPreset->Offset);

    const auto* grass = world.GetComponent<Components::TerrainGrassEffect>(grassArea);
    const auto* grassPreset = world.GetComponent<Components::TerrainGrassEffect>(grassPresetArea);
    ASSERT_NE(grass, nullptr) << "Add Effect added no Grass";
    ASSERT_NE(grassPreset, nullptr);
    EXPECT_FLOAT_EQ(grass->HeightScale, grassPreset->HeightScale);
}

// The picker stays open while another scene opens, and a person picks in it.
TEST_F(TerrainAreaInspectorTest, AnOpenAddEffectPickerLeavesTheVolumeOfAnotherScene)
{
    const ECS::ComponentTypeId grass = ECS::GetComponentTypeId<Components::TerrainGrassEffect>();
    const ECS::EntityHandle volume = world.Create(Components::TerrainModifierVolume{}).GetHandle();
    SearchDialog* picker = OpenAddEffect(volume);
    ASSERT_NE(picker, nullptr);
    world.Clear();
    ASSERT_EQ(world.Create(Components::TerrainModifierVolume{}).GetHandle(), volume)
        << "control: the other scene gives the handle to its own volume";
    Pick(*picker, grass);
    EXPECT_FALSE(world.HasComponent<Components::TerrainGrassEffect>(volume));
    EXPECT_FALSE(undo.CanUndo());

    ASSERT_NE(OpenAddEffect(volume), nullptr);
    world.DestroyEntityImmediate(volume);
    editWindows.Update(/*isInPlay*/ false);
    EXPECT_EQ(FindFirst<SearchDialog>(*manager.GetRootElement()), nullptr) << "the picker stays without its volume";
}

// A redo adds the effect as the first add made it, even when the brush changed after the undo.
TEST_F(TerrainAreaInspectorTest, ARedoOfAddEffectKeepsTheChannelOfTheFirstAdd)
{
    constexpr std::uint32_t kLaterBrushChannel = 1;
    world.Create(Components::Terrain{});
    const ECS::EntityHandle area = AddThroughAddEffect(ECS::GetComponentTypeId<Components::TerrainPaintLayerEffect>());
    const auto* added = world.GetComponent<Components::TerrainPaintLayerEffect>(area);
    ASSERT_NE(added, nullptr) << "Add Effect added no Paint Layer";
    ASSERT_EQ(added->LayerIndex, kBrushChannel);

    ASSERT_TRUE(undo.CanUndo());
    undo.Undo();
    ASSERT_FALSE(world.HasComponent<Components::TerrainPaintLayerEffect>(area));
    Editor::SceneTools::TerrainBrushTool::GetSettings().SetPaintLayer(kLaterBrushChannel);
    undo.Redo();

    const auto* redone = world.GetComponent<Components::TerrainPaintLayerEffect>(area);
    ASSERT_NE(redone, nullptr);
    EXPECT_EQ(redone->LayerIndex, kBrushChannel);
    EXPECT_TRUE(redone->Replace);
}

// A redo stacks the effect above an effect that was added outside the history after the undo.
TEST_F(TerrainAreaInspectorTest, ARedoOfAddEffectStacksAboveAnEffectAddedAfterTheUndo)
{
    const ECS::EntityHandle area = AddThroughAddEffect(ECS::GetComponentTypeId<Components::TerrainPaintLayerEffect>());
    ASSERT_TRUE(world.HasComponent<Components::TerrainPaintLayerEffect>(area));
    undo.Undo();
    const ECS::ComponentTypeId grassId = ECS::GetComponentTypeId<Components::TerrainGrassEffect>();
    constexpr int32 kOutsideStackOrder = 0;
    ASSERT_TRUE(TerrainECS::AddTerrainEffectDefault(world, area, grassId, kOutsideStackOrder));
    undo.Redo();

    const auto* redone = world.GetComponent<Components::TerrainPaintLayerEffect>(area);
    ASSERT_NE(redone, nullptr);
    EXPECT_EQ(redone->StackOrder, kOutsideStackOrder + 1);
}

// A planet first and a flat terrain second: a paint area paints the flat one, so the Paint Layer
// rows judge the flat terrain's channels, not the planet's.
TEST_F(TerrainAreaInspectorTest, ThePaintRowsReadTheFlatTerrainWhenAPlanetComesFirst)
{
    Components::Terrain planet = TerrainWithOneMaterial();
    planet.Domain = Components::TerrainDomain::Spherical;
    world.Create(planet);
    world.Create(Components::Terrain{});
    const ECS::EntityHandle area =
        AddThroughPreset(ECS::GetComponentTypeId<Components::TerrainPaintLayerEffect>());

    Inspect<Components::TerrainPaintLayerEffect>(area);

    ASSERT_NE(AllText(*parent).find("Channel"), std::string::npos) << "the Paint Layer section was not built";
    EXPECT_FALSE(HasNoticeWith(*parent, "use the same material"))
        << "the notice judged the planet's channels";
}

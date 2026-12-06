// A color-grade band's wheel drag that ends as a cancel gives the band its offset from before the
// press back, bit for bit, and adds no undo step, also when the pending edit commits later.

#include "InspectorRegistry.h"
#include "Inspectors/PostProcessEffects/ColorGradeEffectInspector.h"
#include "Panels/ColorPicker.h"

#include "Components/Rendering/PostProcessEffects/ColorGradeEffect.h"
#include "Core/Engine.h"
#include "ECS/ECSTemplates.h"
#include "ECS/World.h"
#include "Scripting/ScriptsConfig.h"
#include "UI/Internal/LayoutAccess.h"
#include "UI/UIElement.h"
#include "UI/UIEvents.h"
#include "UIElementSearch.h"
#include "UndoRedo/UndoRedoService.h"

#include <cstring>

#include <gtest/gtest.h>

using namespace GameEngine;

namespace
{
using Grade = Components::ColorGradeEffect;

constexpr float kWheelSizePx = 100.0f;
constexpr float kWheelCenterPx = kWheelSizePx * 0.5f;
constexpr float kPressOffsetPx = 20.0f;
constexpr float kDragOffsetPx = 30.0f;
// The channel mean is not zero, so the wheel's hue and saturation alone cannot give this offset back.
constexpr float kShadowsOffset[3] = {0.2f, 0.1f, 0.0f};

using EditorTesting::FindFirst;

void SendPointer(UIElement& element, EventId id, float x, float y)
{
    UIEvent event{};
    event.Id = id;
    event.Button = 0;
    event.X = x;
    event.Y = y;
    element.DispatchEvent(event);
}

class ColorGradeWheelCancelTests : public ::testing::Test
{
protected:
    static void SetUpTestSuite()
    {
        EngineCore& engine = EngineCore::GetInstance();
        if (engine.IsInitialized())
            return;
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

    void SetUp() override
    {
        RegisterColorGradeEffectInspector();
        Grade grade{};
        std::memcpy(grade.ShadowsColor, kShadowsOffset, sizeof(kShadowsOffset));
        Entity = World.Create(grade).GetHandle();
        InspectorContext context{};
        context.Parent = &Root;
        context.World = &World;
        context.Entity = Entity;
        context.Undo = &Undo;
        const auto typeId = World.GetEntityArchetype(Entity)->GetSignature().GetComponents()[0];
        InspectorFn* inspector = InspectorRegistry::Get().TryGetComponentInspector(typeId);
        ASSERT_NE(inspector, nullptr);
        (*inspector)(context);
    }

    ECS::World World;
    ECS::EntityHandle Entity{};
    Editor::UndoRedoService Undo;
    UIElement Root;
};

TEST_F(ColorGradeWheelCancelTests, ACancelledWheelDragKeepsTheBandOffsetAndAddsNoUndoStep)
{
    ColorWheelElement* wheel = FindFirst<ColorWheelElement>(Root);
    ASSERT_NE(wheel, nullptr);
    UILayoutAccess::SetLastLayoutRect(*wheel, 0.0f, 0.0f, kWheelSizePx, kWheelSizePx);

    SendPointer(*wheel, kEventMouseDown, kWheelCenterPx + kPressOffsetPx, kWheelCenterPx);
    SendPointer(*wheel, kEventMouseMove, kWheelCenterPx, kWheelCenterPx + kDragOffsetPx);
    ASSERT_NE(std::memcmp(World.GetComponent<Grade>(Entity)->ShadowsColor, kShadowsOffset, sizeof(kShadowsOffset)), 0)
        << "the drag did not preview a new offset";
    SendPointer(*wheel, kEventMouseCancel, kWheelCenterPx, kWheelCenterPx + kDragOffsetPx);
    Undo.CommitPendingEdit();

    const float* offset = World.GetComponent<Grade>(Entity)->ShadowsColor;
    EXPECT_EQ(std::memcmp(offset, kShadowsOffset, sizeof(kShadowsOffset)), 0)
        << "offset after the cancel: " << offset[0] << ", " << offset[1] << ", " << offset[2];
    EXPECT_EQ(Undo.GetUndoCount(), 0u) << "the cancelled drag left an undo step";
}
} // namespace

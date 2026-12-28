#include <gtest/gtest.h>

#include "Components/Name.h"
#include "Components/Rendering/WindVolume.h"
#include "ECS/ECSTemplates.h"
#include "ECS/World.h"
#include "Engine/Rendering/WindFieldPublisher.h"
#include "InspectorRegistry.h"
#include "Inspectors/WindVolumeInspector.h"
#include "UI/Controls/EnumField.h"
#include "UI/Controls/Label.h"
#include "UI/Controls/Toggle.h"
#include "UI/UIElement.h"
#include "UIElementSearch.h"
#include "UndoRedo/UndoRedoService.h"

#include <algorithm>

using namespace GameEngine;

TEST(WindVolumeInspector, GlobalExchangesBoundsForHeightLayersAndUndoRestoresTheRows)
{
    using EditorTesting::FindFirst;
    using EditorTesting::FindLabel;
    ECS::World world;
    const auto entity = world.CreateEntity();
    Components::WindVolume shelter;
    shelter.Shape = Components::WindVolumeShape::Cylinder;
    shelter.BlendDistance = 12.0f;
    world.AddComponentImmediate(entity, shelter);
    Editor::UndoRedoService undo;
    RegisterWindVolumeInspector();
    const auto* inspector = InspectorRegistry::Get().TryGetComponentInspector<Components::WindVolume>();
    ASSERT_NE(inspector, nullptr);
    InspectorContext context{};
    context.World = &world;
    context.Entity = entity;
    context.Undo = &undo;
    bool refresh = false;
    std::vector<std::function<void()>> callbacks;
    context.FrameRefreshCallbacks = &callbacks;
    context.RequestInspectorRefresh = [&]() { refresh = true; };
    const auto build = [&](UIElement& root, bool global)
    {
        callbacks.clear();
        refresh = false;
        context.Parent = &root;
        (*inspector)(context);
        EXPECT_EQ(FindLabel(root, "Shape") == nullptr, global);
        EXPECT_EQ(FindLabel(root, "Blend Distance") == nullptr, global);
        EXPECT_EQ(FindLabel(root, "Height Layers") != nullptr, global);
    };
    const auto expectRefresh = [&]()
    {
        for (const auto& callback : callbacks)
            callback();
        EXPECT_TRUE(refresh);
    };

    UIElement local;
    build(local, false);
    auto* toggle = FindFirst<Toggle>(local);
    ASSERT_NE(toggle, nullptr);
    toggle->SetValue(true);
    expectRefresh();
    const auto* active = world.GetComponent<Components::WindVolume>(entity);
    ASSERT_NE(active, nullptr);
    EXPECT_EQ(active->Shape, shelter.Shape);
    EXPECT_FLOAT_EQ(active->BlendDistance, 12.0f);
    UIElement global;
    build(global, true);
    auto* layers = FindFirst<EnumField<uint32>>(global);
    ASSERT_NE(layers, nullptr);
    layers->GetDropdown()->SetSelectedIndex(2);
    expectRefresh();
    UIElement two;
    build(two, true);
    EXPECT_NE(FindLabel(two, "Layer 2"), nullptr);
    undo.Undo();
    expectRefresh();
    UIElement none;
    build(none, true);
    EXPECT_EQ(FindLabel(none, "Height (m)"), nullptr);
    undo.Undo();
    expectRefresh();
    UIElement restored;
    build(restored, false);
    const auto* wind = world.GetComponent<Components::WindVolume>(entity);
    ASSERT_NE(wind, nullptr);
    EXPECT_EQ(wind->Shape, shelter.Shape);
    EXPECT_FLOAT_EQ(wind->BlendDistance, 12.0f);
}

TEST(WindVolumeInspector, TiedOverridesNameBothVolumesAndRefreshWhenResolved)
{
    ECS::World world;
    Engine::Renderer::WindFieldPublisher publisher;
    const auto west = world.CreateEntity();
    const auto east = world.CreateEntity();
    world.AddComponentImmediate(west, Components::MakeName("West Bay"));
    world.AddComponentImmediate(east, Components::MakeName("East Bay"));
    Components::WindVolume wind;
    wind.IsGlobal = true;
    world.AddComponentImmediate(west, wind);
    world.AddComponentImmediate(east, wind);
    publisher.Update(world, {}, 0.0);
    RegisterWindVolumeInspector();
    const auto* inspector = InspectorRegistry::Get().TryGetComponentInspector<Components::WindVolume>();
    ASSERT_NE(inspector, nullptr);
    InspectorContext context{};
    context.World = &world;
    context.Entity = west;
    bool refresh = false;
    std::vector<std::function<void()>> callbacks;
    context.FrameRefreshCallbacks = &callbacks;
    context.RequestInspectorRefresh = [&]() { refresh = true; };
    const auto showsTie = [&]()
    {
        UIElement root;
        context.Parent = &root;
        (*inspector)(context);
        std::vector<std::string> texts;
        EditorTesting::CollectLabelTexts(root, texts);
        return std::ranges::any_of(texts, [](const std::string& text)
        {
            return text.find("East Bay") != std::string::npos && text.find("West Bay") != std::string::npos;
        });
    };
    EXPECT_TRUE(showsTie());
    publisher.Update(world, {}, 0.0);
    for (const auto& callback : callbacks)
        callback();
    EXPECT_FALSE(refresh);
    world.GetComponentForWrite<Components::WindVolume>(east)->Priority = 1;
    publisher.Update(world, {}, 0.0);
    for (const auto& callback : callbacks)
        callback();
    EXPECT_TRUE(refresh);
    callbacks.clear();
    EXPECT_FALSE(showsTie());
}

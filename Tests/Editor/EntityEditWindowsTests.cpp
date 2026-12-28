// EntityEditWindows: a window that a row opened outlives the rows of the Inspector, but not the entity that it writes
// into. The presenter that opens a color window is stood in for by OpenWindow.

#include <gtest/gtest.h>

#include "ECS/ECSTemplates.h"
#include "ECS/World.h"
#include "InspectorRegistry.h"
#include "Inspectors/EditWindows/EntityEditWindows.h"

#include <cstdint>
#include <memory>
#include <utility>

using namespace GameEngine;
using GameEngine::Editor::EntityEditWindows;

namespace
{
// An open color window: what it writes, and how often it closed.
struct ColorWindow
{
    ColorPickerCallbacks Callbacks;
    int Writes = 0;
    int Closes = 0;

    void Click() { Callbacks.onValueChanging(0xFF00FF00u, 1.0f); }
};

// The rows of `entity`, as the Inspector builds them. A window that they open goes to `opened`.
InspectorContext BuildRows(EntityEditWindows& windows, ECS::World& world, ECS::EntityHandle entity,
                           std::unique_ptr<ColorWindow>& opened)
{
    InspectorContext rows{};
    rows.World = &world;
    rows.Entity = entity;
    rows.OpenColorPickerWindow = [&opened](std::uint32_t, float, ColorPickerCallbacks callbacks)
    {
        Editor::EditWindowScope* scope = callbacks.scope;
        if (callbacks.editsAsset)
        {
            EXPECT_EQ(scope, nullptr);
            opened->Callbacks = std::move(callbacks);
            return;
        }
        ASSERT_NE(scope, nullptr);
        opened->Callbacks = scope->Bind(std::move(callbacks));
        scope->AddCloseAction([open = opened.get()] { ++open->Closes; });
    };
    windows.Serve(rows);
    return rows;
}

void PressSwatch(const InspectorContext& rows, std::unique_ptr<ColorWindow>& opened, bool editsAsset = false)
{
    opened = std::make_unique<ColorWindow>();
    ColorPickerCallbacks callbacks;
    callbacks.onValueChanging = [open = opened.get()](std::uint32_t, float) { ++open->Writes; };
    callbacks.editsAsset = editsAsset;
    rows.OpenColorPickerWindow(0xFFFFFFFFu, 1.0f, std::move(callbacks));
}

std::unique_ptr<ColorWindow> OpenWindow(EntityEditWindows& windows, ECS::World& world, ECS::EntityHandle entity)
{
    std::unique_ptr<ColorWindow> opened;
    PressSwatch(BuildRows(windows, world, entity, opened), opened);
    return opened;
}
} // namespace

TEST(EntityEditWindows, AWindowWritesNothingAfterAnotherSceneCameAndCloses)
{
    ECS::World world;
    const ECS::EntityHandle light = world.CreateEntity();
    std::unique_ptr<ColorWindow> window;
    EntityEditWindows windows;
    window = OpenWindow(windows, world, light);
    window->Click();
    ASSERT_EQ(window->Writes, 1);

    world.Clear();
    ASSERT_EQ(world.CreateEntity(), light) << "control: the other scene gives the handle to another entity";
    window->Click();
    EXPECT_EQ(window->Writes, 1) << "the window wrote into an entity of the other scene";
    windows.Update(/*isInPlay*/ false);
    windows.Update(/*isInPlay*/ false);
    EXPECT_EQ(window->Closes, 1);
}

TEST(EntityEditWindows, ADeletedEntityClosesItsOwnWindowsOnly)
{
    ECS::World world;
    const ECS::EntityHandle light = world.CreateEntity();
    const ECS::EntityHandle other = world.CreateEntity();
    std::unique_ptr<ColorWindow> first;
    std::unique_ptr<ColorWindow> second;
    std::unique_ptr<ColorWindow> ofOther;
    EntityEditWindows windows;
    first = OpenWindow(windows, world, light);
    second = OpenWindow(windows, world, light);
    ofOther = OpenWindow(windows, world, other);
    windows.Update(/*isInPlay*/ false);
    ASSERT_EQ(first->Closes + second->Closes + ofOther->Closes, 0);

    world.DestroyEntityImmediate(light);
    windows.Update(/*isInPlay*/ false);
    EXPECT_EQ(first->Closes, 1);
    EXPECT_EQ(second->Closes, 1);
    EXPECT_EQ(ofOther->Closes, 0);
    ofOther->Click();
    EXPECT_EQ(ofOther->Writes, 1);
}

// A locked Inspector keeps its rows over a change of the scene.
TEST(EntityEditWindows, RowsOfAnEarlierSceneOpenNoWindow)
{
    ECS::World world;
    const ECS::EntityHandle light = world.CreateEntity();
    std::unique_ptr<ColorWindow> window;
    EntityEditWindows windows;
    const InspectorContext rows = BuildRows(windows, world, light, window);
    ASSERT_NE(rows.EditWindows(), nullptr);
    ASSERT_EQ(rows.GetWorld(), &world);

    world.Clear();
    ASSERT_EQ(world.CreateEntity(), light) << "control: the other scene gives the handle to another entity";
    PressSwatch(rows, window);
    EXPECT_FALSE(window->Callbacks.onValueChanging) << "the rows opened a window for an entity of the other scene";
    EXPECT_EQ(rows.EditWindows(), nullptr);
    EXPECT_EQ(rows.GetWorld(), nullptr);
}

// The rows of a renderer show the colors of its material, which is a file.
TEST(EntityEditWindows, AWindowOfAnAssetStaysWhenTheEntityGoes)
{
    ECS::World world;
    const ECS::EntityHandle renderer = world.CreateEntity();
    std::unique_ptr<ColorWindow> window;
    EntityEditWindows windows;
    PressSwatch(BuildRows(windows, world, renderer, window), window, /*editsAsset*/ true);
    world.DestroyEntityImmediate(renderer);
    windows.Update(/*isInPlay*/ false);
    windows.Update(/*isInPlay*/ true);
    window->Click();
    EXPECT_EQ(window->Closes, 0);
    EXPECT_EQ(window->Writes, 1);
}

// Play and Stop keep the entities of the scene.
TEST(EntityEditWindows, PlayAndStopCloseEachWindowAndTheNextOneWorks)
{
    ECS::World world;
    const ECS::EntityHandle light = world.CreateEntity();
    std::unique_ptr<ColorWindow> window;
    EntityEditWindows windows;
    for (const bool isInPlay : {true, false})
    {
        SCOPED_TRACE(isInPlay ? "Play" : "Stop");
        window = OpenWindow(windows, world, light);
        windows.Update(!isInPlay);
        window->Click();
        EXPECT_EQ(window->Closes, 0);
        EXPECT_EQ(window->Writes, 1);
        windows.Update(isInPlay);
        window->Click();
        EXPECT_EQ(window->Closes, 1);
        EXPECT_EQ(window->Writes, 1);
    }
}

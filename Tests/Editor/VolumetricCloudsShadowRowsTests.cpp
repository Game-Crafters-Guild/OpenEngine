// The clouds' shadow rows (Inspectors/VolumetricCloudsShadowRows): Shadow Strength and Shadow Distance follow the
// Cast Shadows toggle through a rebuild that the toggle asks for, and the warning under the toggle follows the
// primary directional light with no rebuild.

#include "Inspectors/VolumetricCloudsShadowRows.h"

#include "Components/Rendering/Light.h"
#include "Components/Rendering/PostProcessEffects/VolumetricClouds.h"
#include "ECS/ECSTemplates.h"
#include "ECS/World.h"
#include "EditorChangeNotifications.h"
#include "Engine/Rendering/RenderServices.h"
#include "InspectorLayoutFixture.h"
#include "InspectorRegistry.h"
#include "Memory/AllocationCountScope.h"
#include "Inspectors/InspectorUIHelpers.h"
#include "UI/Controls/InspectorNotice.h"
#include "UI/Controls/Label.h"
#include "UI/Controls/Toggle.h"
#include "UI/UIElement.h"
#include "UIElementSearch.h"
#include "UndoRedo/UndoRedoService.h"

#include <gtest/gtest.h>

#include <cstdint>
#include <functional>
#include <memory>
#include <span>
#include <string>
#include <vector>

using namespace GameEngine;

namespace
{

using EditorTesting::FindFirst;
using EditorTesting::FindLabel;
using Engine::Renderer::ExtractedLight;
using InspectorLayoutTesting::FindByClass;

ExtractedLight Directional(bool castsShadows)
{
    ExtractedLight light{};
    light.type = Components::LightType::Directional;
    light.castsShadows = castsShadows ? 1u : 0u;
    return light;
}

// Clouds on an entity with the shadow rows built for them, and the world's lights as the rows read them.
struct ShadowRows
{
    ECS::World World;
    Editor::EditorChangeNotifications Notifications;
    Editor::UndoRedoService Undo;
    UIElement Root;
    UIElement* Section = nullptr;
    ECS::EntityHandle Entity{};
    std::vector<ExtractedLight> Lights{Directional(true)};
    std::vector<std::function<void()>> Refresh;
    int Rebuilds = 0;
    Editor::EditorChangeNotifications::SubscriptionToken RebuildSubscription{};

    explicit ShadowRows(bool castShadows)
    {
        Entity = World.CreateEntity();
        Components::VolumetricClouds clouds{};
        clouds.CastShadows = castShadows;
        World.AddComponentImmediate(Entity, clouds);
        RebuildSubscription = Notifications.SubscribeComponentChanged(
            [this](const Editor::EditorChangeNotifications::ComponentChangedEvent& event)
            {
                if (event.kind == Editor::EditorChangeNotifications::ChangeKind::InspectorRebuild)
                    ++Rebuilds;
            });
        Build();
    }

    ~ShadowRows() { Notifications.Unsubscribe(RebuildSubscription); }

    // Builds the rows again, as the inspector panel does for a rebuild.
    void Build()
    {
        Refresh.clear();
        if (Section)
            Root.RemoveChild(Section);
        auto section = std::make_unique<UIElement>();
        Section = section.get();
        Root.AddChild(std::move(section));
        InspectorContext ctx{};
        ctx.Parent = Section;
        ctx.World = &World;
        ctx.Entity = Entity;
        ctx.ChangeNotifications = &Notifications;
        ctx.Undo = &Undo;
        ctx.SimulationRefreshCallbacks = &Refresh;
        AddCloudShadowRows(ctx, [this] { return std::span<const ExtractedLight>(Lights); });
    }

    // The panel's throttled refresh of the shown section.
    void RunRefresh()
    {
        for (const auto& callback : Refresh)
            callback();
    }

    bool RowIsActive(const char* label)
    {
        Label* found = FindLabel(*Section, label);
        const UIElement* row = found ? InspectorUI::RowOfControl(found) : nullptr;
        EXPECT_NE(row, nullptr) << label;
        return row && row->IsEnabled();
    }

    // The warning's text; empty while the notice is hidden.
    std::string Warning()
    {
        auto* notice = FindFirst<EditorUI::InspectorNotice>(*Section);
        if (!notice || notice->HasClass("hidden"))
            return {};
        const auto* text = dynamic_cast<const Label*>(FindByClass(notice, "inspector-notice-text"));
        return text ? text->GetText() : std::string{};
    }

    bool CastShadows() { return World.GetComponent<Components::VolumetricClouds>(Entity)->CastShadows; }
};

} // namespace

// The toggle sets the component and asks for a rebuild, and the rebuilt rows are active exactly while it is on.
TEST(VolumetricCloudsShadowRows, StrengthAndDistanceFollowCastShadows)
{
    ShadowRows rows(false);
    EXPECT_FALSE(rows.RowIsActive("Shadow Strength"));
    EXPECT_FALSE(rows.RowIsActive("Shadow Distance (m)"));

    Toggle* toggle = FindFirst<Toggle>(*rows.Section);
    ASSERT_NE(toggle, nullptr);
    toggle->SetValue(true);
    EXPECT_TRUE(rows.CastShadows());
    ASSERT_EQ(rows.Rebuilds, 1) << "a change of Cast Shadows asks for the rows to be rebuilt";
    rows.Build();
    EXPECT_TRUE(rows.RowIsActive("Shadow Strength"));
    EXPECT_TRUE(rows.RowIsActive("Shadow Distance (m)"));

    toggle = FindFirst<Toggle>(*rows.Section);
    ASSERT_NE(toggle, nullptr);
    toggle->SetValue(false);
    EXPECT_FALSE(rows.CastShadows());
    ASSERT_EQ(rows.Rebuilds, 2);
    rows.Build();
    EXPECT_FALSE(rows.RowIsActive("Shadow Strength"));
    EXPECT_FALSE(rows.RowIsActive("Shadow Distance (m)"));
}

// The warning shows while the sun casts no shadows and goes as the sun casts them again, on the refresh alone.
TEST(VolumetricCloudsShadowRows, TheWarningFollowsTheSunWithNoRebuild)
{
    ShadowRows rows(true);
    EXPECT_EQ(rows.Warning(), "") << "the sun casts shadows";

    rows.Lights[0].castsShadows = 0u;
    rows.RunRefresh();
    EXPECT_EQ(rows.Warning(),
              "The main Directional Light casts no shadows, so the clouds cast none. Turn on Casts Shadows on it.");

    // A refresh that finds the warning as it stands asks the heap for nothing.
    std::uint64_t requests = 0;
    {
        Memory::AllocationCountScope scope(Memory::CountWindow::ThisThread);
        for (int refresh = 0; refresh < 10; ++refresh)
            rows.RunRefresh();
        requests = scope.Count();
    }
    EXPECT_EQ(requests, 0u) << "ten refreshes while the warning shows";

    rows.Lights[0].castsShadows = 1u;
    rows.RunRefresh();
    EXPECT_EQ(rows.Warning(), "");
    EXPECT_EQ(rows.Rebuilds, 0);
}

// Clouds that are not asked to cast shadows warn of nothing, whatever the sun does.
TEST(VolumetricCloudsShadowRows, CloudsThatCastNoShadowsWarnOfNothing)
{
    ShadowRows rows(false);
    rows.Lights[0].castsShadows = 0u;
    rows.RunRefresh();
    EXPECT_EQ(rows.Warning(), "");
}

// The clouds' shadow follows the primary directional light alone: a second one that casts shadows changes nothing.
TEST(VolumetricCloudsShadowRows, AnotherLightThatCastsShadowsDoesNotStandInForTheSun)
{
    const std::vector<ExtractedLight> sunWithoutShadows{Directional(false), Directional(true)};
    EXPECT_EQ(DescribeCloudShadowSun(sunWithoutShadows),
              "The main Directional Light casts no shadows, so the clouds cast none. Turn on Casts Shadows on it.");

    ExtractedLight point{};
    point.type = Components::LightType::Point;
    point.castsShadows = 1u;
    const std::vector<ExtractedLight> pointThenSun{point, Directional(true)};
    EXPECT_EQ(DescribeCloudShadowSun(pointThenSun), "") << "the primary directional is the first directional";

    const std::vector<ExtractedLight> noSun{point};
    EXPECT_EQ(DescribeCloudShadowSun(noSun), "The world has no Directional Light that is on, so the clouds cast no "
                                             "shadows. Add a Directional Light or turn one on.");

    ExtractedLight off = Directional(true);
    off.castsLight = 0u;
    const std::vector<ExtractedLight> sunOff{off};
    EXPECT_EQ(DescribeCloudShadowSun(sunOff), "The main Directional Light casts no light because its imported model "
                                              "turns its light off, so the clouds cast no shadows.");
}

// The Sun Light card says which sun the sky uses, and the clock rows turn off while the sky follows a
// light. Both are read from the inspector's tree after a refresh.

#include <gtest/gtest.h>

#include "Components/Name.h"
#include "Components/Rendering/Light.h"
#include "Components/Rendering/SkyEnvironment.h"
#include "ECS/ECSTemplates.h"
#include "ECS/World.h"
#include "InspectorRegistry.h"
#include "Sky/SkySun/SkySunLightCard.h"
#include "UI/Controls/CollapsibleInfoCard.h"
#include "UI/UIElement.h"

#include <functional>
#include <memory>
#include <string>
#include <vector>

using namespace GameEngine;

namespace
{
constexpr const char* kClockLabelTooltip = "Hour of day.";

ECS::EntityHandle AddLight(ECS::World& world, const char* name, Components::LightType type, float lux)
{
    const ECS::EntityHandle light = world.CreateEntity();
    Components::Light component{};
    component.Type = type;
    component.Intensity = lux;
    component.IntensityUnit = Components::LightUnit::Lux;
    world.AddComponentImmediate(light, component);
    world.AddComponentImmediate(light, Components::MakeName(name));
    return light;
}

EditorUI::CollapsibleInfoCard* FindCard(UIElement& node)
{
    for (const auto& child : node.GetChildren())
    {
        if (auto* card = dynamic_cast<EditorUI::CollapsibleInfoCard*>(child.get()))
            return card;
        if (EditorUI::CollapsibleInfoCard* found = FindCard(*child))
            return found;
    }
    return nullptr;
}

// A sky inspector's Sun Light card over `world` with one clock row (a row holding a label), refreshed by
// Text as the inspector refreshes them.
struct SunLightCard
{
    ECS::World& World;
    ECS::EntityHandle Sky;
    std::vector<std::function<void()>> Refreshes;
    std::unique_ptr<UIElement> Root = std::make_unique<UIElement>();
    EditorUI::CollapsibleInfoCard* Card = nullptr;
    UIElement* ClockRow = nullptr;
    UIElement* ClockLabel = nullptr;

    SunLightCard(ECS::World& world, ECS::EntityHandle sky)
        : World(world), Sky(sky)
    {
        InspectorContext context{};
        context.World = &World;
        context.Entity = Sky;
        context.GetWorld = [this] { return &World; };
        context.SimulationRefreshCallbacks = &Refreshes;
        auto clockRows = std::make_shared<SkyClockRows>();
        AddSkySunLightCard(Root.get(), context, clockRows);
        Card = FindCard(*Root);

        auto row = std::make_unique<UIElement>();
        row->AddClass("inspector-row");
        auto label = std::make_unique<UIElement>();
        label->AddClass("inspector-label");
        label->SetTooltip(kClockLabelTooltip);
        ClockLabel = label.get();
        row->AddChild(std::move(label));
        ClockRow = row.get();
        Root->AddChild(std::move(row));
        AddSkyClockRow(*clockRows, ClockRow);
    }

    std::string Text()
    {
        for (const auto& refresh : Refreshes)
            refresh();
        return Card ? Card->GetFullText() : std::string("(no card)");
    }
};
} // namespace

TEST(SkySunLightCard, ItSaysWhichSunTheSkyUsesAndWhatMovesIt)
{
    ECS::World world;
    const ECS::EntityHandle skyEntity = world.CreateEntity();
    world.AddComponentImmediate(skyEntity, Components::SkyEnvironment{});
    SunLightCard card(world, skyEntity);
    ASSERT_NE(card.Card, nullptr);

    EXPECT_EQ(card.Text(), "No directional light lights the scene, so the sky shows its own sun from Time of Day and no "
                           "sunlight reaches the ground. Add a directional light, or turn on Casts Light on one.");

    const ECS::EntityHandle sun = AddLight(world, "Sun", Components::LightType::Directional, 100000.0f);
    EXPECT_EQ(card.Text(), "The sky follows \"Sun\", the scene's directional light. Time of Day does not move it. To "
                           "move it with Time of Day, set Sun Light to this light and keep Sky drives sun light on.");

    AddLight(world, "Fill", Components::LightType::Directional, 2000.0f);
    EXPECT_EQ(card.Text(), "The sky follows \"Sun\", the brightest of 2 directional lights. Time of Day does not move "
                           "it. To move it with Time of Day, or to choose another light, set Sun Light to that light "
                           "and keep Sky drives sun light on.");

    Components::SkyEnvironment followsTheLink{};
    followsTheLink.SunLight = sun;
    followsTheLink.TimeOfDayDrivesSunLight = false;
    world.AddComponentImmediate(skyEntity, followsTheLink);
    EXPECT_EQ(card.Text(), "The sky follows \"Sun\", the linked light, because Sky drives sun light is off. Time of "
                           "Day does not move it. To move it with Time of Day, turn on Sky drives sun light.");

    Components::SkyEnvironment driven{};
    driven.SunLight = sun;
    world.AddComponentImmediate(skyEntity, driven);
    card.Text();
    EXPECT_TRUE(card.Card->HasClass("hidden")) << "a driven link needs no card (UIUtil::SetShown)";
}

// With Auto Sun/Moon off the sky's own sun is the one set by hand, not one from Time of Day.
TEST(SkySunLightCard, ASunSetByHandIsNamedAsSuch)
{
    ECS::World world;
    const ECS::EntityHandle skyEntity = world.CreateEntity();
    Components::SkyEnvironment byHand{};
    byHand.AutoSunMoon = false;
    world.AddComponentImmediate(skyEntity, byHand);
    SunLightCard card(world, skyEntity);
    ASSERT_NE(card.Card, nullptr);
    EXPECT_EQ(card.Text(), "No directional light lights the scene, so the sky shows the sun set by hand in Sun Dir and "
                           "no sunlight reaches the ground. Add a directional light, or turn on Casts Light on one.");
}

// The Sun Light field takes any light. A linked light that is not directional is passed over, and the card
// says so beside the field that shows it.
TEST(SkySunLightCard, ALinkedLightThatIsNotDirectionalIsNamed)
{
    ECS::World world;
    const ECS::EntityHandle skyEntity = world.CreateEntity();
    Components::SkyEnvironment sky{};
    sky.SunLight = AddLight(world, "Lamp", Components::LightType::Point, 800.0f);
    world.AddComponentImmediate(skyEntity, sky);
    SunLightCard card(world, skyEntity);
    ASSERT_NE(card.Card, nullptr);
    EXPECT_EQ(card.Text(), "\"Lamp\" is not a directional light, so the sky shows its own sun from Time of Day. Set Sun "
                           "Light to a directional light.");

    AddLight(world, "Sun", Components::LightType::Directional, 100000.0f);
    EXPECT_EQ(card.Text(), "\"Lamp\" is not a directional light, so the sky follows \"Sun\", the brightest directional "
                           "light. Time of Day does not move it. To move it with Time of Day, set Sun Light to a "
                           "directional light and keep Sky drives sun light on.");
}

// While the sky follows a light the clock rows read as turned off and their labels say why; when it stops,
// they turn back on with the tooltips they were built with.
TEST(SkySunLightCard, TheClockRowsTurnOffWhileTheSkyFollowsALight)
{
    ECS::World world;
    const ECS::EntityHandle skyEntity = world.CreateEntity();
    world.AddComponentImmediate(skyEntity, Components::SkyEnvironment{});
    SunLightCard card(world, skyEntity);
    card.Text();
    EXPECT_TRUE(card.ClockRow->IsEnabled()) << "the sky places its own sun: the clock moves it";
    EXPECT_EQ(card.ClockLabel->GetTooltip(), kClockLabelTooltip);

    const ECS::EntityHandle sun = AddLight(world, "Sun", Components::LightType::Directional, 100000.0f);
    card.Text();
    EXPECT_FALSE(card.ClockRow->IsEnabled()) << "the sky follows a light: the clock does not move it";
    EXPECT_NE(card.ClockLabel->GetTooltip().find("does not move the sun"), std::string::npos)
        << card.ClockLabel->GetTooltip();

    world.GetComponentForWrite<Components::Light>(sun)->CastsLight = false;
    card.Text();
    EXPECT_TRUE(card.ClockRow->IsEnabled()) << "no light to follow: the clock moves the sun again";
    EXPECT_EQ(card.ClockLabel->GetTooltip(), kClockLabelTooltip);
}

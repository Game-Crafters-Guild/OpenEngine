// The terrain inspectors' dropdown callbacks: a value that is not a number changes nothing. The
// Domain row of the terrain and the Render Mode row of the grass are the two rows that pick
// between two choices, so a refused value must not fall through to the first choice.
//
// BOUNDARY: the inspector is built in process over a live World and the value goes through
// Field::NotifyValueChanged, as in TerrainPlanetRowsTests. The option values themselves are
// code-made numbers; the menu and its routing are not run here.

#include <gtest/gtest.h>

#include "InspectorRegistry.h"
#include "Terrain/TerrainInspector.h"

#include "Components/Terrain/Terrain.h"
#include "Components/Terrain/TerrainGrass.h"
#include "Core/Application.h"
#include "Core/Engine.h"
#include "ECS/ECSTemplates.h"
#include "ECS/Entity.h"
#include "ECS/World.h"
#include "UI/Controls/Dropdown.h"
#include "UI/Controls/Label.h"
#include "UI/UIElement.h"
#include "UIElementSearch.h"

#include <string>

using namespace GameEngine;

namespace
{

using EditorTesting::FindFirst;

// The dropdown on the inspector row whose label reads `text`.
Dropdown* FindRowDropdown(UIElement& element, const std::string& text)
{
    if (auto* label = dynamic_cast<Label*>(&element); label && label->GetText() == text)
    {
        UIElement* row = label->GetParent() ? label->GetParent()->GetParent() : nullptr;
        return row ? FindFirst<Dropdown>(*row) : nullptr;
    }
    for (const auto& child : element.GetChildren())
        if (Dropdown* found = FindRowDropdown(*child, text))
            return found;
    return nullptr;
}

class TerrainInspectorDropdownValueTest : public ::testing::Test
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

    template<typename T>
    void Build(const T& component)
    {
        RegisterTerrainInspector();
        entity = world.Create(component).GetHandle();
        InspectorFn* inspector = InspectorRegistry::Get().TryGetComponentInspector<T>();
        ASSERT_NE(inspector, nullptr);
        InspectorContext context;
        context.Parent = &parent;
        context.World = &world;
        context.Entity = entity;
        (*inspector)(context);
    }

    // Sends `value` to the row's callback as a menu choice would. False when there is no such row.
    bool Choose(const std::string& row, const std::string& value)
    {
        Dropdown* dropdown = FindRowDropdown(parent, row);
        if (!dropdown)
            return false;
        dropdown->SetValue(value);
        dropdown->NotifyValueChanged();
        return true;
    }

    ECS::World world{nullptr};
    ECS::EntityHandle entity{};
    UIElement parent{"div"};
};

TEST_F(TerrainInspectorDropdownValueTest, ADomainThatIsNotANumberKeepsThePlanet)
{
    Components::Terrain terrain{};
    terrain.Domain = Components::TerrainDomain::Spherical;
    Build(terrain);
    ASSERT_TRUE(Choose("Domain", "not a number")) << "the terrain inspector shows no Domain row";
    EXPECT_EQ(world.GetComponent<Components::Terrain>(entity)->Domain, Components::TerrainDomain::Spherical);
}

TEST_F(TerrainInspectorDropdownValueTest, AGrassRenderModeThatIsNotANumberKeepsBlend)
{
    Components::TerrainGrass grass{};
    grass.RenderMode = Components::TerrainGrassRenderMode::Blend;
    Build(grass);
    ASSERT_TRUE(Choose("Render Mode", "not a number")) << "the grass inspector shows no Render Mode row";
    EXPECT_EQ(world.GetComponent<Components::TerrainGrass>(entity)->RenderMode,
              Components::TerrainGrassRenderMode::Blend);
}

} // namespace

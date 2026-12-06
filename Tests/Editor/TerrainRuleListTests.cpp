// The ground rules block as a list: a moved rule changes the stored order as one undo step and
// keeps its open state, an added rule opens, and a condition's Measures list follows the inspected
// terrain's own kind.
//
// BOUNDARY: the block is built in process over a live World. A move is driven through MoveRule,
// the function the list's drop and the rule menu call; no pointer drag runs. An add is driven
// through ApplyTerrainRuleAddChoice. The Measures list is read through the Dropdown's selection.
#include <gtest/gtest.h>

#include "InspectorRegistry.h"
#include "Inspectors/InspectorComponent/InspectorComponentSection.h"
#include "Terrain/TerrainModifier/TerrainModifierInspectors.h"
#include "Terrain/TerrainRule/TerrainRuleAddPicker.h"
#include "Terrain/TerrainRule/TerrainRuleEdit.h"
#include "Terrain/TerrainRule/TerrainRuleRows.h"

#include "Components/Terrain/Terrain.h"
#include "Components/Terrain/TerrainModifierEffects.h"
#include "Components/Terrain/TerrainModifierVolume.h"
#include "Components/Terrain/TerrainPlanetRelief.h"
#include "Core/Application.h"
#include "Core/Engine.h"
#include "ECS/ECSTemplates.h"
#include "ECS/Entity.h"
#include "ECS/World.h"
#include "EditorChangeNotifications.h"
#include "TerrainECS/TerrainDefaultSurfaceRules.h"
#include "UI/Controls/Dropdown.h"
#include "UI/Controls/Foldout.h"
#include "UI/Controls/Label.h"
#include "UI/Controls/ReorderableSectionList.h"
#include "UI/UIElement.h"
#include "UIElementSearch.h"
#include "UndoRedo/UndoRedoService.h"

#include <algorithm>
#include <cstring>
#include <string>
#include <vector>

using namespace GameEngine;

namespace
{

using Components::TerrainDomain;
using Components::TerrainSurfaceRulesEffect;

bool SameBytes(const TerrainSurfaceRulesEffect& a, const TerrainSurfaceRulesEffect& b)
{
    return std::memcmp(&a, &b, sizeof(TerrainSurfaceRulesEffect)) == 0;
}

bool SameRule(const Components::TerrainSurfaceRule& a, const Components::TerrainSurfaceRule& b)
{
    return std::memcmp(&a, &b, sizeof(Components::TerrainSurfaceRule)) == 0;
}

using EditorTesting::FindFirst;

// The dropdown of the first inspector row whose label reads `text`.
Dropdown* FindRowDropdown(UIElement& element, const std::string& text)
{
    if (auto* label = dynamic_cast<Label*>(&element); label && label->GetText() == text)
    {
        UIElement* row = label->GetParent() ? label->GetParent()->GetParent() : nullptr;
        if (!row)
            return nullptr;
        for (const auto& cell : row->GetChildren())
            for (const auto& child : cell->GetChildren())
                if (auto* dropdown = dynamic_cast<Dropdown*>(child.get()))
                    return dropdown;
        return nullptr;
    }
    for (const auto& child : element.GetChildren())
        if (Dropdown* found = FindRowDropdown(*child, text))
            return found;
    return nullptr;
}

std::vector<std::string> OptionLabels(Dropdown& dropdown)
{
    std::vector<std::string> labels;
    for (int i = 0;; ++i)
    {
        dropdown.SetSelectedIndexWithoutNotify(i);
        if (dropdown.GetSelectedIndex() != i)
            return labels;
        labels.push_back(dropdown.GetSelectedLabel());
    }
}

// One rule with one Height condition: a measure both terrain kinds list.
TerrainSurfaceRulesEffect OneHeightRule()
{
    TerrainSurfaceRulesEffect effect{};
    effect.RuleCount = 1;
    effect.Rules[0].ConditionCount = 1;
    effect.Rules[0].Conditions[0] = TerrainECS::HeightBandMeters(0.0f, 100.0f, 10.0f);
    return effect;
}

class TerrainRuleListTest : public ::testing::Test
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

    InspectorContext ContextFor(ECS::EntityHandle entity)
    {
        InspectorContext ctx;
        ctx.Parent = &parent;
        ctx.World = &world;
        ctx.Entity = entity;
        ctx.ChangeNotifications = &notifications;
        ctx.Undo = &undo;
        ctx.RequestInspectorRefresh = [] {};
        return ctx;
    }

    // The Measures options of the rules block on `entity`, built by its registered inspector.
    std::vector<std::string> MeasuresOf(ECS::EntityHandle entity)
    {
        RegisterTerrainModifierInspectors();
        parent.RemoveAllChildren();
        InspectorFn* inspector = InspectorRegistry::Get().TryGetComponentInspector<TerrainSurfaceRulesEffect>();
        if (!inspector)
            return {};
        (*inspector)(ContextFor(entity));
        Dropdown* measures = FindRowDropdown(parent, "Measures");
        return measures ? OptionLabels(*measures) : std::vector<std::string>{};
    }

    const TerrainSurfaceRulesEffect& Rules(ECS::EntityHandle entity)
    {
        return *world.GetComponent<TerrainSurfaceRulesEffect>(entity);
    }

    // The rule rows of the block on `entity`, top to bottom, built again as an Inspector refresh does.
    std::vector<Foldout*> RebuildRuleRows(ECS::EntityHandle entity)
    {
        parent.RemoveAllChildren();
        AddTerrainSurfaceRuleRows(ContextFor(entity), Rules(entity), ECS::EntityHandle{}, nullptr);
        std::vector<Foldout*> rows;
        if (auto* list = FindFirst<EditorUI::ReorderableSectionList>(parent))
            for (const auto& child : list->GetChildren())
                if (auto* row = dynamic_cast<Foldout*>(child.get()))
                    rows.push_back(row);
        return rows;
    }

    // Which rule rows of the block on `entity` are open, top to bottom.
    std::vector<bool> OpenRules(ECS::EntityHandle entity)
    {
        std::vector<bool> open;
        for (const Foldout* row : RebuildRuleRows(entity))
            open.push_back(row->IsExpanded());
        return open;
    }

    // Opens the rule rows of `entity` that `open` marks and closes the others, as clicks on the rows do.
    void SetOpenRules(ECS::EntityHandle entity, const std::vector<bool>& open)
    {
        const std::vector<Foldout*> rows = RebuildRuleRows(entity);
        for (size_t i = 0; i < rows.size() && i < open.size(); ++i)
            rows[i]->SetExpanded(open[i]);
    }

    // Whether the section with `key` is open when a panel builds it next.
    bool SectionOpen(const std::string& key)
    {
        UIElement sections{"div"};
        return InspectorUI::AddComponentSection(&sections, key, "")->IsExpanded();
    }

    ECS::World world{nullptr};
    UIElement parent{"div"};
    Editor::EditorChangeNotifications notifications;
    Editor::UndoRedoService undo;
};

// The rules sit in the editor's reorderable list, and a move puts the rule where it lands, shifts
// the rules between, and is one undo step that puts the order back.
TEST_F(TerrainRuleListTest, AMovedRuleChangesTheStoredOrderAsOneUndoStep)
{
    const TerrainSurfaceRulesEffect authored = TerrainECS::MakeDefaultPlanetSurfaceRules(-3000.0f, 3000.0f);
    ASSERT_EQ(authored.RuleCount, 4u);
    const ECS::EntityHandle entity = world.Create(authored).GetHandle();
    const InspectorContext ctx = ContextFor(entity);
    AddTerrainSurfaceRuleRows(ctx, authored, ECS::EntityHandle{}, nullptr);
    ASSERT_NE(FindFirst<EditorUI::ReorderableSectionList>(parent), nullptr) << "the rules are not a reorderable list";

    MoveRule(MakeEditTarget(ctx), 3, 0, false);
    const TerrainSurfaceRulesEffect& moved = Rules(entity);
    EXPECT_TRUE(SameRule(moved.Rules[0], authored.Rules[3])) << "the last rule did not land first";
    EXPECT_TRUE(SameRule(moved.Rules[1], authored.Rules[0]));
    EXPECT_TRUE(SameRule(moved.Rules[2], authored.Rules[1]));
    EXPECT_TRUE(SameRule(moved.Rules[3], authored.Rules[2]));
    EXPECT_EQ(moved.RuleCount, authored.RuleCount);
    ASSERT_EQ(undo.GetUndoCount(), 1u) << "a move is not one undo step";
    undo.Undo();
    EXPECT_TRUE(SameBytes(Rules(entity), authored)) << "one undo did not restore the order";

    MoveRule(MakeEditTarget(ctx), 0, 2, true);
    EXPECT_TRUE(SameRule(Rules(entity).Rules[2], authored.Rules[0])) << "the first rule did not land after the third";
    EXPECT_TRUE(SameRule(Rules(entity).Rules[0], authored.Rules[1]));
    undo.Undo();
    EXPECT_TRUE(SameBytes(Rules(entity), authored));
}

// A rule's open state moves with the rule: after a drag or a Move Up, the rule the author was
// editing is still open and the rule that took its place is closed. An open rule on one block
// opens no rule of another block.
TEST_F(TerrainRuleListTest, AnOpenRuleStaysOpenWhenItMoves)
{
    const TerrainSurfaceRulesEffect authored = TerrainECS::MakeDefaultPlanetSurfaceRules(-3000.0f, 3000.0f);
    ASSERT_EQ(authored.RuleCount, 4u);
    const ECS::EntityHandle entity = world.Create(authored).GetHandle();
    const ECS::EntityHandle other = world.Create(authored).GetHandle();
    SetOpenRules(other, {false, false, false, false});
    SetOpenRules(entity, {false, true, false, false});
    ASSERT_EQ(OpenRules(entity), (std::vector<bool>{false, true, false, false}));

    // The drag of the last rule above the open one: the open rule goes down one place.
    MoveRule(MakeEditTarget(ContextFor(entity)), 3, 1, false);
    EXPECT_EQ(OpenRules(entity), (std::vector<bool>{false, false, true, false}))
        << "the open rule closed when a rule was dragged above it";

    // Move Up of the open rule.
    MoveRule(MakeEditTarget(ContextFor(entity)), 2, 1, false);
    EXPECT_EQ(OpenRules(entity), (std::vector<bool>{false, true, false, false}))
        << "the open rule closed when it moved up";

    EXPECT_EQ(OpenRules(other), (std::vector<bool>{false, false, false, false}))
        << "an open rule of one block opened a rule of another";

    SetOpenRules(entity, {false, false, false, false});
}

// A rule added from the picker opens at the bottom of the list, so the author edits it at once.
TEST_F(TerrainRuleListTest, AnAddedRuleOpens)
{
    const TerrainSurfaceRulesEffect authored = TerrainECS::MakeDefaultPlanetSurfaceRules(-3000.0f, 3000.0f);
    const ECS::EntityHandle entity = world.Create(authored).GetHandle();
    SetOpenRules(entity, {false, false, false, false});
    InspectorUI::SetSectionExpanded(RuleSectionKey(entity, authored.RuleCount), false);

    UIElement modalHost{"div"};
    ApplyTerrainRuleAddChoice(MakeEditTarget(ContextFor(entity)), {TerrainRuleAddChoice::Kind::EmptyRule, 0},
                              TerrainRuleAddBlock{}, modalHost);
    EXPECT_EQ(OpenRules(entity), (std::vector<bool>{false, false, false, false, true}))
        << "the added rule is not the one open rule";

    SetOpenRules(entity, {false, false, false, false, false});
}

// A condition's open state moves with its rule: a closed condition of the last rule is closed at
// the top after the rule moves there, and the rule it passed keeps its open condition.
TEST_F(TerrainRuleListTest, AClosedConditionStaysClosedWhenItsRuleMoves)
{
    const TerrainSurfaceRulesEffect authored = TerrainECS::MakeDefaultPlanetSurfaceRules(-3000.0f, 3000.0f);
    const ECS::EntityHandle entity = world.Create(authored).GetHandle();
    InspectorUI::SetSectionExpanded(RuleSectionKey(entity, 3) + "/Condition0", false);

    MoveRule(MakeEditTarget(ContextFor(entity)), 3, 0, false);
    EXPECT_FALSE(SectionOpen(RuleSectionKey(entity, 0) + "/Condition0")) << "the moved rule's closed condition opened";
    EXPECT_TRUE(SectionOpen(RuleSectionKey(entity, 1) + "/Condition0"))
        << "the rule the move passed took the closed condition";

    InspectorUI::SetSectionExpanded(RuleSectionKey(entity, 0) + "/Condition0", true);
}

bool ListsLatitude(const std::vector<std::string>& measures)
{
    return std::find(measures.begin(), measures.end(), "Latitude (degrees)") != measures.end();
}

// The block reads the kind of the terrain it paints: a terrain's own rules read that terrain, so a
// flat terrain never lists Latitude and a planet does, in either scene order. A volume that is not a
// terrain paints flat terrains, so it reads the first flat one.
TEST_F(TerrainRuleListTest, LatitudeIsOfferedForAPlanetsOwnRulesAndNotForAFlatTerrain)
{
    Components::Terrain planet{};
    planet.Domain = TerrainDomain::Spherical;
    const ECS::EntityHandle planetFirst = world.Create(planet, Components::TerrainPlanetRelief{},
                                                      Components::TerrainModifierVolume{}, OneHeightRule())
                                              .GetHandle();
    const ECS::EntityHandle flatTerrain =
        world.Create(Components::Terrain{}, Components::TerrainModifierVolume{}, OneHeightRule()).GetHandle();
    const ECS::EntityHandle planetLast = world.Create(planet, Components::TerrainPlanetRelief{},
                                                     Components::TerrainModifierVolume{}, OneHeightRule())
                                             .GetHandle();
    const ECS::EntityHandle volume = world.Create(Components::TerrainModifierVolume{}, OneHeightRule()).GetHandle();

    for (const ECS::EntityHandle onPlanet : {planetFirst, planetLast})
    {
        const std::vector<std::string> measures = MeasuresOf(onPlanet);
        ASSERT_FALSE(measures.empty()) << "the planet's rules block shows no Measures row";
        EXPECT_TRUE(ListsLatitude(measures)) << "a planet's own rules do not offer Latitude";
    }
    const std::vector<std::string> onFlat = MeasuresOf(flatTerrain);
    ASSERT_FALSE(onFlat.empty());
    EXPECT_FALSE(ListsLatitude(onFlat)) << "a flat terrain's own rules offer Latitude";
    const std::vector<std::string> onVolume = MeasuresOf(volume);
    ASSERT_FALSE(onVolume.empty());
    EXPECT_FALSE(ListsLatitude(onVolume)) << "a volume that paints the flat terrain offers Latitude";
}

} // namespace

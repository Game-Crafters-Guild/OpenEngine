// The ground rules block's Add Rule picker: its two groups, a ready-made rule added in one pick, and
// a rule set that asks before it replaces rules the author has.
//
// BOUNDARY: the picker's results come from its search provider; a pick is driven through
// ApplyTerrainRuleAddChoice, the function the picker's result calls, over a live World with no
// terrain. The question is answered through ConfirmActionModal's own choose calls.
#include <gtest/gtest.h>

#include "InspectorRegistry.h"
#include "Inspectors/EditWindows/EntityEditWindows.h"
#include "Terrain/TerrainRule/TerrainRuleAddPicker.h"
#include "Terrain/TerrainRule/TerrainRuleEdit.h"

#include "Components/Terrain/Terrain.h"
#include "Components/Terrain/TerrainModifierEffects.h"
#include "Core/Application.h"
#include "Core/Engine.h"
#include "ECS/ECSTemplates.h"
#include "ECS/Entity.h"
#include "ECS/World.h"
#include "EditorChangeNotifications.h"
#include "Input/InputSystem.h"
#include "Input/KeyCodes.h"
#include "Panels/ConfirmActionModal.h"
#include "TerrainECS/TerrainDefaultSurfaceRules.h"
#include "TerrainECS/TerrainService.h"
#include "TerrainECS/TerrainSurface/TerrainSurfaceRulePresets.h"
#include "UI/Controls/Label.h"
#include "UI/UIElement.h"
#include "UI/UIManager.h"
#include "UndoRedo/UndoRedoService.h"

#include <algorithm>
#include <any>
#include <cstring>
#include <string>
#include <vector>

using namespace GameEngine;

namespace
{

using Components::TerrainDomain;
using Components::TerrainSurfaceRulesEffect;
using Choice = TerrainRuleAddChoice;

bool SameBytes(const TerrainSurfaceRulesEffect& a, const TerrainSurfaceRulesEffect& b)
{
    return std::memcmp(&a, &b, sizeof(TerrainSurfaceRulesEffect)) == 0;
}

// The picker's results for `query` on a block of `ruleCount` rules whose slot 0 material is Grass.
std::vector<SearchResultItem> AllResults(TerrainDomain domain, uint32 ruleCount, const std::string& query = "")
{
    std::vector<SearchResultItem> results;
    TerrainRuleAddSearchProvider provider(domain, ruleCount, "Grass");
    provider.BeginSearch(query, [&results](std::vector<SearchResultItem> batch, bool) {
        for (SearchResultItem& item : batch)
            results.push_back(std::move(item));
    });
    return results;
}

const SearchResultItem* FindResult(const std::vector<SearchResultItem>& results, const std::string& label,
                                   std::string_view group)
{
    for (const SearchResultItem& item : results)
        if (item.Label == label && item.Detail.starts_with(group))
            return &item;
    return nullptr;
}

size_t PresetIndex(std::string_view name, TerrainDomain domain)
{
    const auto presets = TerrainECS::TerrainSurfaceRulePresets();
    for (size_t i = 0; i < presets.size(); ++i)
        if (presets[i].Name == name && presets[i].Domain == domain)
            return i;
    return presets.size();
}

// The newest question under `host`. A closed question leaves the host on a later UI drain, which a
// test without a UI manager does not run.
ConfirmActionModal* FindModal(UIElement& host)
{
    const auto& children = host.GetChildren();
    for (auto child = children.rbegin(); child != children.rend(); ++child)
        if (auto* modal = dynamic_cast<ConfirmActionModal*>(child->get()))
            return modal;
    return nullptr;
}

// Whether a label under `element` reads `text`.
bool ShowsText(const UIElement& element, const std::string& text)
{
    if (const auto* label = dynamic_cast<const Label*>(&element); label && label->GetText() == text)
        return true;
    for (const auto& child : element.GetChildren())
        if (ShowsText(*child, text))
            return true;
    return false;
}

class TerrainRuleAddPickerTest : public ::testing::Test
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
        return ctx;
    }

    const TerrainSurfaceRulesEffect& Rules(ECS::EntityHandle entity)
    {
        return *world.GetComponent<TerrainSurfaceRulesEffect>(entity);
    }

    // What the Inspector hands the picker for the planet block on `entity`.
    TerrainRuleAddBlock BlockFor(ECS::EntityHandle entity)
    {
        TerrainRuleAddBlock block;
        block.Domain = TerrainDomain::Spherical;
        block.HeightRangeMeters = range;
        block.RuleCount = Rules(entity).RuleCount;
        block.EmptyRuleMaterial = "Grass";
        return block;
    }

    ECS::World world{nullptr};
    UIElement parent{"div"};
    UIElement modalHost{"div"};
    Editor::EditorChangeNotifications notifications;
    Editor::UndoRedoService undo;
    const TerrainECS::TerrainHeightRangeMeters range{-3000.0f, 3000.0f};
};

// The picker holds the two groups, one rule first: on a planet, Snow at the poles and the planet's
// rule sets; on a flat terrain, no Latitude rule and the flat rule set.
TEST_F(TerrainRuleAddPickerTest, ThePickerListsAddOneRuleThenStartFromARuleSet)
{
    const auto planet = AllResults(TerrainDomain::Spherical, 0);
    ASSERT_FALSE(planet.empty());
    EXPECT_NE(FindResult(planet, "Empty rule", kTerrainRuleAddOneRuleGroup), nullptr);
    EXPECT_NE(FindResult(planet, "Snow at the poles", kTerrainRuleAddOneRuleGroup), nullptr);
    for (const char* set : {"Temperate", "Desert", "Ice Moon", "Barren"})
        EXPECT_NE(FindResult(planet, set, kTerrainRuleStartFromRuleSetGroup), nullptr) << set;

    const auto firstSet = std::find_if(planet.begin(), planet.end(), [](const SearchResultItem& item) {
        return item.Detail.starts_with(kTerrainRuleStartFromRuleSetGroup);
    });
    EXPECT_TRUE(std::all_of(firstSet, planet.end(), [](const SearchResultItem& item) {
        return item.Detail.starts_with(kTerrainRuleStartFromRuleSetGroup);
    })) << "a single rule is listed among the rule sets";

    const auto flat = AllResults(TerrainDomain::Planar, 0);
    EXPECT_EQ(FindResult(flat, "Snow at the poles", kTerrainRuleAddOneRuleGroup), nullptr)
        << "a flat terrain has no latitude";
    EXPECT_NE(FindResult(flat, "Temperate", kTerrainRuleStartFromRuleSetGroup), nullptr);
    EXPECT_EQ(FindResult(flat, "Desert", kTerrainRuleStartFromRuleSetGroup), nullptr);

    const auto full = AllResults(TerrainDomain::Spherical, Components::kMaxTerrainSurfaceRules);
    EXPECT_EQ(FindResult(full, "Empty rule", kTerrainRuleAddOneRuleGroup), nullptr) << "the rule cap is reached";
    EXPECT_NE(FindResult(full, "Temperate", kTerrainRuleReplacesAllRules), nullptr);
}

// A group chip comes as "category:<group>" and a line break before the typed text: the results keep
// that group only. The text finds a name, or with no chip a group, in another letter case.
TEST_F(TerrainRuleAddPickerTest, AGroupChipKeepsItsGroupAndTheTextMatchesInAnyCase)
{
    const std::string query = "category:" + std::string(kTerrainRuleStartFromRuleSetGroup) + "\nDESERT";
    const auto results = AllResults(TerrainDomain::Spherical, 0, query);
    ASSERT_FALSE(results.empty()) << "the chip or the text matched nothing";
    EXPECT_NE(FindResult(results, "Desert", kTerrainRuleStartFromRuleSetGroup), nullptr);
    for (const SearchResultItem& item : results)
        EXPECT_TRUE(item.Detail.starts_with(kTerrainRuleStartFromRuleSetGroup)) << item.Label;

    // No rule set name holds "rule set": only the group text can find one.
    const auto byGroup = AllResults(TerrainDomain::Spherical, 0, "RULE SET");
    EXPECT_NE(FindResult(byGroup, "Desert", kTerrainRuleStartFromRuleSetGroup), nullptr)
        << "the text did not find a rule set by its group";
}

// The details say what a pick does in the words the rows use: degrees as "°" with one form for a
// band, the row an empty rule makes, and a rule set that replaces the rules a block holds.
TEST_F(TerrainRuleAddPickerTest, TheDetailsSayWhatEachPickDoes)
{
    const auto empty = AllResults(TerrainDomain::Spherical, 0);
    const SearchResultItem* snow = FindResult(empty, "Snow at the poles", kTerrainRuleAddOneRuleGroup);
    const SearchResultItem* rock = FindResult(empty, "Rock on steep ground", kTerrainRuleAddOneRuleGroup);
    const SearchResultItem* blank = FindResult(empty, "Empty rule", kTerrainRuleAddOneRuleGroup);
    ASSERT_TRUE(snow && rock && blank);
    EXPECT_EQ(snow->Detail,
              "Add one rule \xC2\xB7 Snow from 70\xC2\xB0 of latitude to each pole, fading in over 8\xC2\xB0.");
    EXPECT_EQ(rock->Detail, "Add one rule \xC2\xB7 Rock from 57\xC2\xB0 of slope, fading in over 25\xC2\xB0.");
    EXPECT_EQ(blank->Detail, "Add one rule \xC2\xB7 Grass everywhere until you give it a condition");
    EXPECT_NE(FindResult(empty, "Temperate", kTerrainRuleStartFromRuleSetGroup), nullptr);

    const auto holding = AllResults(TerrainDomain::Spherical, 3);
    for (const char* set : {"Temperate", "Desert", "Ice Moon", "Barren"})
        EXPECT_NE(FindResult(holding, set, "Replaces all rules \xC2\xB7 "), nullptr) << set;
}

// One pick adds Snow at the poles at the bottom, as one undo step that removes it again.
TEST_F(TerrainRuleAddPickerTest, SnowAtThePolesIsAddedAtTheBottomInOnePick)
{
    const TerrainSurfaceRulesEffect authored = TerrainECS::MakeDefaultPlanetSurfaceRules(-3000.0f, 3000.0f);
    const ECS::EntityHandle entity = world.Create(authored).GetHandle();
    const auto planet = AllResults(TerrainDomain::Spherical, 0);
    const SearchResultItem* snow = FindResult(planet, "Snow at the poles", kTerrainRuleAddOneRuleGroup);
    ASSERT_NE(snow, nullptr);

    ApplyTerrainRuleAddChoice(MakeEditTarget(ContextFor(entity)), std::any_cast<Choice>(snow->UserData),
                              BlockFor(entity), modalHost);

    const TerrainSurfaceRulesEffect& added = Rules(entity);
    ASSERT_EQ(added.RuleCount, authored.RuleCount + 1);
    const Components::TerrainSurfaceRule& last = added.Rules[added.RuleCount - 1];
    EXPECT_EQ(last.MaterialSlot, TerrainECS::kDefaultSnowSlot);
    ASSERT_EQ(last.ConditionCount, 1u);
    EXPECT_EQ(last.Conditions[0].Kind, Components::TerrainRuleConditionKind::LatitudeDegrees);
    ASSERT_EQ(undo.GetUndoCount(), 1u);

    undo.Undo();
    EXPECT_TRUE(SameBytes(Rules(entity), authored)) << "one undo did not remove the added rule";
}

// A rule set on a block with rules asks first: nothing changes until Replace Rules, Cancel leaves
// the rules, and Replace Rules is one undo step that puts them back.
TEST_F(TerrainRuleAddPickerTest, StartingFromARuleSetAsksBeforeItReplacesTheRules)
{
    TerrainSurfaceRulesEffect authored = TerrainECS::MakeDefaultPlanetSurfaceRules(-3000.0f, 3000.0f);
    authored.Rules[0].Strength = 0.5f;
    const ECS::EntityHandle entity = world.Create(authored).GetHandle();
    const Choice desert{Choice::Kind::RuleSet, PresetIndex("Desert", TerrainDomain::Spherical)};

    ApplyTerrainRuleAddChoice(MakeEditTarget(ContextFor(entity)), desert, BlockFor(entity), modalHost);
    EXPECT_TRUE(SameBytes(Rules(entity), authored)) << "the rule set replaced the rules before the answer";
    EXPECT_EQ(undo.GetUndoCount(), 0u);
    ConfirmActionModal* question = FindModal(modalHost);
    ASSERT_NE(question, nullptr) << "no question before a rule set replaces the rules";
    EXPECT_TRUE(ShowsText(*question, "Replace rules with Desert?"));
    EXPECT_TRUE(ShowsText(*question, "Your 4 rules are replaced by the 3 rules of Desert.\nUndo puts them back."));
    question->ChooseCancel();
    EXPECT_TRUE(SameBytes(Rules(entity), authored)) << "Cancel changed the rules";
    EXPECT_EQ(undo.GetUndoCount(), 0u);

    ApplyTerrainRuleAddChoice(MakeEditTarget(ContextFor(entity)), desert, BlockFor(entity), modalHost);
    question = FindModal(modalHost);
    ASSERT_NE(question, nullptr);
    question->ChooseConfirm();
    EXPECT_FALSE(SameBytes(Rules(entity), authored)) << "Replace Rules left the rules as they were";
    EXPECT_FALSE(Rules(entity).ProvisionedDefaults);
    ASSERT_EQ(undo.GetUndoCount(), 1u) << "the rule set is not one undo step";

    undo.Undo();
    EXPECT_TRUE(SameBytes(Rules(entity), authored)) << "one undo did not restore the rules";
}

TEST_F(TerrainRuleAddPickerTest, ReplaceRulesConfirmationIgnoresEnterAndNumPadEnter)
{
    TerrainSurfaceRulesEffect authored = TerrainECS::MakeDefaultPlanetSurfaceRules(-3000.0f, 3000.0f);
    authored.Rules[0].Strength = 0.5f;
    const ECS::EntityHandle entity = world.Create(authored).GetHandle();
    const Choice desert{Choice::Kind::RuleSet, PresetIndex("Desert", TerrainDomain::Spherical)};

    UIManager ui{nullptr};
    ui.SetRoot(std::make_unique<UIElement>("div"));
    UIElement* root = ui.GetRootElement();
    ASSERT_NE(root, nullptr);

    ApplyTerrainRuleAddChoice(MakeEditTarget(ContextFor(entity)), desert, BlockFor(entity), *root);
    ConfirmActionModal* question = FindModal(*root);
    ASSERT_NE(question, nullptr);
    ASSERT_TRUE(question->IsVisible());
    ui.DrainDeferredActionsOnce();

    EXPECT_TRUE(ui.OnKey(Input::kKeyCode_Enter, Input::kKeyActionPress, 0));
    EXPECT_TRUE(question->IsVisible());
    EXPECT_TRUE(SameBytes(Rules(entity), authored));
    EXPECT_EQ(undo.GetUndoCount(), 0u);

    EXPECT_TRUE(ui.OnKey(Input::kKeyCode_NumPadEnter, Input::kKeyActionPress, 0));
    EXPECT_TRUE(question->IsVisible());
    EXPECT_TRUE(SameBytes(Rules(entity), authored));
    EXPECT_EQ(undo.GetUndoCount(), 0u);

    EXPECT_TRUE(ui.OnKey(Input::kKeyCode_Escape, Input::kKeyActionPress, 0));
    EXPECT_EQ(FindModal(*root), nullptr);
    EXPECT_TRUE(SameBytes(Rules(entity), authored));
    EXPECT_EQ(undo.GetUndoCount(), 0u);
}

// The question is for one object of one open scene. In another scene the same handle is another object.
TEST_F(TerrainRuleAddPickerTest, TheQuestionEndsWithItsObject)
{
    const TerrainSurfaceRulesEffect authored = TerrainECS::MakeDefaultPlanetSurfaceRules(-3000.0f, 3000.0f);
    const Choice desert{Choice::Kind::RuleSet, PresetIndex("Desert", TerrainDomain::Spherical)};
    UIManager ui{nullptr};
    ui.SetRoot(std::make_unique<UIElement>("div"));
    UIElement* root = ui.GetRootElement();
    Editor::EntityEditWindows windows;
    const auto ask = [&](ECS::EntityHandle entity)
    {
        InspectorContext ctx = ContextFor(entity);
        windows.Serve(ctx);
        ApplyTerrainRuleAddChoice(MakeEditTarget(ctx), desert, BlockFor(entity), *root);
        return FindModal(*root);
    };

    const ECS::EntityHandle entity = world.Create(authored).GetHandle();
    ConfirmActionModal* question = ask(entity);
    ASSERT_NE(question, nullptr);
    world.Clear();
    ASSERT_EQ(world.Create(authored).GetHandle(), entity) << "control: the other scene gives the handle to its object";
    question->ChooseConfirm();
    EXPECT_TRUE(SameBytes(Rules(entity), authored)) << "Replace Rules changed an object of the other scene";
    windows.Update(/*isInPlay*/ false);
    ui.DrainDeferredActionsOnce();
    ASSERT_EQ(FindModal(*root), nullptr);

    ASSERT_NE(ask(entity), nullptr);
    world.DestroyEntityImmediate(entity);
    windows.Update(/*isInPlay*/ false);
    ui.DrainDeferredActionsOnce();
    EXPECT_EQ(FindModal(*root), nullptr) << "the question stays open without its object";
}

// A pick and the answer to the question read the scene when they run: after the scene closes, a
// pick and Replace Rules change nothing and add no undo step.
TEST_F(TerrainRuleAddPickerTest, APickOrAnAnswerAfterTheSceneClosedChangesNothing)
{
    const TerrainSurfaceRulesEffect authored = TerrainECS::MakeDefaultPlanetSurfaceRules(-3000.0f, 3000.0f);
    const ECS::EntityHandle entity = world.Create(authored).GetHandle();
    ECS::World* openScene = &world;
    InspectorContext ctx = ContextFor(entity);
    ctx.GetWorld = [&openScene] { return openScene; };
    const Choice desert{Choice::Kind::RuleSet, PresetIndex("Desert", TerrainDomain::Spherical)};

    ApplyTerrainRuleAddChoice(MakeEditTarget(ctx), desert, BlockFor(entity), modalHost);
    ConfirmActionModal* question = FindModal(modalHost);
    ASSERT_NE(question, nullptr);
    openScene = nullptr;
    question->ChooseConfirm();
    EXPECT_TRUE(SameBytes(Rules(entity), authored)) << "Replace Rules changed a scene that is closed";
    EXPECT_EQ(undo.GetUndoCount(), 0u);

    ApplyTerrainRuleAddChoice(MakeEditTarget(ctx), Choice{Choice::Kind::EmptyRule, 0}, BlockFor(entity), modalHost);
    EXPECT_TRUE(SameBytes(Rules(entity), authored)) << "a pick changed a scene that is closed";
    EXPECT_EQ(undo.GetUndoCount(), 0u);
}

// A block of one rule: the question names the rule.
TEST_F(TerrainRuleAddPickerTest, TheQuestionNamesTheOneRuleItReplaces)
{
    TerrainSurfaceRulesEffect authored{};
    authored.RuleCount = 1;
    const ECS::EntityHandle entity = world.Create(authored).GetHandle();
    TerrainRuleAddBlock block = BlockFor(entity);
    block.OnlyRuleName = "Polar Snow";

    ApplyTerrainRuleAddChoice(MakeEditTarget(ContextFor(entity)),
                              Choice{Choice::Kind::RuleSet, PresetIndex("Desert", TerrainDomain::Spherical)}, block,
                              modalHost);
    ConfirmActionModal* question = FindModal(modalHost);
    ASSERT_NE(question, nullptr);
    EXPECT_TRUE(
        ShowsText(*question, "Your rule, Polar Snow, is replaced by the 3 rules of Desert.\nUndo puts it back."));
    question->ChooseCancel();
}

// With no rules there is nothing to lose: each rule set of a planet applies at once, one undo step each.
TEST_F(TerrainRuleAddPickerTest, ARuleSetOnABlockWithNoRulesAppliesWithoutAQuestion)
{
    const ECS::EntityHandle entity = world.Create(TerrainSurfaceRulesEffect{}).GetHandle();
    const TerrainSurfaceRulesEffect empty = Rules(entity);
    for (const char* set : {"Temperate", "Desert", "Ice Moon", "Barren"})
    {
        const Choice choice{Choice::Kind::RuleSet, PresetIndex(set, TerrainDomain::Spherical)};
        ApplyTerrainRuleAddChoice(MakeEditTarget(ContextFor(entity)), choice, BlockFor(entity), modalHost);
        EXPECT_EQ(FindModal(modalHost), nullptr) << set << " asked with no rules to replace";
        EXPECT_GT(Rules(entity).RuleCount, 0u) << set;
        ASSERT_EQ(undo.GetUndoCount(), 1u) << set;
        undo.Undo();
        EXPECT_TRUE(SameBytes(Rules(entity), empty)) << "one undo after " << set << " did not restore the block";
        undo.Clear();
    }
}

} // namespace

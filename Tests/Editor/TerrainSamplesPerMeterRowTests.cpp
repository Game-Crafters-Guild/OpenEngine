// The planar terrain inspector's Samples Per Meter row and Match Heightmap action: the row states the
// 0.01 minimum, clamps typed input below it on both the component and the field without disturbing
// decimals typed above it, reports a stored value below the minimum, and clamps Match Heightmap.

#include "InspectorRegistry.h"
#include "Terrain/TerrainInspector.h"

#include "AssetCore/GUID.h"
#include "Components/Terrain/Terrain.h"
#include "Core/Application.h"
#include "Core/Engine.h"
#include "ECS/ECSTemplates.h"
#include "ECS/Entity.h"
#include "ECS/World.h"
#include "Input/KeyCodes.h"
#include "Terrain/Heightfield.h"
#include "Terrain/TerrainTypes.h"
#include "TerrainECS/TerrainService.h"
#include "UI/Controls/Button.h"
#include "UI/Controls/FloatField.h"
#include "UI/Controls/Label.h"
#include "UI/Controls/TextField.h"
#include "UI/UIElement.h"
#include "UIElementSearch.h"
#include "UndoRedo/UndoRedoService.h"

#include <algorithm>
#include <string>
#include <vector>

#include <gtest/gtest.h>

using namespace GameEngine;

namespace
{

using EditorTesting::FindFirst;

UIElement* FindRow(UIElement& element, const std::string& labelText)
{
    if (auto* label = dynamic_cast<Label*>(&element); label && label->GetText() == labelText)
        return label->GetParent() ? label->GetParent()->GetParent() : nullptr;
    for (const auto& child : element.GetChildren())
        if (UIElement* found = FindRow(*child, labelText))
            return found;
    return nullptr;
}

Button* FindButtonByText(UIElement& element, const std::string& labelText)
{
    if (auto* button = dynamic_cast<Button*>(&element); button && button->GetText() == labelText)
        return button;
    for (const auto& child : element.GetChildren())
        if (Button* found = FindButtonByText(*child, labelText))
            return found;
    return nullptr;
}

void CollectLabelTexts(UIElement& element, std::vector<std::string>& texts)
{
    if (auto* label = dynamic_cast<Label*>(&element))
        texts.push_back(label->GetText());
    for (const auto& child : element.GetChildren())
        CollectLabelTexts(*child, texts);
}

bool ShowsTextContaining(UIElement& element, const std::string& fragment)
{
    std::vector<std::string> texts;
    CollectLabelTexts(element, texts);
    return std::ranges::any_of(texts, [&fragment](const std::string& text) {
        return text.find(fragment) != std::string::npos;
    });
}

void TypeAndCommit(FloatField& field, const std::string& text)
{
    field.OnFocusChanged(true);
    TextInput* editor = FindFirst<TextInput>(field);
    ASSERT_NE(editor, nullptr);
    editor->SetValue("");
    for (const char letter : text)
        editor->OnChar(static_cast<unsigned int>(letter));
    editor->OnKey(Input::kKeyCode_Enter, 0, nullptr);
}

class TerrainSamplesPerMeterRowTest : public ::testing::Test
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
        // Other suites in this binary share TerrainService, so it stays initialized.
        if (!TerrainECS::TerrainService::IsInitialized())
            TerrainECS::TerrainService::Initialize();
    }

    void BuildPlanar(float size, float samplesPerMeter,
                     Components::TerrainBaseSource source = Components::TerrainBaseSource::Flat,
                     const GUID& heightmapGuid = GUID::Null())
    {
        RegisterTerrainInspector();
        Components::Terrain terrain{};
        terrain.Domain = Components::TerrainDomain::Planar;
        terrain.SizeX = size;
        terrain.SizeZ = size;
        terrain.SamplesPerMeter = samplesPerMeter;
        terrain.BaseSource = source;
        if (!heightmapGuid.IsNull())
            terrain.TerrainAssetGuid.Set(heightmapGuid);
        entity = world.Create(terrain).GetHandle();
        Inspect();
    }

    void Inspect()
    {
        parent.RemoveAllChildren();
        InspectorFn* inspector = InspectorRegistry::Get().TryGetComponentInspector<Components::Terrain>();
        ASSERT_NE(inspector, nullptr);
        InspectorContext context;
        context.Parent = &parent;
        context.World = &world;
        context.Entity = entity;
        context.Undo = &undo;
        context.RequestInspectorRefresh = [this] { ++refreshes; };
        (*inspector)(context);
    }

    const Components::Terrain& Stored() const { return *world.GetComponent<Components::Terrain>(entity); }

    ECS::World world{nullptr};
    ECS::EntityHandle entity{};
    Editor::UndoRedoService undo;
    UIElement parent{"div"};
    int refreshes = 0;
};

TEST_F(TerrainSamplesPerMeterRowTest, TheRowTooltipStatesTheMinimumAndTypingBelowItClampsBothComponentAndField)
{
    BuildPlanar(4096.0f, 1.0f);
    UIElement* row = FindRow(parent, "Samples Per Meter");
    ASSERT_NE(row, nullptr);
    Label* label = FindFirst<Label>(*row);
    FloatField* field = FindFirst<FloatField>(*row);
    ASSERT_NE(label, nullptr);
    ASSERT_NE(field, nullptr);
    EXPECT_NE(label->GetTooltip().find("0.01"), std::string::npos) << label->GetTooltip();

    ASSERT_NO_FATAL_FAILURE(TypeAndCommit(*field, "0.005"));
    EXPECT_FLOAT_EQ(Stored().SamplesPerMeter, Terrain::kMinSamplesPerMeter);
    EXPECT_FLOAT_EQ(field->GetValue(), Terrain::kMinSamplesPerMeter);
    TextInput* editor = FindFirst<TextInput>(*field);
    ASSERT_NE(editor, nullptr);
    EXPECT_EQ(editor->GetValue(), "0.01");
}

TEST_F(TerrainSamplesPerMeterRowTest, TypingADecimalAboveTheMinimumIsNotClobberedWhileTypingZero)
{
    BuildPlanar(4096.0f, 2.0f);
    UIElement* row = FindRow(parent, "Samples Per Meter");
    ASSERT_NE(row, nullptr);
    FloatField* field = FindFirst<FloatField>(*row);
    ASSERT_NE(field, nullptr);

    ASSERT_NO_FATAL_FAILURE(TypeAndCommit(*field, "0.5"));
    EXPECT_FLOAT_EQ(Stored().SamplesPerMeter, 0.5f);
    EXPECT_FLOAT_EQ(field->GetValue(), 0.5f);
    TextInput* editor = FindFirst<TextInput>(*field);
    ASSERT_NE(editor, nullptr);
    EXPECT_EQ(editor->GetValue(), "0.5");
}

TEST_F(TerrainSamplesPerMeterRowTest, AStoredValueBelowTheMinimumShowsANoticeThatClearsOnCommit)
{
    BuildPlanar(4096.0f, 0.005f);
    EXPECT_TRUE(ShowsTextContaining(parent, "Samples Per Meter below 0.01 builds at the 0.01 minimum."))
        << "the inspector does not show the 0.01 minimum notice for a sub-minimum stored value";

    UIElement* row = FindRow(parent, "Samples Per Meter");
    ASSERT_NE(row, nullptr);
    FloatField* field = FindFirst<FloatField>(*row);
    ASSERT_NE(field, nullptr);
    field->SetValue(0.05f);
    field->NotifyValueChanged();
    EXPECT_FLOAT_EQ(Stored().SamplesPerMeter, 0.05f);
    EXPECT_EQ(refreshes, 1) << "committing a valid value must rebuild the inspector to clear the notice";
}

TEST_F(TerrainSamplesPerMeterRowTest, MatchHeightmapClampsToTheMinimumAndHidesTheNoticeWhenAlreadyAtTheMinimum)
{
    auto& service = TerrainECS::TerrainService::Get();
    const GUID coarseHeightmap = GUID::Generate();
    // 5 x 5 samples over 1,000 m has 0.004 samples per meter, below the 0.01 minimum.
    service.SeedDecodedHeightmapForTests(coarseHeightmap, Terrain::HeightfieldData(5, 5, 0.0f));

    BuildPlanar(1000.0f, 1.0f, Components::TerrainBaseSource::HeightmapAsset, coarseHeightmap);
    EXPECT_TRUE(ShowsTextContaining(parent, "Samples Per Meter is 250.0x finer than the heightmap (0.004 per meter "
                                            "along X; Match Heightmap sets the 0.01 minimum)"))
        << "the density notice does not state that Match Heightmap sets the 0.01 minimum";
    Button* matchButton = FindButtonByText(parent, "Match Heightmap");
    ASSERT_NE(matchButton, nullptr) << "the coarser heightmap shows no Match Heightmap action";
    EXPECT_EQ(matchButton->GetTooltip(), "Sets Samples Per Meter to the 0.01 minimum.");
    matchButton->TriggerClick();
    EXPECT_FLOAT_EQ(Stored().SamplesPerMeter, Terrain::kMinSamplesPerMeter)
        << "Match Heightmap wrote a sample density below the 0.01 minimum";

    // At the 0.01 minimum already, Match Heightmap cannot make the terrain coarser and does not appear.
    Inspect();
    EXPECT_EQ(FindButtonByText(parent, "Match Heightmap"), nullptr);
}

} // namespace

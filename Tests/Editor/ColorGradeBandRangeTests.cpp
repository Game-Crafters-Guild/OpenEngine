// A color-grade band range row stores the limit typed into it, and a band's start stays at or below
// its end: a start typed above the end is stored as the end, and an end typed below the start as the start.

#include "InspectorRegistry.h"
#include "Inspectors/PostProcessEffects/ColorGradeEffectInspector.h"
#include "UIElementSearch.h"

#include "Components/Rendering/PostProcessEffects/ColorGradeEffect.h"
#include "Core/Engine.h"
#include "ECS/ECSTemplates.h"
#include "ECS/World.h"
#include "Input/KeyCodes.h"
#include "Scripting/ScriptsConfig.h"
#include "UI/Controls/FloatField.h"
#include "UI/Controls/Label.h"
#include "UI/Controls/TextField.h"
#include "UI/UIElement.h"
#include "UndoRedo/UndoRedoService.h"

#include <string>
#include <string_view>

#include <gtest/gtest.h>

using namespace GameEngine;

namespace
{
using Grade = Components::ColorGradeEffect;

constexpr float kShadowsStart = 0.1f;
constexpr float kShadowsEnd = 0.3f;
constexpr float kHighlightsStart = 0.5f;
constexpr float kHighlightsEnd = 0.8f;

using EditorTesting::FindFirst;
using EditorTesting::FindLabel;

// The value box of the inspector row whose label reads `text`.
FloatField* FindRowField(UIElement& root, std::string_view text)
{
    UIElement* row = FindLabel(root, text);
    while (row && !row->HasClass("inspector-row"))
        row = row->GetParent();
    return row ? FindFirst<FloatField>(*row) : nullptr;
}

// Types `text` into the box the way a keyboard does, then presses Enter.
void TypeAndCommit(FloatField& box, const std::string& text)
{
    TextInput* editor = FindFirst<TextInput>(box);
    ASSERT_NE(editor, nullptr);
    editor->SetValue("");
    for (const char letter : text)
        editor->OnChar(static_cast<unsigned char>(letter));
    editor->OnKey(Input::kKeyCode_Enter, 0, nullptr);
}

class ColorGradeBandRangeTests : public ::testing::Test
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
        grade.ShadowsStart = kShadowsStart;
        grade.ShadowsEnd = kShadowsEnd;
        grade.HighlightsStart = kHighlightsStart;
        grade.HighlightsEnd = kHighlightsEnd;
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

    // Types `text` into the row labeled `label`.
    void TypeIntoRow(std::string_view label, const std::string& text)
    {
        FloatField* box = FindRowField(Root, label);
        ASSERT_NE(box, nullptr) << "the color grade inspector shows no " << label << " row";
        TypeAndCommit(*box, text);
    }

    const Grade& Stored() const { return *World.GetComponent<Grade>(Entity); }

    ECS::World World;
    ECS::EntityHandle Entity{};
    Editor::UndoRedoService Undo;
    UIElement Root;
};

TEST_F(ColorGradeBandRangeTests, ATypedLimitInsideItsBandIsStored)
{
    TypeIntoRow("Shadows Start", "0.2");
    TypeIntoRow("Shadows End", "0.4");
    TypeIntoRow("Highlights Start", "0.6");
    TypeIntoRow("Highlights End", "0.7");

    EXPECT_FLOAT_EQ(Stored().ShadowsStart, 0.2f);
    EXPECT_FLOAT_EQ(Stored().ShadowsEnd, 0.4f);
    EXPECT_FLOAT_EQ(Stored().HighlightsStart, 0.6f);
    EXPECT_FLOAT_EQ(Stored().HighlightsEnd, 0.7f);
}

TEST_F(ColorGradeBandRangeTests, AStartStaysAtOrBelowItsEnd)
{
    TypeIntoRow("Shadows Start", "0.35");
    TypeIntoRow("Highlights End", "0.45");

    EXPECT_FLOAT_EQ(Stored().ShadowsStart, kShadowsEnd);
    EXPECT_FLOAT_EQ(Stored().HighlightsEnd, kHighlightsStart);
}
} // namespace

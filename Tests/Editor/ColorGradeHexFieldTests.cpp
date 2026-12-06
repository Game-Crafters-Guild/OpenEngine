// A color-grade band's hex field shows the band's tint as "#RRGGBB" in upper case, and a tint
// pasted with spaces and lower-case digits sets the band offset of that tint.

#include "InspectorRegistry.h"
#include "Inspectors/PostProcessEffects/ColorGradeEffectInspector.h"

#include "Components/Rendering/PostProcessEffects/ColorGradeEffect.h"
#include "Core/Engine.h"
#include "ECS/ECSTemplates.h"
#include "ECS/World.h"
#include "Input/InputSystem.h"
#include "Input/KeyCodes.h"
#include "Scripting/ScriptsConfig.h"
#include "UI/Controls/TextField.h"
#include "UI/UIElement.h"
#include "UI/UIPlatform.h"
#include "UndoRedo/UndoRedoService.h"

#include <cstring>
#include <string>
#include <string_view>
#include <utility>

#include <gtest/gtest.h>

using namespace GameEngine;

namespace
{
using Grade = Components::ColorGradeEffect;

constexpr std::string_view kHexTooltip = "Tint color as #RRGGBB.";
// The balanced offset of pure red: the wheel gives it the tint #FF0000.
constexpr float kRedOffset[3] = {1.0f, -0.5f, -0.5f};
constexpr float kOffsetTolerance = 1e-5f;

// The first band's hex field in tree order: the Shadows band is built first.
TextField* FindFirstHexField(UIElement& element)
{
    if (auto* field = dynamic_cast<TextField*>(&element); field && field->GetTooltip() == kHexTooltip)
        return field;
    for (const auto& child : element.GetChildren())
        if (TextField* found = FindFirstHexField(*child))
            return found;
    return nullptr;
}

// A clipboard that holds one text, for a paste.
class ClipboardPlatform final : public UI::IPlatformApi
{
public:
    explicit ClipboardPlatform(std::string text) : m_Text(std::move(text)) {}
    std::string GetClipboardText() const override { return m_Text; }
    void SetClipboardText(const char* utf8) override { m_Text = utf8 ? utf8 : ""; }

private:
    std::string m_Text;
};

// Select all, then paste: the field gets the whole text in one edit, as a user types it in.
void PasteOver(TextField& field, const std::string& text)
{
    ClipboardPlatform platform(text);
    field.OnKey(Input::kKeyCode_A, Input::kModControl, &platform);
    field.OnKey(Input::kKeyCode_V, Input::kModControl, &platform);
}

class ColorGradeHexFieldTests : public ::testing::Test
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
        std::memcpy(grade.ShadowsColor, kRedOffset, sizeof(kRedOffset));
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

TEST_F(ColorGradeHexFieldTests, TheHexFieldShowsTheTintInUpperCaseAndReadsATypedTintWithSpacesAndLowerCase)
{
    TextField* hex = FindFirstHexField(Root);
    ASSERT_NE(hex, nullptr);
    EXPECT_EQ(hex->GetValue(), "#FF0000");

    PasteOver(*hex, " #00 ff 00 ");

    const float* offset = World.GetComponent<Grade>(Entity)->ShadowsColor;
    EXPECT_NEAR(offset[0], -0.5f, kOffsetTolerance);
    EXPECT_NEAR(offset[1], 1.0f, kOffsetTolerance);
    EXPECT_NEAR(offset[2], -0.5f, kOffsetTolerance);
}
} // namespace

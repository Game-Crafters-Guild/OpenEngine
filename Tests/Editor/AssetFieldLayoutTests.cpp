// Asset fields laid out in an Inspector section over the real editor stylesheets, at the widths a user
// meets: the row's rule for a narrow field (UI/controls/AssetField.css) with real numbers. A slot that
// draws nothing takes no room, the preview is never smaller than the type glyph, the name gets every
// pixel the cue and the two buttons leave, and a long name ends in an ellipsis.

#include <gtest/gtest.h>

#include "InspectorLayoutFixture.h"
#include "Inspectors/InspectorUIHelpers.h"
#include "UI/AssetField.h"
#include "UI/InspectorSection.h"

#include "AssetCore/Asset.h"
#include "AssetCore/AssetTypes.h"
#include "AssetCore/GUID.h"
#include "Assets/AssetManager.h"
#include "Assets/AssetRegistry.h"
#include "Core/Engine.h"
#include "UI/Controls/Label.h"
#include "UI/UIElement.h"

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

using namespace GameEngine;
using InspectorLayoutTesting::FindByClass;
using InspectorLayoutTesting::InspectorLayoutFixture;

namespace
{

constexpr uint32_t kWideInspectorWidthPx = 800;
// The Inspector's default logical width: the right fifth of a 1920 px window (UI/layout.uxml).
constexpr uint32_t kDefaultInspectorWidthPx = 383;
// This fixture's row is 36 px narrower than its panel; the editor's is 70 px. Below a 238 px row the Inspector puts
// each control on its own line under its label (inspector.css, --inspector-value-min-width).
// The default Inspector of a 1440 px window (287 px in the Editor): the field spans the 217 px row.
constexpr uint32_t kStackedRoomyInspectorWidthPx = 253;
// The narrowest Inspector that keeps the field beside its label: the value column at its 123 px minimum.
constexpr uint32_t kNarrowestSideBySideWidthPx = 275;
// Narrower Inspectors a user drags to, below the step: the field spans a 123 px and a 94 px row.
constexpr uint32_t kStackedNarrowInspectorWidthPx = 159;
constexpr uint32_t kStackedNarrowerInspectorWidthPx = 130;
// A dock split keeps each panel at least this wide (DockNode's minimum child size).
constexpr uint32_t kNarrowestInspectorWidthPx = 100;

// The preview's edge at full size, and the type glyph's edge: the name's font size
// (UI/controls/AssetField.css).
constexpr float kFullPreviewEdgePx = 40.0f;
constexpr float kGlyphEdgePx = 13.0f;
// The name keeps this much room in every default Inspector when the field shows no cue.
constexpr float kNameFloorPx = 40.0f;
// The flex gap between the field's parts, and the row height of a field without a tall preview.
constexpr float kPartGapPx = 6.0f;
constexpr float kShortFieldHeightPx = 28.0f;
// Layout rounds edges to a fraction of a pixel.
constexpr float kEdgeTolerancePx = 0.5f;

constexpr const char* kTextureName = "Rock_Albedo";
constexpr const char* kMapName = "Hero";
constexpr const char* kPrefabName = "Crate";
constexpr const char* kLongTextureName = "Rock_Albedo_Moss_Covered_Cliff_Face_Detail_Variant_With_A_Very_Long_Name";

EngineCore& StartedEngine()
{
    EngineCore& engine = EngineCore::GetInstance();
    if (!engine.IsInitialized())
    {
        ApplicationConfig config{};
        config.AssetDirectory = ".";
        config.WorkspaceDirectory = ".";
        config.EnableEditor = true;
        EXPECT_TRUE(engine.Initialize(config));
    }
    return engine;
}

// An asset in the registry, with no file behind it: a field reads its metadata only.
GUID RegisterAsset(AssetRegistry& registry, AssetType type, const std::string& folder, const std::string& name,
                   const std::string& extension)
{
    AssetMetadata meta{};
    meta.Guid = GUID::Generate();
    meta.Type = type;
    meta.Name = name;
    meta.Extension = extension;
    meta.Path = registry.GetAssetRoot() / folder / (name + extension);
    EXPECT_TRUE(registry.RegisterAssetMetadata(meta));
    return meta.Guid;
}

struct FieldParts
{
    AssetField* Field = nullptr;
    UIElement* Icon = nullptr;
    UIElement* Preview = nullptr;
    Label* Name = nullptr;
    UIElement* Clear = nullptr;
    UIElement* Pick = nullptr;
};

FieldParts PartsOf(AssetField* field)
{
    FieldParts parts;
    parts.Field = field;
    parts.Icon = FindByClass(field, "asset-field-icon");
    parts.Preview = FindByClass(field, "asset-field-preview");
    parts.Name = dynamic_cast<Label*>(FindByClass(field, "asset-field-name"));
    parts.Clear = FindByClass(field, "asset-field-clear");
    parts.Pick = FindByClass(field, "asset-field-pick");
    return parts;
}

bool IsShown(const UIElement& element)
{
    return element.GetResolvedStyle().Layout.DisplayMode != DisplayMode::None;
}

// Three rows in one Inspector section: a texture (a preview), a Retarget Map (a type with no glyph)
// and a prefab (a type with a glyph).
struct LaidOutRows
{
    FieldParts Texture;
    FieldParts Map;
    FieldParts Prefab;
};

bool LayOutRows(InspectorLayoutFixture& fixture, uint32_t widthPx, const std::string& textureName, LaidOutRows& out)
{
    AssetRegistry& registry = StartedEngine().GetAssetManager().GetRegistry();
    const GUID texture = RegisterAsset(registry, AssetType::Texture, "Textures", textureName, ".png");
    const GUID map = RegisterAsset(registry, AssetType::RetargetMap, "Retarget", kMapName, ".retargetmap.json");
    const GUID prefab = RegisterAsset(registry, AssetType::Prefab, "Prefabs", kPrefabName, ".prefab");

    auto panel = std::make_unique<UIElement>();
    panel->AddClass("inspector-panel");
    auto section = std::make_unique<InspectorSection>("Layer");
    UIElement* body = section->GetContentRoot();
    const auto noChange = [](const GUID&) {};
    AssetField* textureField =
        InspectorUI::AddAssetFieldRow(body, "Albedo", texture, {AssetType::Texture}, &registry, noChange);
    AssetField* mapField = InspectorUI::AddAssetFieldRow(body, "Map", map, {AssetType::RetargetMap}, &registry, noChange);
    AssetField* prefabField =
        InspectorUI::AddAssetFieldRow(body, "Prefab", prefab, {AssetType::Prefab}, &registry, noChange);
    panel->AddChild(std::move(section));

    fixture.ViewportW = widthPx;
    // The editor theme, then the sheet that the field requests for its own subtree.
    fixture.UseEditorTheme = true;
    fixture.ExtraSheets = {"Assets/UI/controls/AssetField.css"};
    if (!fixture.Build(std::move(panel)))
        return false;

    out.Texture = PartsOf(textureField);
    out.Map = PartsOf(mapField);
    out.Prefab = PartsOf(prefabField);
    for (const FieldParts* parts : {&out.Texture, &out.Map, &out.Prefab})
    {
        if (!parts->Icon || !parts->Preview || !parts->Name || !parts->Clear || !parts->Pick)
        {
            fixture.Diagnostic = "a field lacks one of its parts";
            return false;
        }
    }
    return true;
}

std::string Describe(const FieldParts& parts)
{
    std::string text = "field " + std::to_string(parts.Field->GetLayoutWidth()) + " x " +
                       std::to_string(parts.Field->GetLayoutHeight());
    text += ", glyph " + std::to_string(parts.Icon->GetLayoutWidth());
    text += ", preview " + std::to_string(parts.Preview->GetLayoutWidth()) + " x " +
            std::to_string(parts.Preview->GetLayoutHeight());
    text += ", name " + std::to_string(parts.Name->GetLayoutWidth());
    text += ", clear " + std::to_string(parts.Clear->GetLayoutWidth());
    text += ", arrow " + std::to_string(parts.Pick->GetLayoutWidth());
    return text;
}

// The room the field's content box leaves the name: the content width, less every other shown part
// and one gap between each two shown parts.
float RoomForTheName(const FieldParts& parts)
{
    const auto& padding = parts.Field->GetResolvedStyle().Layout.Padding;
    const auto& border = parts.Field->GetResolvedStyle().Layout.BorderWidth;
    float room = parts.Field->GetLayoutWidth() - padding.Left - padding.Right - border.Left - border.Right;
    int shown = 0;
    for (const UIElement* part : {parts.Icon, parts.Preview, static_cast<UIElement*>(parts.Name), parts.Clear, parts.Pick})
    {
        if (!IsShown(*part))
            continue;
        ++shown;
        if (part != parts.Name)
            room -= part->GetLayoutWidth();
    }
    return room - kPartGapPx * static_cast<float>(shown - 1);
}

// The arrow, the last part, ends inside the field's box.
void ExpectTheArrowInside(const FieldParts& parts)
{
    EXPECT_LE(parts.Pick->GetLayoutX() + parts.Pick->GetLayoutWidth(),
              parts.Field->GetLayoutX() + parts.Field->GetLayoutWidth() + kEdgeTolerancePx)
        << "the arrow passes the field's edge: " << Describe(parts);
}

// The preview is square, and its edge is the full one or between the glyph's and the full one.
void ExpectThePreviewNeverASliver(const FieldParts& parts)
{
    const float edge = parts.Preview->GetLayoutWidth();
    EXPECT_NEAR(edge, parts.Preview->GetLayoutHeight(), kEdgeTolerancePx) << "not square: " << Describe(parts);
    EXPECT_GE(edge, kGlyphEdgePx - kEdgeTolerancePx) << "a sliver: " << Describe(parts);
    EXPECT_LE(edge, kFullPreviewEdgePx + kEdgeTolerancePx) << Describe(parts);
}

// A field with no type glyph gives the glyph's slot no width and no gap: the name starts where the
// field's content starts.
void ExpectNoEmptyGlyphSlot(const FieldParts& parts)
{
    EXPECT_FALSE(IsShown(*parts.Icon)) << "a slot that draws nothing is shown: " << Describe(parts);
    EXPECT_EQ(parts.Icon->GetLayoutWidth(), 0.0f) << Describe(parts);
    const auto& padding = parts.Field->GetResolvedStyle().Layout.Padding;
    const auto& border = parts.Field->GetResolvedStyle().Layout.BorderWidth;
    EXPECT_NEAR(parts.Name->GetLayoutX(), parts.Field->GetLayoutX() + border.Left + padding.Left, kEdgeTolerancePx)
        << "something takes room before the name: " << Describe(parts);
}

} // namespace

// With room, each row is as it was: the whole preview, a glyph where the type has one, no slot where it
// has none, and the whole name.
TEST(AssetFieldLayout, WithRoomEveryRowShowsItsCueAndTheWholeName)
{
    for (const uint32_t widthPx : {kWideInspectorWidthPx, kStackedRoomyInspectorWidthPx})
    {
        SCOPED_TRACE("Inspector " + std::to_string(widthPx) + " px");
        InspectorLayoutFixture fixture;
        LaidOutRows rows;
        if (!LayOutRows(fixture, widthPx, kTextureName, rows))
            GTEST_SKIP() << fixture.Diagnostic;

        ASSERT_TRUE(IsShown(*rows.Texture.Preview)) << "the texture shows no preview; the test is vacuous";
        EXPECT_FALSE(IsShown(*rows.Texture.Icon)) << "a preview and a glyph: " << Describe(rows.Texture);
        EXPECT_NEAR(rows.Texture.Preview->GetLayoutWidth(), kFullPreviewEdgePx, kEdgeTolerancePx) << Describe(rows.Texture);
        EXPECT_NEAR(rows.Texture.Preview->GetLayoutHeight(), kFullPreviewEdgePx, kEdgeTolerancePx) << Describe(rows.Texture);
        EXPECT_NEAR(rows.Prefab.Icon->GetLayoutWidth(), kGlyphEdgePx, kEdgeTolerancePx) << Describe(rows.Prefab);
        ExpectNoEmptyGlyphSlot(rows.Map);

        const std::vector<std::pair<FieldParts*, const char*>> named = {
            {&rows.Texture, kTextureName}, {&rows.Map, kMapName}, {&rows.Prefab, kPrefabName}};
        for (const auto& [parts, name] : named)
        {
            const float textWidth = fixture.Ui->MeasureTextWidth(*parts->Name, name);
            ASSERT_GT(textWidth, 0.0f) << "the name measured to nothing; the fixture has no font";
            EXPECT_GE(parts->Name->GetLayoutWidth(), textWidth) << name << ": " << Describe(*parts);
            ExpectTheArrowInside(*parts);
        }
    }
}

// Where the field is narrow (at the value column's minimum beside its label, and on its own line in the narrower
// Inspectors a user drags to), the preview gives way to the glyph's size and no further and the row is as short as
// its neighbors; a row with no cue keeps the name's 40 px; every name gets all the room its cue and the buttons leave.
TEST(AssetFieldLayout, ANarrowRowGivesWayInItsStatedOrder)
{
    for (const uint32_t widthPx :
         {kNarrowestSideBySideWidthPx, kStackedNarrowInspectorWidthPx, kStackedNarrowerInspectorWidthPx})
    {
        SCOPED_TRACE("Inspector " + std::to_string(widthPx) + " px");
        InspectorLayoutFixture fixture;
        LaidOutRows rows;
        if (!LayOutRows(fixture, widthPx, kTextureName, rows))
            GTEST_SKIP() << fixture.Diagnostic;

        ExpectThePreviewNeverASliver(rows.Texture);
        EXPECT_LT(rows.Texture.Preview->GetLayoutWidth(), kFullPreviewEdgePx) << Describe(rows.Texture);
        EXPECT_FALSE(IsShown(*rows.Texture.Icon)) << "a preview and a glyph: " << Describe(rows.Texture);
        ExpectNoEmptyGlyphSlot(rows.Map);
        EXPECT_NEAR(rows.Prefab.Icon->GetLayoutWidth(), kGlyphEdgePx, kEdgeTolerancePx) << Describe(rows.Prefab);

        for (const FieldParts* parts : {&rows.Texture, &rows.Map, &rows.Prefab})
        {
            EXPECT_NEAR(parts->Name->GetLayoutWidth(), RoomForTheName(*parts), kEdgeTolerancePx)
                << "the name does not get all the room left: " << Describe(*parts);
            EXPECT_GT(parts->Name->GetLayoutWidth(), 0.0f) << Describe(*parts);
            ExpectTheArrowInside(*parts);
        }
        if (widthPx != kStackedNarrowerInspectorWidthPx)
        {
            const float textWidth = fixture.Ui->MeasureTextWidth(*rows.Map.Name, kMapName);
            ASSERT_GT(textWidth, 0.0f) << "the name measured to nothing; the fixture has no font";
            EXPECT_GE(rows.Map.Name->GetLayoutWidth(), kNameFloorPx) << Describe(rows.Map);
            EXPECT_GE(rows.Map.Name->GetLayoutWidth(), textWidth) << Describe(rows.Map);
        }
        if (rows.Texture.Preview->GetLayoutWidth() <= kGlyphEdgePx + kEdgeTolerancePx)
        {
            EXPECT_NEAR(rows.Texture.Field->GetLayoutHeight(), kShortFieldHeightPx, kEdgeTolerancePx)
                << "the row with the glyph-size preview is taller than its neighbors: " << Describe(rows.Texture);
        }
    }
}

// At the dock's narrowest panel the field cannot hold its buttons, but the preview is still never a
// sliver and no slot that draws nothing takes room.
TEST(AssetFieldLayout, TheNarrowestPanelShowsNoSliverAndNoEmptySlot)
{
    InspectorLayoutFixture fixture;
    LaidOutRows rows;
    if (!LayOutRows(fixture, kNarrowestInspectorWidthPx, kTextureName, rows))
        GTEST_SKIP() << fixture.Diagnostic;

    ExpectThePreviewNeverASliver(rows.Texture);
    ExpectNoEmptyGlyphSlot(rows.Map);
}

// A name longer than its room is cut at the field's edge with an ellipsis: the renderer needs all
// three of the clip, the single line and the ellipsis mode.
TEST(AssetFieldLayout, ALongNameEndsInAnEllipsis)
{
    InspectorLayoutFixture fixture;
    LaidOutRows rows;
    if (!LayOutRows(fixture, kDefaultInspectorWidthPx, kLongTextureName, rows))
        GTEST_SKIP() << fixture.Diagnostic;

    const float textWidth = fixture.Ui->MeasureTextWidth(*rows.Texture.Name, kLongTextureName);
    ASSERT_GT(textWidth, rows.Texture.Name->GetLayoutWidth()) << "the name fits; the test is vacuous";
    EXPECT_NEAR(rows.Texture.Preview->GetLayoutWidth(), kFullPreviewEdgePx, kEdgeTolerancePx)
        << "a long name takes the preview's room: " << Describe(rows.Texture);
    const ResolvedStyle& nameStyle = rows.Texture.Name->GetResolvedStyle();
    EXPECT_NE(nameStyle.Layout.Overflow, Overflow::Visible);
    EXPECT_EQ(nameStyle.Visual.WhiteSpace, WhiteSpace::NoWrap);
    EXPECT_EQ(nameStyle.Visual.TextOverflow, TextOverflowMode::Ellipsis);
}

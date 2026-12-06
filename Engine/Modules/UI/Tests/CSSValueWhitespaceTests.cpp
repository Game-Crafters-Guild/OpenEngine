#include <gtest/gtest.h>

#include "Logger/CallbackSink.h"
#include "Logger/Logger.h"
#include "Types/StringId.h"
#include "UI/Parsers/CSSParser.h"
#include "UI/StyleProperties.h"
#include "UI/UIElement.h"

#include <algorithm>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

// A declaration value gets white space at an end when a custom value that holds it is read through var(), and a
// part of a value gets it from the separators around it. Each test holds what one parser reads from such text, or
// from a function name, a marker or a unit written in capitals.

using namespace GameEngine;
using namespace GameEngine::UIParsing;

namespace
{

// The style of #e when its sheet sets `property` to `baseline` (when not empty) and then to var(--value), with the
// custom value `value` set on the element as written. A value that the parser refuses leaves the baseline standing.
ResolvedStyle StyleWithCustomValue(std::string_view property, std::string_view baseline, std::string value)
{
    std::string css = "#e { ";
    if (!baseline.empty())
        css += std::string(property) + ": " + std::string(baseline) + "; ";
    css += std::string(property) + ": var(--value); }";
    Stylesheet sheet{};
    EXPECT_TRUE(CSSParser::ParseStylesFromString(css, sheet)) << css;
    UIElement element;
    element.SetId("e");
    element.Style().SetCustom(HashStringId("--value"), std::move(value));
    return CSSParser::ComputeStyleFor(element, sheet, ElementState{});
}

// The overrides that the inline style `declarations` sets.
StyleDeclaration InlineOverrides(std::string_view declarations)
{
    StyleDeclaration overrides;
    CSSParser::ParseInlineStyleToOverrides(declarations, overrides);
    return overrides;
}

// The custom value --value of an element with no sheet, read as text after var() resolution. The element also holds
// --color: #112233.
std::optional<std::string> CustomStringOf(std::string value)
{
    UIElement element;
    element.Style().SetCustom(HashStringId("--color"), "#112233");
    element.Style().SetCustom(HashStringId("--value"), std::move(value));
    return CSSParser::ComputeStyleFor(element, Stylesheet{}, ElementState{}).GetCustomString(HashStringId("--value"));
}

// The warnings logged while #e computes its style with the custom value `value` on `property`.
std::vector<std::string> WarningsWithCustomValue(std::string_view property, std::string value)
{
    Logger::Log::Initialize({});
    auto sink = std::make_unique<Logger::CallbackSink>();
    Logger::CallbackSink* sinkPtr = sink.get();
    auto warnings = std::make_shared<std::vector<std::string>>();
    const std::uint64_t callbackId = sinkPtr->RegisterCallback(
        [warnings](const Logger::LogMessage& message) { warnings->emplace_back(message.Message.c_str()); });
    Logger::Log::AddSink(std::move(sink));
    StyleWithCustomValue(property, {}, std::move(value));
    Logger::Log::Flush();
    sinkPtr->UnregisterCallback(callbackId);
    return *warnings;
}

bool AnyContains(const std::vector<std::string>& texts, std::string_view part)
{
    return std::any_of(texts.begin(), texts.end(),
                       [part](const std::string& text) { return text.find(part) != std::string::npos; });
}

} // namespace

// --- the declaration text: a sheet, an inline style, var() ----------------------------------------------------

TEST(CSSValueWhitespaceTests, SheetValueAfterTheColonReadsAsTheKeyword)
{
    Stylesheet sheet{};
    ASSERT_TRUE(CSSParser::ParseStylesFromString("#e { display: none; }", sheet));
    UIElement element;
    element.SetId("e");
    EXPECT_EQ(CSSParser::ComputeStyleFor(element, sheet, ElementState{}).Layout.DisplayMode, DisplayMode::None);
}

TEST(CSSValueWhitespaceTests, InlineNameWithSpaceBeforeTheColonIsKnown)
{
    EXPECT_EQ(InlineOverrides("color : #112233").Get(Style::Color), std::optional<uint32_t>(0xFF112233u));
}

TEST(CSSValueWhitespaceTests, InlineValueAfterTheColonReadsAsTheKeyword)
{
    EXPECT_EQ(InlineOverrides("display: none").Get(Style::Display), std::optional<DisplayMode>(DisplayMode::None));
}

TEST(CSSValueWhitespaceTests, VarNameWithSpaceBeforeTheCommaFindsTheVariable)
{
    EXPECT_EQ(CustomStringOf("var(--color , #000000)"), std::optional<std::string>("#112233"));
}

TEST(CSSValueWhitespaceTests, VarFallbackAfterTheCommaLosesItsSpace)
{
    EXPECT_EQ(CustomStringOf("var(--missing, abc)"), std::optional<std::string>("abc"));
}

TEST(CSSValueWhitespaceTests, VarCallInCapitalsResolves)
{
    EXPECT_EQ(CustomStringOf("VAR(--color)"), std::optional<std::string>("#112233"));
}

TEST(CSSValueWhitespaceTests, InlineImportantMarkerInCapitalsIsStripped)
{
    EXPECT_EQ(InlineOverrides("display: none !IMPORTANT").Get(Style::Display),
              std::optional<DisplayMode>(DisplayMode::None));
}

TEST(CSSValueWhitespaceTests, PaddedCssWideKeywordInheritsTheParentColor)
{
    Stylesheet sheet{};
    ASSERT_TRUE(CSSParser::ParseStylesFromString("#parent { color: #112233; } #e { color: var(--value); }", sheet));
    UIElement parent;
    parent.SetId("parent");
    const ResolvedStyle parentStyle = CSSParser::ComputeStyleFor(parent, sheet, ElementState{});
    UIElement element;
    element.SetId("e");
    element.Style().SetCustom(HashStringId("--value"), "  inherit  ");
    const ResolvedStyle style =
        CSSParser::ComputeStyleFor(element, std::vector<const Stylesheet*>{&sheet}, ElementState{}, &parentStyle);
    EXPECT_EQ(style.Visual.Color, 0xFF112233u);
}

// --- colors and numbers -------------------------------------------------------------------------------------------

TEST(CSSValueWhitespaceTests, RgbChannelWithSpaceBeforeItsCommaReads)
{
    EXPECT_EQ(StyleWithCustomValue("color", {}, "rgb(10 ,20,30)").Visual.Color, 0xFF0A141Eu);
}

TEST(CSSValueWhitespaceTests, RgbLastChannelWithSpaceBeforeTheParenthesisReads)
{
    EXPECT_EQ(StyleWithCustomValue("color", {}, "rgb(10,20,30 )").Visual.Color, 0xFF0A141Eu);
}

TEST(CSSValueWhitespaceTests, NumberWithASpacedViewportUnitIsRefused)
{
    EXPECT_FLOAT_EQ(StyleWithCustomValue("outline-offset", "7px", "3 vw").Visual.OutlineOffset, 7.0f);
}

// --- lengths ------------------------------------------------------------------------------------------------------

TEST(CSSValueWhitespaceTests, PaddedNegativeMathSizeClampsToZero)
{
    const StyleLength width = StyleWithCustomValue("width", "40px", "  calc(0px - 5px)  ").Layout.Width;
    EXPECT_TRUE(width.IsPx());
    EXPECT_FLOAT_EQ(width.Value, 0.0f);
}

TEST(CSSValueWhitespaceTests, PaddedNoneMaxWidthIsUnconstrained)
{
    EXPECT_TRUE(StyleWithCustomValue("max-width", "10px", "  none  ").Layout.MaxWidth.IsAuto());
}

TEST(CSSValueWhitespaceTests, SizeWithAViewportUnitInCapitalsKeepsTheUnit)
{
    const StyleLength width = StyleWithCustomValue("width", "40px", "3VW").Layout.Width;
    EXPECT_EQ(width.Unit, StyleLength::UnitType::Vw);
    EXPECT_FLOAT_EQ(width.Value, 3.0f);
}

TEST(CSSValueWhitespaceTests, LineHeightWithAUnitInCapitalsStaysPixels)
{
    EXPECT_FLOAT_EQ(StyleWithCustomValue("line-height", {}, "2PX").Visual.LineHeight, 2.0f);
}

TEST(CSSValueWhitespaceTests, AnUnclosedLastTokenKeepsItsViewportUnitPastTrailingSpace)
{
    EXPECT_EQ(StyleWithCustomValue("background-size", "cover", "calc(5vw  ").Visual.BackgroundImage.SizeMode,
              BackgroundSizeMode::Cover);
}

// --- keywords -----------------------------------------------------------------------------------------------------

TEST(CSSValueWhitespaceTests, PaddedPointerEventsNone)
{
    EXPECT_FALSE(StyleWithCustomValue("pointer-events", {}, "  none  ").Visual.PointerEvents);
}

TEST(CSSValueWhitespaceTests, PaddedOverflowHidden)
{
    EXPECT_EQ(StyleWithCustomValue("overflow", {}, "  hidden  ").Layout.Overflow, Overflow::Hidden);
}

TEST(CSSValueWhitespaceTests, PaddedOverflowXClip)
{
    EXPECT_EQ(StyleWithCustomValue("overflow-x", {}, "  clip  ").Layout.OverflowX, Overflow::Hidden);
}

TEST(CSSValueWhitespaceTests, PaddedBorderStyleDashed)
{
    EXPECT_EQ(StyleWithCustomValue("border-style", {}, "  dashed  ").Visual.BorderStyle, BorderStyle::Dashed);
}

TEST(CSSValueWhitespaceTests, PaddedOutlineStyleNone)
{
    EXPECT_EQ(StyleWithCustomValue("outline-style", "solid", "  none  ").Visual.OutlineStyle, BorderStyle::None);
}

TEST(CSSValueWhitespaceTests, PaddedOutlineWidthThick)
{
    EXPECT_FLOAT_EQ(StyleWithCustomValue("outline-width", {}, "  thick  ").Visual.OutlineWidth, kThickLineWidthPx);
}

TEST(CSSValueWhitespaceTests, PaddedCursorPointer)
{
    EXPECT_EQ(StyleWithCustomValue("cursor", {}, "  pointer  ").Visual.Cursor, CursorStyle::Pointer);
}

TEST(CSSValueWhitespaceTests, PaddedTextAlignCenter)
{
    EXPECT_EQ(StyleWithCustomValue("text-align", {}, "  center  ").Visual.TextAlign, TextAlign::Center);
}

TEST(CSSValueWhitespaceTests, PaddedWordBreakBreakAll)
{
    EXPECT_EQ(StyleWithCustomValue("word-break", {}, "  break-all  ").Visual.WordBreak, WordBreak::BreakAll);
}

TEST(CSSValueWhitespaceTests, PaddedOverflowWrapAnywhere)
{
    EXPECT_EQ(StyleWithCustomValue("overflow-wrap", {}, "  anywhere  ").Visual.OverflowWrap, OverflowWrap::BreakWord);
}

TEST(CSSValueWhitespaceTests, PaddedWhiteSpaceNowrap)
{
    EXPECT_EQ(StyleWithCustomValue("white-space", {}, "  nowrap  ").Visual.WhiteSpace, WhiteSpace::NoWrap);
}

TEST(CSSValueWhitespaceTests, PaddedTextOverflowEllipsis)
{
    EXPECT_EQ(StyleWithCustomValue("text-overflow", {}, "  ellipsis  ").Visual.TextOverflow,
              TextOverflowMode::Ellipsis);
}

TEST(CSSValueWhitespaceTests, PaddedLineHeightNormal)
{
    EXPECT_FLOAT_EQ(StyleWithCustomValue("line-height", "20px", "  normal  ").Visual.LineHeight, 0.0f);
}

TEST(CSSValueWhitespaceTests, PaddedLetterSpacingNormal)
{
    EXPECT_FLOAT_EQ(StyleWithCustomValue("letter-spacing", "2px", "  normal  ").Visual.LetterSpacing, 0.0f);
}

TEST(CSSValueWhitespaceTests, PaddedFontFamilyNamesLoseTheirSpaces)
{
    const ResolvedStyle style = StyleWithCustomValue("font-family", {}, "  Roboto ,  \"Noto Sans\"  ");
    ASSERT_NE(style.Visual.FontFamily, nullptr);
    EXPECT_EQ(*style.Visual.FontFamily, (std::vector<std::string>{"Roboto", "Noto Sans"}));
}

TEST(CSSValueWhitespaceTests, PaddedFontWeightBold)
{
    EXPECT_EQ(StyleWithCustomValue("font-weight", {}, "  bold  ").Visual.FontWeight, 700);
}

TEST(CSSValueWhitespaceTests, PaddedFontStyleItalic)
{
    EXPECT_EQ(StyleWithCustomValue("font-style", {}, "  italic  ").Visual.FontStyle, FontStyle::Italic);
}

TEST(CSSValueWhitespaceTests, PaddedFontVariantSmallCaps)
{
    EXPECT_EQ(StyleWithCustomValue("font-variant", {}, "  small-caps  ").Visual.FontVariant, FontVariant::SmallCaps);
}

TEST(CSSValueWhitespaceTests, PaddedAlignItemsCenter)
{
    EXPECT_EQ(StyleWithCustomValue("align-items", {}, "  center  ").Layout.AlignItems, AlignItems::Center);
}

TEST(CSSValueWhitespaceTests, PaddedAlignSelfAuto)
{
    EXPECT_EQ(StyleWithCustomValue("align-self", "center", "  auto  ").Layout.AlignSelf, AlignItems::Auto);
}

TEST(CSSValueWhitespaceTests, PaddedPositionAbsolute)
{
    EXPECT_EQ(StyleWithCustomValue("position", {}, "  absolute  ").Layout.PositionType, PositionType::Absolute);
}

TEST(CSSValueWhitespaceTests, PaddedBackgroundRepeatX)
{
    EXPECT_EQ(StyleWithCustomValue("background-repeat", {}, "  repeat-x  ").Visual.BackgroundImage.Repeat,
              BackgroundRepeat::RepeatX);
}

TEST(CSSValueWhitespaceTests, PaddedTransformNoneClearsAnEarlierTransform)
{
    EXPECT_TRUE(StyleWithCustomValue("transform", "rotate(10deg)", "  none  ").Visual.Transform.IsNone());
}

TEST(CSSValueWhitespaceTests, PaddedTextShadowNoneClearsAnEarlierShadow)
{
    const UI::TextEffects effects =
        StyleWithCustomValue("text-shadow", "4px 5px 2px #102030", "  none  ").Visual.TextEffects;
    EXPECT_EQ(effects.ShadowColor, 0u);
    EXPECT_FLOAT_EQ(effects.ShadowOffsetX, 0.0f);
}

TEST(CSSValueWhitespaceTests, PaddedTextGlowNoneClearsAnEarlierGlow)
{
    const UI::TextEffects effects = StyleWithCustomValue("text-glow", "3px #102030", "  none  ").Visual.TextEffects;
    EXPECT_EQ(effects.GlowColor, 0u);
    EXPECT_FLOAT_EQ(effects.GlowRadius, 0.0f);
}

TEST(CSSValueWhitespaceTests, PaddedTransitionNoneHasNoEntry)
{
    EXPECT_TRUE(StyleWithCustomValue("transition", {}, "  none  ").Transitions.IsEmpty());
}

TEST(CSSValueWhitespaceTests, PaddedFlexNoneClearsAnEarlierGrow)
{
    EXPECT_FLOAT_EQ(StyleWithCustomValue("flex", "2", "  none  ").Layout.FlexGrow, 0.0f);
}

// --- background-image ---------------------------------------------------------------------------------------------

TEST(CSSValueWhitespaceTests, PaddedBackgroundImageNoneNamesNoImage)
{
    EXPECT_EQ(StyleWithCustomValue("background-image", {}, "  none  ").Visual.BackgroundImage.Source.Kind,
              BackgroundImageSource::SourceKind::None);
}

TEST(CSSValueWhitespaceTests, EngineResourceNameLosesTheSpacesInsideItsParentheses)
{
    const BackgroundImageSource source =
        StyleWithCustomValue("background-image", {}, "engine( atlas )").Visual.BackgroundImage.Source;
    EXPECT_EQ(source.Kind, BackgroundImageSource::SourceKind::ResourceName);
    EXPECT_EQ(source.Value, "atlas");
}

TEST(CSSValueWhitespaceTests, QuotedUrlInsideSpacedParenthesesLosesItsQuotes)
{
    const BackgroundImageSource source =
        StyleWithCustomValue("background-image", {}, "url( \"a.png\" )").Visual.BackgroundImage.Source;
    EXPECT_EQ(source.Kind, BackgroundImageSource::SourceKind::Path);
    EXPECT_EQ(source.Value, "a.png");
}

TEST(CSSValueWhitespaceTests, SpaceBeforeAnAtAliasKeepsTheAlias)
{
    const BackgroundImageSource source =
        StyleWithCustomValue("background-image", {}, "url(\" @editor/icons/a.png\")").Visual.BackgroundImage.Source;
    EXPECT_EQ(source.SourceAlias, "editor");
    EXPECT_EQ(source.Value, "icons/a.png");
}

TEST(CSSValueWhitespaceTests, SpaceAfterAnAtAliasSlashDoesNotHideARootedPath)
{
    const BackgroundImageSource source =
        StyleWithCustomValue("background-image", {}, "url(\"@editor/ /icons/a.png\")").Visual.BackgroundImage.Source;
    EXPECT_EQ(source.SourceAlias, "editor");
    EXPECT_EQ(source.Value, "icons/a.png");
}

TEST(CSSValueWhitespaceTests, SpaceAfterAColonAliasDoesNotHideARootedPath)
{
    const BackgroundImageSource source =
        StyleWithCustomValue("background-image", {}, "url(\"editor: /icons/a.png\")").Visual.BackgroundImage.Source;
    EXPECT_EQ(source.SourceAlias, "editor");
    EXPECT_EQ(source.Value, "icons/a.png");
}

TEST(CSSValueWhitespaceTests, SpaceAfterTheGuidPrefixStillReadsTheGuid)
{
    const BackgroundImageSource source =
        StyleWithCustomValue("background-image", {}, "url(\"guid: 00000000-0000-0000-0000-000000000001\")")
            .Visual.BackgroundImage.Source;
    EXPECT_EQ(source.Kind, BackgroundImageSource::SourceKind::Guid);
    EXPECT_FALSE(source.Guid.IsNull());
}

// --- warnings that quote the declaration --------------------------------------------------------------------------

TEST(CSSValueWhitespaceTests, IgnoredTextEffectWarningQuotesTheTrimmedValue)
{
    EXPECT_TRUE(AnyContains(WarningsWithCustomValue("text-shadow", "  2px bogus  "),
                            "'text-shadow: 2px bogus' is ignored"));
}

TEST(CSSValueWhitespaceTests, PerSideBorderStyleWarningQuotesTheTrimmedValue)
{
    EXPECT_TRUE(AnyContains(WarningsWithCustomValue("border-top", "  1px dashed red  "),
                            "'border-top: 1px dashed red' paints"));
}

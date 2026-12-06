// Tests for UIManager font-family resolver integration.
// Verifies that missing font families trigger a host callback once (deduped),
// and that async completion installs a FontAtlas and becomes visible to style resolution.

#include "RobotoTestFont.h"
#include "TestTempDir.h"
#include "UIRgTestHarness.h"

#include "Rendering/Core/Device.h"
#include "Types/FlatMap.h"
#include "UI/Parsers/CSSParser.h"
#include "UI/Parsers/XMLParser.h"
#include "UI/Registration/ElementRegistration.h"
#include "UI/UIManager.h"
#include "UI/UIPrimitive.h"

#include <cmath>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include <gtest/gtest.h>

using namespace GameEngine;
using namespace GameEngine::Rendering;
using namespace GameEngine::UIParsing;

namespace
{

static std::vector<uint8_t> LoadRobotoBytes()
{
    return UITesting::LoadStagedFontBytes("Roboto-Regular.ttf");
}

static std::vector<uint8_t> LoadRobotoMonoBytes()
{
    return UITesting::LoadStagedFontBytes("RobotoMono-Regular.ttf");
}
} // namespace

TEST(UIFontLoadingTests, RequestsFamilyOnceAndAppliesOnCompletion)
{
    auto* device = SharedHeadlessDevice();
    if (!device)
        GTEST_SKIP() << "Device init failed";

    UiRgHarness harness(device);
    UIRegistration::RegisterBuiltInControls();

    // Minimal layout with a label so geometry generation attempts to resolve font-family.
    const std::string xml = R"(<uielement id='root'>
        <Label id='lbl' text='Hello' />
    </uielement>)";

    std::unique_ptr<UIElement> root;
    ASSERT_TRUE(XMLParser::ParseLayoutFromString(xml, root));

    UIManager ui(device);
    ui.SetRoot(std::move(root));

    // Style: explicitly request Roboto so the family resolver is exercised.
    const TestUtils::ScopedTempDir cssDirectory(TestUtils::MakeUniqueTempDirectory("ui_font_loading_resolver"));
    const std::filesystem::path cssPath = cssDirectory.Path() / "style.css";
    {
        std::ofstream cssFile(cssPath);
        cssFile << R"(
#root { display: flex; width: 200px; height: 60px; }
#lbl { font-size: 14px; font-family: "Roboto", sans-serif; }
)";
    }
    ASSERT_TRUE(ui.AttachStyleFromFile(cssPath.string()));

    int calls = 0;
    FlatMap<std::string, int> callsByFamily;
    std::mutex callsMutex;
    UIManager::FontResolveCallback pending;
    std::string pendingFamily;

    ui.SetFontResolver([&](const std::string& family,
                           int /*weight*/,
                           FontStyle /*style*/,
                           FontVariant /*variant*/,
                           UIManager::FontResolveCallback onReady)
                       {
                           ++calls;
                           std::lock_guard<std::mutex> lock(callsMutex);
                           ++callsByFamily.GetOrInsert(family);
                           pending = std::move(onReady);
                           pendingFamily = family;
                       });

    // First update should request missing families (deduped per family within the frame).
    ui.Update(0.0f, /*interactive=*/true);
    EXPECT_FALSE(pendingFamily.empty());

    // Second update (still in-flight) must not request any family again.
    ui.Update(0.0f, /*interactive=*/true);
    for (const auto& entry : callsByFamily)
    {
        EXPECT_EQ(entry.second, 1) << "Family '" << entry.first << "' was requested more than once";
    }

    // While the font is still unresolved, layout must not collapse to 0 height.
    // This prevents overlap/stacking during async font resolution.
    UIElement* rootElement = ui.GetRootElement();
    ASSERT_NE(rootElement, nullptr);
    UIElement* labelElement = rootElement->FindById("lbl"_sid);
    ASSERT_NE(labelElement, nullptr);
    EXPECT_GT(labelElement->GetLayoutHeight(), 0.0f);

    // Complete the request with real font bytes. A missing staged font is a
    // broken build, not a capability this machine lacks, so it FAILS: skipping
    // here is indistinguishable from passing.
    auto robotoBytes = LoadRobotoBytes();
    ASSERT_FALSE(robotoBytes.empty())
        << "staged Roboto-Regular.ttf not found at " << UITesting::StagedFontPath("Roboto-Regular.ttf")
        << " — the build did not stage it beside the test executable";

    UIManager::FontResolveCallback completion;
    {
        std::lock_guard<std::mutex> lock(callsMutex);
        completion = std::move(pending);
    }
    ASSERT_TRUE((bool)completion);

    UIManager::FontResolveResult result{};
    result.Bytes = std::move(robotoBytes);
    result.DebugName = "UIFontLoadingTests.Roboto-Regular";
    completion(std::move(result));

    // The completion is marshaled via the UI dispatcher; drain and update so the atlas is installed.
    ui.DrainDeferredActionsOnce();
    ui.Update(0.0f, /*interactive=*/true);

    ResolvedStyle style{};
    style.Visual.FontFamily = std::make_shared<const std::vector<std::string>>(std::vector<std::string>{"Roboto"});
    EXPECT_NE(ui.ResolveFontForStyle(style), nullptr);
}

TEST(UIFontLoadingTests, PassesWeightAndStyleToResolver)
{
    auto* device = SharedHeadlessDevice();
    if (!device)
        GTEST_SKIP() << "Device init failed";

    UiRgHarness harness(device);
    UIRegistration::RegisterBuiltInControls();

    const std::string xml = R"(<uielement id='root'>
        <Label id='lbl' text='Hello' />
    </uielement>)";

    std::unique_ptr<UIElement> root;
    ASSERT_TRUE(XMLParser::ParseLayoutFromString(xml, root));

    UIManager ui(device);
    ui.SetRoot(std::move(root));

    const TestUtils::ScopedTempDir cssDirectory(TestUtils::MakeUniqueTempDirectory("ui_font_loading_weight_style"));
    const std::filesystem::path cssPath = cssDirectory.Path() / "style.css";
    {
        std::ofstream cssFile(cssPath);
        cssFile << R"(
#root { display: flex; width: 200px; height: 60px; }
#lbl { font-size: 14px; font-family: "Roboto"; font-weight: 700; font-style: italic; }
)";
    }
    ASSERT_TRUE(ui.AttachStyleFromFile(cssPath.string()));

    int seenWeight = 0;
    FontStyle seenStyle = FontStyle::Normal;
    FontVariant seenVariant = FontVariant::Normal;
    UIManager::FontResolveCallback pending;

    ui.SetFontResolver([&](const std::string&,
                           int weight,
                           FontStyle style,
                           FontVariant variant,
                           UIManager::FontResolveCallback onReady)
                       {
                           seenWeight = weight;
                           seenStyle = style;
                           seenVariant = variant;
                           pending = std::move(onReady);
                       });

    ui.Update(0.0f, /*interactive=*/true);

    EXPECT_EQ(seenWeight, 700);
    EXPECT_EQ(seenStyle, FontStyle::Italic);
    EXPECT_EQ(seenVariant, FontVariant::Normal);

    auto robotoBytes = LoadRobotoBytes();
    ASSERT_FALSE(robotoBytes.empty())
        << "staged Roboto-Regular.ttf not found at " << UITesting::StagedFontPath("Roboto-Regular.ttf")
        << " — the build did not stage it beside the test executable";

    ASSERT_TRUE((bool)pending);
    UIManager::FontResolveResult result{};
    result.Bytes = std::move(robotoBytes);
    result.DebugName = "UIFontLoadingTests.Roboto-Regular";
    pending(std::move(result));

    ui.DrainDeferredActionsOnce();
    ui.Update(0.0f, /*interactive=*/true);

    ResolvedStyle boldItalicStyle{};
    boldItalicStyle.Visual.FontFamily = std::make_shared<const std::vector<std::string>>(std::vector<std::string>{"Roboto"});
    boldItalicStyle.Visual.FontWeight = 700;
    boldItalicStyle.Visual.FontStyle = FontStyle::Italic;
    EXPECT_NE(ui.ResolveFontForStyle(boldItalicStyle), nullptr);
}

TEST(UIFontLoadingTests, PendingFamilyUsesExplicitDefaultInsteadOfArbitraryLoadedAtlas)
{
    auto* dev = SharedHeadlessDevice();
    if (!dev)
        GTEST_SKIP() << "Device init failed";

    UIManager ui(dev);

    auto robotoBytes = LoadRobotoBytes();
    auto monoBytes = LoadRobotoMonoBytes();
    ASSERT_FALSE(robotoBytes.empty())
        << "staged Roboto-Regular.ttf not found at " << UITesting::StagedFontPath("Roboto-Regular.ttf")
        << " — the build did not stage it beside the test executable";
    ASSERT_FALSE(monoBytes.empty())
        << "staged RobotoMono-Regular.ttf not found at "
        << UITesting::StagedFontPath("RobotoMono-Regular.ttf")
        << " — the build did not stage it beside the test executable";

    ASSERT_TRUE(ui.SetDefaultFontBytes(robotoBytes));
    Rendering::Text::FontAtlas* defaultAtlas = ui.GetDefaultFontAtlas();
    ASSERT_NE(defaultAtlas, nullptr);

    UIManager::FontResolveCallback pendingRoboto;
    ui.SetFontResolver([&](const std::string& family,
                           int,
                           FontStyle,
                           FontVariant,
                           UIManager::FontResolveCallback onReady)
                       {
                           if (family == "Roboto Mono")
                           {
                               UIManager::FontResolveResult res{};
                               res.Bytes = monoBytes;
                               res.DebugName = "UIFontLoadingTests.RobotoMono-Regular";
                               onReady(std::move(res));
                               return;
                           }

                           if (family == "Roboto")
                           {
                               pendingRoboto = std::move(onReady);
                               return;
                           }

                           onReady(UIManager::FontResolveResult{});
                       });

    ui.RequestFontFamily("Roboto Mono");
    ui.DrainDeferredActionsOnce();

    ResolvedStyle style{};
    style.Visual.FontFamily = std::make_shared<const std::vector<std::string>>(std::vector<std::string>{"Roboto"});
    style.Visual.FontWeight = 600;

    EXPECT_EQ(ui.ResolveFontForStyle(style), defaultAtlas);
    EXPECT_TRUE((bool)pendingRoboto);
}

TEST(UIFontLoadingTests, LateCompletionOfCancelledRequestKeepsTheReplacementRequest)
{
    auto* device = SharedHeadlessDevice();
    if (!device)
        GTEST_SKIP() << "Device init failed";

    UIManager ui(device);

    UIManager::FontResolveCallback cancelled;
    ui.SetFontResolver([&cancelled](const std::string&, int, FontStyle, FontVariant,
                                    UIManager::FontResolveCallback onReady) { cancelled = std::move(onReady); });
    ui.RequestFontFamily("Roboto");
    ASSERT_TRUE(static_cast<bool>(cancelled));

    // A new resolver cancels the pending request; the next request for the family is the replacement.
    int replacementCalls = 0;
    UIManager::FontResolveCallback replacement;
    ui.SetFontResolver([&replacementCalls, &replacement](const std::string&, int, FontStyle, FontVariant,
                                                         UIManager::FontResolveCallback onReady)
                       {
                           ++replacementCalls;
                           replacement = std::move(onReady);
                       });
    ui.RequestFontFamily("Roboto");
    ASSERT_EQ(replacementCalls, 1);

    cancelled(UIManager::FontResolveResult{});
    ui.DrainDeferredActionsOnce();
    ui.RequestFontFamily("Roboto");
    EXPECT_EQ(replacementCalls, 1) << "the late completion of the cancelled request cleared the replacement request";

    auto robotoBytes = LoadRobotoBytes();
    ASSERT_FALSE(robotoBytes.empty())
        << "staged Roboto-Regular.ttf not found at " << UITesting::StagedFontPath("Roboto-Regular.ttf")
        << " — the build did not stage it beside the test executable";
    ASSERT_TRUE(static_cast<bool>(replacement));
    UIManager::FontResolveResult resolved{};
    resolved.Bytes = std::move(robotoBytes);
    replacement(std::move(resolved));
    ui.DrainDeferredActionsOnce();

    ResolvedStyle style{};
    style.Visual.FontFamily = std::make_shared<const std::vector<std::string>>(std::vector<std::string>{"Roboto"});
    EXPECT_NE(ui.ResolveFontForStyle(style), nullptr);
}

TEST(UIFontLoadingTests, FamilyNamesThatDifferInQuotesCaseOrSpacingShareOneRequest)
{
    auto* device = SharedHeadlessDevice();
    if (!device)
        GTEST_SKIP() << "Device init failed";

    UIManager ui(device);
    int resolverCalls = 0;
    ui.SetFontResolver([&resolverCalls](const std::string&, int, FontStyle, FontVariant,
                                        UIManager::FontResolveCallback) { ++resolverCalls; });

    ui.RequestFontFamily("Roboto  Mono");
    ui.RequestFontFamily("  'roboto mono'  ");
    ui.RequestFontFamily("\"ROBOTO\tMONO\"");
    EXPECT_EQ(resolverCalls, 1) << "the three names make one font family key";
}

namespace
{
enum class FontUpdateMode
{
    Idle,
    Pointer,
    Passive,
};

class UIFontRemeasureTests : public ::testing::TestWithParam<FontUpdateMode>
{
protected:
    void SetUp() override
    {
        auto* device = SharedHeadlessDevice();
        if (!device)
            GTEST_SKIP() << "Device init failed";
        m_Render = std::make_unique<UiRgHarness>(device);
        m_Ui = std::make_unique<UIManager>(device);
        std::unique_ptr<UIElement> root;
        ASSERT_TRUE(XMLParser::ParseLayoutFromString(
            "<UIElement id='root'><Label id='text' text='inline code'/><Label id='suffix' text='.'/></UIElement>",
            root));
        m_Ui->SetRoot(std::move(root));
        Stylesheet sheet{};
        ASSERT_TRUE(CSSParser::ParseStylesFromString(
            "#root { width: 500px; height: 100px; flex-direction: row; align-items: flex-start; }"
            "Label { font-size: 18px; flex-shrink: 0; }", sheet));
        m_Ui->AddStylesheet(std::make_shared<const Stylesheet>(std::move(sheet)));
        auto regular = LoadRobotoBytes();
        ASSERT_FALSE(regular.empty()) << UITesting::StagedFontPath("Roboto-Regular.ttf");
        ASSERT_TRUE(m_Ui->SetDefaultFontBytes(regular));
        m_MonoBytes = LoadRobotoMonoBytes();
        ASSERT_FALSE(m_MonoBytes.empty()) << UITesting::StagedFontPath("RobotoMono-Regular.ttf");
        m_Mono = UITesting::LoadStagedFontAtlas("RobotoMono-Regular.ttf");
        ASSERT_NE(m_Mono, nullptr);
        m_Text = m_Ui->GetRootElement()->FindById("text"_sid);
        m_Suffix = m_Ui->GetRootElement()->FindById("suffix"_sid);
        ASSERT_NE(m_Text, nullptr);
        ASSERT_NE(m_Suffix, nullptr);
        m_Ui->SetUpdateProfilingEnabled(true);
    }

    void Update()
    {
        if (GetParam() == FontUpdateMode::Pointer)
            m_Ui->OnMouseMove(++m_PointerX, 80.0f);
        m_Ui->Update(0.016f, GetParam() != FontUpdateMode::Passive);
        DriveUiRender(*m_Ui, *m_Render);
    }

    void Settle()
    {
        for (int frame = 0; frame < 4; ++frame)
            Update();
    }

    void ExpectMonoLayout()
    {
        const float width = m_Mono->MeasureUtf8("inline code", 18.0f).width;
        EXPECT_NEAR(m_Text->GetLayoutWidth(), width, 0.05f);
        EXPECT_NEAR(m_Suffix->GetLayoutX(), m_Text->GetLayoutX() + width, 0.05f)
            << "the following punctuation must move with the new font advance";
    }

    void ExpectFontRepaint(const UI::UIPrimitive& fallback)
    {
        const auto* painted = m_Ui->PeekPrimitiveForTesting(*m_Text, 0);
        ASSERT_NE(painted, nullptr);
        const UI::UIPrimitive actual = *painted;
        m_Text->MarkDirty(UIElement::VisualDirty);
        Update();
        const auto* refreshed = m_Ui->PeekPrimitiveForTesting(*m_Text, 0);
        ASSERT_NE(refreshed, nullptr);
        EXPECT_NE(fallback.TextureIndex, refreshed->TextureIndex);
        EXPECT_EQ(actual.TextureIndex, refreshed->TextureIndex)
            << "font completion must repaint even when the label rectangle does not change";
        EXPECT_FLOAT_EQ(actual.X, refreshed->X);
        EXPECT_FLOAT_EQ(actual.Y, refreshed->Y);
        EXPECT_FLOAT_EQ(actual.W, refreshed->W);
        EXPECT_FLOAT_EQ(actual.H, refreshed->H);
        EXPECT_FLOAT_EQ(m_Text->GetLayoutWidth(), 200.0f);
        EXPECT_FLOAT_EQ(m_Text->GetLayoutHeight(), 40.0f);
    }

    SharedDeviceReleaseRetirement m_Retirement;
    std::unique_ptr<UiRgHarness> m_Render;
    std::unique_ptr<UIManager> m_Ui;
    std::unique_ptr<Text::FontAtlas> m_Mono;
    std::vector<uint8_t> m_MonoBytes;
    UIElement* m_Text = nullptr;
    UIElement* m_Suffix = nullptr;
    float m_PointerX = 0.0f;
};
} // namespace

TEST_P(UIFontRemeasureTests, AsyncFamilyRemeasuresCleanTextWhileAnotherRequestIsPending)
{
    Stylesheet sheet{};
    ASSERT_TRUE(CSSParser::ParseStylesFromString("#text { font-family: 'Delayed Mono'; }", sheet));
    m_Ui->AddStylesheet(std::make_shared<const Stylesheet>(std::move(sheet)));
    UIManager::FontResolveCallback pending;
    m_Ui->SetFontResolver([&pending](const std::string& family, int, FontStyle, FontVariant,
                                   UIManager::FontResolveCallback ready)
    {
        if (family == "Delayed Mono")
            pending = std::move(ready);
    });
    m_Ui->RequestFontFamily("Still Pending");
    Settle();
    ASSERT_TRUE(static_cast<bool>(pending));
    const float fallbackWidth = m_Text->GetLayoutWidth();
    ASSERT_GT(std::abs(fallbackWidth - m_Mono->MeasureUtf8("inline code", 18.0f).width), 1.0f);
    UIManager::FontResolveResult resolved{};
    resolved.Bytes = m_MonoBytes;
    pending(std::move(resolved));
    Update();
    ExpectMonoLayout();

    Settle();
    ExpectMonoLayout();
    if (GetParam() != FontUpdateMode::Pointer)
    {
        UIManager::UpdateProfileFrame profile{};
        ASSERT_TRUE(m_Ui->GetLastUpdateProfileFrame(profile));
        EXPECT_EQ(profile.IdleFrame, 1u) << "an unresolved request alone must not keep rebuilding layout";
    }
}

TEST_P(UIFontRemeasureTests, ReplacingDefaultFontRemeasuresCleanText)
{
    Settle();
    const float fallbackWidth = m_Text->GetLayoutWidth();
    ASSERT_GT(std::abs(fallbackWidth - m_Mono->MeasureUtf8("inline code", 18.0f).width), 1.0f);
    ASSERT_TRUE(m_Ui->SetDefaultFontBytes(m_MonoBytes));
    Update();
    ExpectMonoLayout();
}

TEST_P(UIFontRemeasureTests, AsyncFamilyRepaintsFixedSizeText)
{
    Stylesheet sheet{};
    ASSERT_TRUE(CSSParser::ParseStylesFromString(
        "#text { width: 200px; height: 40px; font-family: 'Delayed Mono'; }", sheet));
    m_Ui->AddStylesheet(std::make_shared<const Stylesheet>(std::move(sheet)));
    UIManager::FontResolveCallback pending;
    m_Ui->SetFontResolver([&pending](const std::string& family, int, FontStyle, FontVariant,
                                   UIManager::FontResolveCallback ready)
    {
        if (family == "Delayed Mono")
            pending = std::move(ready);
    });
    Settle();
    ASSERT_TRUE(static_cast<bool>(pending));
    const auto* painted = m_Ui->PeekPrimitiveForTesting(*m_Text, 0);
    ASSERT_NE(painted, nullptr);
    const UI::UIPrimitive fallback = *painted;
    UIManager::FontResolveResult resolved{};
    resolved.Bytes = m_MonoBytes;
    pending(std::move(resolved));
    Update();
    ExpectFontRepaint(fallback);
}

TEST_P(UIFontRemeasureTests, ProfileAttributesFontCompletionRegenToFontCause)
{
    Stylesheet sheet{};
    ASSERT_TRUE(CSSParser::ParseStylesFromString(
        "#text { width: 200px; height: 40px; font-family: 'Delayed Mono'; }", sheet));
    m_Ui->AddStylesheet(std::make_shared<const Stylesheet>(std::move(sheet)));
    UIManager::FontResolveCallback pending;
    m_Ui->SetFontResolver([&pending](const std::string& family, int, FontStyle, FontVariant,
                                   UIManager::FontResolveCallback ready)
    {
        if (family == "Delayed Mono")
            pending = std::move(ready);
    });
    Settle();
    ASSERT_TRUE(static_cast<bool>(pending));
    const size_t settledFrames = m_Ui->GetUpdateProfilingHistory().size();
    ASSERT_GE(settledFrames, 1u);
    UIManager::FontResolveResult resolved{};
    resolved.Bytes = m_MonoBytes;
    pending(std::move(resolved));
    Update();

    // A cause raised inside Update lands on the last frame pushed before it.
    const auto& history = m_Ui->GetUpdateProfilingHistory();
    ASSERT_EQ(history.size(), settledFrames + 1u);
    const uint32_t causes = history[settledFrames - 1].GenAllPrimitivesRegenCause |
                            history[settledFrames].GenAllPrimitivesRegenCause;
    const auto fontCause = static_cast<uint32_t>(UIManager::PrimitiveRegenCause::FontResolved);
    EXPECT_NE(causes & fontCause, 0u) << "the font completion regen must carry the font cause, causes=0x"
                                      << std::hex << causes;
}

TEST_P(UIFontRemeasureTests, FamilyCompletionRemeasuresOnlyTextThatResolvesThroughIt)
{
    constexpr uint32_t kOtherFamilyTexts = 8;
    std::string layout = "<UIElement id='root'><Label id='text' text='inline code'/><Label id='suffix' text='.'/>";
    for (uint32_t i = 0; i < kOtherFamilyTexts; ++i)
        layout += "<Label class='other' text='other family'/>";
    layout += "</UIElement>";
    std::unique_ptr<UIElement> root;
    ASSERT_TRUE(XMLParser::ParseLayoutFromString(layout, root));
    m_Ui->SetRoot(std::move(root));
    m_Text = m_Ui->GetRootElement()->FindById("text"_sid);
    m_Suffix = m_Ui->GetRootElement()->FindById("suffix"_sid);
    ASSERT_NE(m_Text, nullptr);
    ASSERT_NE(m_Suffix, nullptr);

    // #text draws with 'Loaded Sans' while 'Delayed Mono' is pending.
    // .other names 'Delayed Mono' after the loaded 'Loaded Sans', so the install does not change it.
    Stylesheet sheet{};
    ASSERT_TRUE(CSSParser::ParseStylesFromString(
        "#text { font-family: 'Delayed Mono', 'Loaded Sans'; }"
        ".other { font-family: 'Loaded Sans', 'Delayed Mono'; }", sheet));
    m_Ui->AddStylesheet(std::make_shared<const Stylesheet>(std::move(sheet)));
    const std::vector<uint8_t> sansBytes = LoadRobotoBytes();
    UIManager::FontResolveCallback pending;
    m_Ui->SetFontResolver([&pending, &sansBytes](const std::string& family, int, FontStyle, FontVariant,
                                                 UIManager::FontResolveCallback ready)
    {
        if (family == "Delayed Mono")
        {
            pending = std::move(ready);
            return;
        }
        UIManager::FontResolveResult loaded{};
        loaded.Bytes = sansBytes;
        ready(std::move(loaded));
    });
    Settle();
    ASSERT_TRUE(static_cast<bool>(pending));
    ASSERT_GT(std::abs(m_Text->GetLayoutWidth() - m_Mono->MeasureUtf8("inline code", 18.0f).width), 1.0f);

    UIManager::FontResolveResult resolved{};
    resolved.Bytes = m_MonoBytes;
    pending(std::move(resolved));
    Update();
    ExpectMonoLayout();

    UIManager::UpdateProfileFrame profile{};
    ASSERT_TRUE(m_Ui->GetLastUpdateProfileFrame(profile));
    EXPECT_GE(profile.SubtreeFastPathHits, kOtherFamilyTexts + 1u)
        << "text whose stack resolves through another family must keep its measurement";
    EXPECT_EQ(profile.SubtreeSlowPathWalks, 2u) << "only the root and #text must walk the slow path";
}

TEST_P(UIFontRemeasureTests, ReplacingDefaultFontRepaintsFixedSizeText)
{
    Stylesheet sheet{};
    ASSERT_TRUE(CSSParser::ParseStylesFromString("#text { width: 200px; height: 40px; }", sheet));
    m_Ui->AddStylesheet(std::make_shared<const Stylesheet>(std::move(sheet)));
    Settle();
    const auto* painted = m_Ui->PeekPrimitiveForTesting(*m_Text, 0);
    ASSERT_NE(painted, nullptr);
    const UI::UIPrimitive fallback = *painted;
    ASSERT_TRUE(m_Ui->SetDefaultFontBytes(m_MonoBytes));
    Update();
    ExpectFontRepaint(fallback);
}

INSTANTIATE_TEST_SUITE_P(UpdateModes, UIFontRemeasureTests,
    ::testing::Values(FontUpdateMode::Idle, FontUpdateMode::Pointer, FontUpdateMode::Passive));

// The Model Inspector's LOD tab at the default Inspector width, laid out over the real editor sheets:
// no header child or row passes the right edge, and a long submesh name keeps a readable width. Its
// generation switch acts on the loaded model.

#include "InspectorLayoutFixture.h"
#include "InspectorRegistry.h"
#include "Inspectors/ModelInspector.h"
#include "Inspectors/ModelInspectorTabs.h"
#include "SharedEditorEngineTest.h"
#include "StagedTestPaths.h"
#include "TestTempDir.h"

#include "Assets/AssetManager.h"
#include "Assets/LodAssetSettings.h"
#include "Assets/ModelAsset.h"
#include "Core/Application.h"
#include "Core/Engine.h"
#include "Engine/Rendering/MeshGPURegistry.h"
#include "Engine/Rendering/ViewLodPolicy.h"
#include "Rendering/Core/GPUScene.h"
#include "UI/Controls/Button.h"
#include "UI/Controls/Foldout.h"
#include "UI/Controls/Label.h"
#include "UI/Controls/Slider.h"
#include "UI/Controls/Toggle.h"
#include "Types/PathUtils.h"
#include "UI/StyleProperties.h"
#include "UI/UIElement.h"
#include "UI/UIEvents.h"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <memory>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include <gtest/gtest.h>

using namespace GameEngine;
using InspectorLayoutTesting::FindByClass;
using InspectorLayoutTesting::InspectorLayoutFixture;

namespace
{

// The Inspector's default logical width (matches InspectorPercentRowLayoutTests and
// PendingAssetHeaderLayoutTests).
constexpr uint32_t kDefaultInspectorWidthPx = 383;
// Narrower Inspector dock width where a user shrinks the right pane.
constexpr uint32_t kNarrowInspectorWidthPx = 320;
// Tall enough that every row of the LOD tab lays out without vertical clipping.
constexpr uint32_t kViewportHeightPx = 3000;
// InspectorPanel::ShowSelectedAssets pads .inspector-asset-content by 16 px on each side.
constexpr float kAssetContentHorizontalInsetPx = 16.0f;
// Layout rounds edges to a fraction of a pixel.
constexpr float kEdgeTolerancePx = 0.5f;
// A long submesh name must keep readable width rather than collapsing to a sliver.
constexpr float kMinDefaultNameWidthPx = 120.0f;
constexpr float kMinNarrowNameWidthPx = 40.0f;
// Vertical centers of items on one flex row stay within a few pixels of each other.
constexpr float kSameRowCenterTolerancePx = 4.0f;
// Settle frames after mutating controls or expanding foldouts.
constexpr int kSettleFrameCount = 3;
constexpr float kFrameDeltaSeconds = 1.0f / 60.0f;

std::string DescribeElement(const UIElement& element)
{
    std::ostringstream stream;
    stream << "UIElement";
    if (!element.GetId().empty())
        stream << "#" << element.GetId();
    for (const std::string& className : element.GetClasses())
        stream << "." << className;
    if (const auto* label = dynamic_cast<const Label*>(&element); label && !label->GetText().empty())
        stream << "(\"" << label->GetText() << "\")";
    else if (const auto* button = dynamic_cast<const Button*>(&element); button && !button->GetText().empty())
        stream << "(\"" << button->GetText() << "\")";
    return stream.str();
}

bool IsElementDisplayed(const UIElement& element)
{
    return element.GetResolvedStyle().Layout.DisplayMode != DisplayMode::None;
}

void CollectByClass(UIElement& element, const std::string& className, std::vector<UIElement*>& outMatches)
{
    if (element.HasClass(className))
        outMatches.push_back(&element);
    for (const auto& child : element.GetChildren())
        CollectByClass(*child, className, outMatches);
}

void CollectVisibleLabels(UIElement& element, std::vector<Label*>& outLabels)
{
    if (!IsElementDisplayed(element))
        return;
    if (auto* label = dynamic_cast<Label*>(&element))
        outLabels.push_back(label);
    for (const auto& child : element.GetChildren())
        CollectVisibleLabels(*child, outLabels);
}

template <typename ElementType>
ElementType* FindFirstElement(UIElement& element)
{
    if (auto* match = dynamic_cast<ElementType*>(&element))
        return match;
    for (const auto& child : element.GetChildren())
    {
        if (ElementType* match = FindFirstElement<ElementType>(*child))
            return match;
    }
    return nullptr;
}

void CheckSubtreeWithinRightEdge(const UIElement& element, float maxRightPx, const std::string& contextLabel)
{
    if (!IsElementDisplayed(element))
        return;

    const float rightEdge = element.GetLayoutX() + element.GetLayoutWidth();
    EXPECT_LE(rightEdge, maxRightPx + kEdgeTolerancePx)
        << contextLabel << ": " << DescribeElement(element) << " overflows right edge (x=" << element.GetLayoutX()
        << ", w=" << element.GetLayoutWidth() << ", right=" << rightEdge << ", limit=" << maxRightPx << ")";

    for (const auto& child : element.GetChildren())
        CheckSubtreeWithinRightEdge(*child, maxRightPx, contextLabel);
}

void CheckChildrenWithinRightEdge(const UIElement& container, float maxRightPx, const std::string& contextLabel)
{
    for (const auto& child : container.GetChildren())
        CheckSubtreeWithinRightEdge(*child, maxRightPx, contextLabel);
}

Vector<uint32> MakeTriangleIndices(size_t triangleCount)
{
    Vector<uint32> indices;
    indices.resize(triangleCount * 3u);
    for (size_t triangleIndex = 0; triangleIndex < triangleCount; ++triangleIndex)
    {
        indices[triangleIndex * 3u + 0u] = 0u;
        indices[triangleIndex * 3u + 1u] = 1u;
        indices[triangleIndex * 3u + 2u] = 2u;
    }
    return indices;
}

Mesh MakeBaseSubmesh(const std::string& name, size_t lod0Triangles)
{
    Mesh mesh;
    mesh.Name = name;
    mesh.Vertices.resize(3u);
    mesh.Vertices[1].Position[0] = 2.0f;
    mesh.Vertices[2].Position[1] = 2.0f;
    mesh.Indices = MakeTriangleIndices(lod0Triangles);
    mesh.MinBounds[0] = 0.0f;
    mesh.MaxBounds[0] = 2.0f;
    mesh.MinBounds[1] = 0.0f;
    mesh.MaxBounds[1] = 2.0f;
    mesh.MinBounds[2] = 0.0f;
    mesh.MaxBounds[2] = 0.0f;
    return mesh;
}

void AddGeneratedLod(Mesh& mesh, size_t triangleCount, float achievedError)
{
    mesh.ExtraLODs.push_back(MakeTriangleIndices(triangleCount));
    mesh.ExtraLODErrors.push_back(achievedError);
    mesh.ExtraLODSloppy.push_back(0u);
    mesh.ExtraLODVertices.emplace_back();
}

void AddAuthoredOwnVertexLod(Mesh& mesh, size_t triangleCount, float coverage)
{
    mesh.ExtraLODs.push_back(MakeTriangleIndices(triangleCount));
    mesh.ExtraLODVertices.push_back(mesh.Vertices);
    mesh.ExtraLODCoverage.push_back(coverage);
    mesh.AuthoredLODs = true;
}

std::unique_ptr<ModelAsset> MakeMultiSubmeshLodModel(const std::filesystem::path& assetPath)
{
    Vector<Mesh> meshes;

    // Submesh 0: long name, six-digit triangles, 4 authored-dropped LODs ("authored: LOD0 only").
    Mesh mainHousing = MakeBaseSubmesh("SM_Prop_Industrial_Generator_MainHousing_LODGroup", 120340u);
    AddAuthoredOwnVertexLod(mainHousing, 60170u, 0.50f);
    AddAuthoredOwnVertexLod(mainHousing, 30085u, 0.25f);
    AddAuthoredOwnVertexLod(mainHousing, 15020u, 0.10f);
    mainHousing.MorphTargets.resize(1u);
    meshes.push_back(std::move(mainHousing));

    // Submesh 1: long name, six-digit triangles, skinned, 2 generated LODs (clamps at Preview LOD 2).
    Mesh exhaustPipes = MakeBaseSubmesh("SM_Prop_Industrial_Generator_ExhaustPipes_Detail", 120340u);
    AddGeneratedLod(exhaustPipes, 45120u, 0.012f);
    exhaustPipes.Skinned = true;
    exhaustPipes.Joints0.assign(exhaustPipes.Vertices.size() * 4u, 0u);
    exhaustPipes.Weights0.assign(exhaustPipes.Vertices.size() * 4u, 0.25f);
    meshes.push_back(std::move(exhaustPipes));

    // Submesh 2: long name, 4 admitted authored LODs ("authored").
    Mesh controlPanel = MakeBaseSubmesh("SM_Prop_Industrial_Generator_ControlPanel_Trim", 84210u);
    AddAuthoredOwnVertexLod(controlPanel, 42105u, 0.50f);
    AddAuthoredOwnVertexLod(controlPanel, 21050u, 0.25f);
    AddAuthoredOwnVertexLod(controlPanel, 10525u, 0.10f);
    meshes.push_back(std::move(controlPanel));

    // Submesh 3: single-level submesh ("LOD0 only").
    Mesh staticBolts = MakeBaseSubmesh("SM_Prop_Industrial_Generator_Bolts_Static", 4200u);
    meshes.push_back(std::move(staticBolts));

    auto model = std::make_unique<ModelAsset>(GUID::Generate(), assetPath);
    model->SetMeshesForTest(std::move(meshes));
    return model;
}

struct ScopedSourceUnregister
{
    std::string Alias;

    ~ScopedSourceUnregister()
    {
        if (!Alias.empty())
            EditorTesting::UnmountAssetSource(Alias);
    }
};

struct ScopedLodImportSettings
{
    LODImportSettings Previous = GetLODImportSettings();

    ~ScopedLodImportSettings() { SetLODImportSettings(Previous); }
};

// Runs the asset manager's frame step until no reload of the asset is in flight.
void WaitForReload(AssetManager& assets, const GUID& guid)
{
    constexpr std::chrono::seconds kTimeout{20};
    constexpr std::chrono::milliseconds kPollInterval{1};
    const auto deadline = std::chrono::steady_clock::now() + kTimeout;
    while (assets.IsReloadInFlight(guid) && std::chrono::steady_clock::now() < deadline)
    {
        assets.Update();
        std::this_thread::sleep_for(kPollInterval);
    }
    EXPECT_FALSE(assets.IsReloadInFlight(guid)) << "the reload did not land in " << kTimeout.count() << " s";
}

// The toggle of the row that has this label, or null.
Toggle* FindToggleOfRow(UIElement& lodTab, const std::string& labelText)
{
    std::vector<UIElement*> rows;
    CollectByClass(lodTab, "inspector-toggle-row", rows);
    for (UIElement* row : rows)
    {
        const Label* label = FindFirstElement<Label>(*row);
        if (label && label->GetText() == labelText)
        {
            if (Toggle* toggle = FindFirstElement<Toggle>(*row))
                return toggle;
        }
    }
    return nullptr;
}

bool ShowsGenerateHint(UIElement& lodTab)
{
    std::vector<UIElement*> lines;
    CollectByClass(lodTab, "inspector-asset-type-line", lines);
    return std::ranges::any_of(lines, [](UIElement* line) {
        const auto* label = dynamic_cast<Label*>(line);
        return label && label->GetText().find("press Generate to apply") != std::string::npos;
    });
}

// The Generate LODs button of the page, or null.
Button* FindGenerateButton(UIElement& lodTab)
{
    std::vector<UIElement*> buttons;
    CollectByClass(lodTab, "inspector-button", buttons);
    const auto generate = std::ranges::find_if(buttons, [](UIElement* element) {
        const auto* button = dynamic_cast<Button*>(element);
        return button && button->GetText() == "Generate LODs";
    });
    return generate == buttons.end() ? nullptr : dynamic_cast<Button*>(*generate);
}

void PressGenerate(UIElement& lodTab)
{
    Button* generate = FindGenerateButton(lodTab);
    ASSERT_NE(generate, nullptr);
    ASSERT_TRUE(generate->IsEnabled());
    UIEvent clickEvent{};
    clickEvent.Id = kEventButtonClick;
    generate->DispatchEvent(clickEvent);
}

// While generation is off, the next load and the export make no levels, so the page offers no press of Generate. The
// tooltip names the switches that are left to change: Use project defaults only while it is on.
void CheckOffersNoGenerate(UIElement& lodTab, bool usesProjectDefaults)
{
    EXPECT_FALSE(ShowsGenerateHint(lodTab));
    const Button* generate = FindGenerateButton(lodTab);
    ASSERT_NE(generate, nullptr);
    EXPECT_FALSE(generate->IsEnabled());
    const std::string& tooltip = generate->GetTooltip();
    EXPECT_NE(tooltip.find("Auto-generate LODs"), std::string::npos) << tooltip;
    EXPECT_EQ(tooltip.find("Use project defaults") != std::string::npos, usesProjectDefaults) << tooltip;
}

class ModelInspectorLodLayoutTest : public ::testing::Test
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
        RegisterModelInspector();
    }

    struct BuiltLodTab
    {
        UIElement* Panel = nullptr;
        UIElement* AssetContent = nullptr;
    };

    // Builds the inspector, clicks the LOD subtab button, then builds the inspector again: the LOD tab itself.
    static bool BuildLodTab(UIElement& assetContent, ModelAsset& model, std::string& outDiagnostic)
    {
        InspectorFn* inspectorFn = InspectorRegistry::Get().TryGetAssetInspector(AssetType::Model);
        if (!inspectorFn)
        {
            outDiagnostic = "Model inspector is not registered";
            return false;
        }

        InspectorContext inspectorContext{};
        inspectorContext.Parent = &assetContent;
        inspectorContext.Object = &model;
        inspectorContext.RequestInspectorRefresh = [] {};
        (*inspectorFn)(inspectorContext);

        UIElement* lodTabButton = assetContent.FindById(HashStringId("model-inspector-tab-LOD"));
        if (!lodTabButton)
        {
            outDiagnostic = "Model inspector did not build the LOD tab button";
            return false;
        }
        UIEvent clickEvent{};
        clickEvent.Id = kEventButtonClick;
        lodTabButton->DispatchEvent(clickEvent);

        assetContent.RemoveAllChildren();
        (*inspectorFn)(inspectorContext);
        return true;
    }

    bool BuildAndLayOutLodTab(InspectorLayoutFixture& fixture, ModelAsset& model, uint32_t panelWidthPx,
                              BuiltLodTab& outTab)
    {
        auto panel = std::make_unique<UIElement>();
        panel->AddClass("inspector-panel");
        panel->Style().Set(Style::Display, DisplayMode::Flex).Set(Style::FlexDir, FlexDirection::Column);

        auto scrollView = std::make_unique<UIElement>();
        scrollView->AddClass("inspector-scrollview");
        scrollView->Style()
            .Set(Style::Display, DisplayMode::Flex)
            .Set(Style::FlexDir, FlexDirection::Column)
            .Set(Style::MinWidth, StyleLength::Px(0.0f));

        auto scrollContent = std::make_unique<UIElement>();
        scrollContent->AddClass("scroll-content");
        scrollContent->AddClass("inspector-scroll-content");
        scrollContent->Style()
            .Set(Style::Display, DisplayMode::Flex)
            .Set(Style::FlexDir, FlexDirection::Column)
            .Set(Style::MinWidth, StyleLength::Px(0.0f));

        auto assetContent = std::make_unique<UIElement>();
        assetContent->AddClass("inspector-asset-content");
        assetContent->Style()
            .Set(Style::Display, DisplayMode::Flex)
            .Set(Style::FlexDir, FlexDirection::Column)
            .Set(Style::PaddingLeft, StyleLength::Px(kAssetContentHorizontalInsetPx))
            .Set(Style::PaddingRight, StyleLength::Px(kAssetContentHorizontalInsetPx));

        UIElement* panelRaw = panel.get();
        UIElement* assetContentRaw = assetContent.get();

        scrollContent->AddChild(std::move(assetContent));
        scrollView->AddChild(std::move(scrollContent));
        panel->AddChild(std::move(scrollView));

        if (!BuildLodTab(*assetContentRaw, model, fixture.Diagnostic))
            return false;

        fixture.ViewportW = panelWidthPx;
        fixture.ViewportH = kViewportHeightPx;
        fixture.ExtraSheets = {
            "Assets/UI/theme/widgets.css",
            "Assets/UI/theme/slider.css",
            "Assets/UI/theme/toggle.css",
            "Assets/UI/controls/AssetField.css",
            GE_UI_MODULE_SOURCE_DIR "/Assets/UI/controls/Foldout.css",
            GE_UI_MODULE_SOURCE_DIR "/Assets/UI/controls/Button.css",
            GE_UI_MODULE_SOURCE_DIR "/Assets/UI/controls/FloatField.css",
            GE_UI_MODULE_SOURCE_DIR "/Assets/UI/controls/Toggle.css",
            GE_UI_MODULE_SOURCE_DIR "/Assets/UI/controls/Dropdown.css",
        };
        if (!fixture.Build(std::move(panel)))
            return false;

        outTab.Panel = panelRaw;
        outTab.AssetContent = assetContentRaw;
        return true;
    }

    static void SettleLayout(InspectorLayoutFixture& fixture)
    {
        for (int frameIndex = 0; frameIndex < kSettleFrameCount; ++frameIndex)
            fixture.Ui->Update(kFrameDeltaSeconds, /*interactive=*/true);
    }
};

} // namespace

TEST_F(ModelInspectorLodLayoutTest, SubmeshHeadersAndAllLodTabRowsStayInsideDefaultInspectorWidth)
{
    const TestUtils::ScopedTempDir tempDir{TestUtils::MakeUniqueTempDirectory("ge_model_inspector_lod")};
    const std::filesystem::path modelPath = tempDir.Path() / "IndustrialGenerator.glb";
    std::unique_ptr<ModelAsset> model = MakeMultiSubmeshLodModel(modelPath);

    for (const uint32_t inspectorWidthPx : {kDefaultInspectorWidthPx, kNarrowInspectorWidthPx})
    {
        InspectorLayoutFixture fixture;
        BuiltLodTab tab;
        if (!BuildAndLayOutLodTab(fixture, *model, inspectorWidthPx, tab))
            GTEST_SKIP() << fixture.Diagnostic;

        // Verify Preview LOD 0 hides the per-submesh active indicator while keeping counts visible.
        std::vector<UIElement*> foldoutElements;
        CollectByClass(*tab.AssetContent, "lod-submesh-foldout", foldoutElements);
        ASSERT_EQ(foldoutElements.size(), 4u) << "expected one foldout per submesh";
        for (size_t submeshIndex = 0; submeshIndex < foldoutElements.size(); ++submeshIndex)
        {
            UIElement* activeAtZero = FindByClass(foldoutElements[submeshIndex], "lod-submesh-active");
            ASSERT_NE(activeAtZero, nullptr);
            EXPECT_FALSE(IsElementDisplayed(*activeAtZero))
                << "width=" << inspectorWidthPx << " submesh=" << submeshIndex
                << " active indicator should be hidden at Preview LOD 0";
        }

        // Move Preview LOD to 2 so every submesh displays its live clamped preview indicator.
        Slider* previewSlider = FindFirstElement<Slider>(*tab.AssetContent);
        ASSERT_NE(previewSlider, nullptr) << "LOD tab did not build the Preview LOD slider";
        previewSlider->SetValue(2.0f);
        SettleLayout(fixture);

        const float contentInnerRightPx =
            tab.AssetContent->GetLayoutX() + tab.AssetContent->GetLayoutWidth() - kAssetContentHorizontalInsetPx;
        ASSERT_GT(contentInnerRightPx, 0.0f) << "asset content laid out with zero width; test is vacuous";

        // Check every submesh foldout header while collapsed and after expanding.
        for (size_t submeshIndex = 0; submeshIndex < foldoutElements.size(); ++submeshIndex)
        {
            auto* foldout = dynamic_cast<Foldout*>(foldoutElements[submeshIndex]);
            ASSERT_NE(foldout, nullptr);
            UIElement* header = foldout->GetHeader();
            ASSERT_NE(header, nullptr);
            EXPECT_TRUE(header->HasClass("lod-submesh-header"));

            const float headerRightPx = header->GetLayoutX() + header->GetLayoutWidth();
            ASSERT_GT(header->GetLayoutWidth(), 0.0f) << "foldout header has no width; test is vacuous";
            EXPECT_LE(headerRightPx, contentInnerRightPx + kEdgeTolerancePx)
                << "width=" << inspectorWidthPx << " submesh=" << submeshIndex << " header passed content edge";

            CheckSubtreeWithinRightEdge(*header, headerRightPx,
                                        "width=" + std::to_string(inspectorWidthPx) + " submesh=" +
                                            std::to_string(submeshIndex) + " header");

            UIElement* title = FindByClass(header, "foldout-title");
            ASSERT_NE(title, nullptr);
            EXPECT_EQ(title->GetTooltip(), model->GetMesh(static_cast<uint32>(submeshIndex)).Name)
                << "submesh title tooltip should carry the full submesh name";
            const float minNameWidthPx =
                inspectorWidthPx >= kDefaultInspectorWidthPx ? kMinDefaultNameWidthPx : kMinNarrowNameWidthPx;
            EXPECT_GE(title->GetLayoutWidth(), minNameWidthPx)
                << "width=" << inspectorWidthPx << " submesh=" << submeshIndex
                << " submesh name collapsed to " << title->GetLayoutWidth() << " px";

            UIElement* badge = FindByClass(header, "foldout-badge");
            ASSERT_NE(badge, nullptr);
            if (submeshIndex == 0u)
                EXPECT_TRUE(badge->HasClass("foldout-badge-warning"));
            else if (submeshIndex == 1u)
                EXPECT_TRUE(badge->HasClass("foldout-badge-info"));
            else if (submeshIndex == 2u)
                EXPECT_TRUE(badge->HasClass("foldout-badge-success"));
            else
            {
                EXPECT_FALSE(badge->HasClass("foldout-badge-info"));
                EXPECT_FALSE(badge->HasClass("foldout-badge-success"));
                EXPECT_FALSE(badge->HasClass("foldout-badge-warning"));
            }
            EXPECT_GT(badge->GetLayoutWidth(), 0.0f) << "provenance badge has no width";
            const float titleCenterY = title->GetLayoutY() + title->GetLayoutHeight() * 0.5f;
            const float badgeCenterY = badge->GetLayoutY() + badge->GetLayoutHeight() * 0.5f;
            EXPECT_NEAR(titleCenterY, badgeCenterY, kSameRowCenterTolerancePx)
                << "width=" << inspectorWidthPx << " submesh=" << submeshIndex
                << " provenance badge did not stay on the title row";
            EXPECT_LE(title->GetLayoutX() + title->GetLayoutWidth(), badge->GetLayoutX() + kEdgeTolerancePx)
                << "width=" << inspectorWidthPx << " submesh=" << submeshIndex
                << " submesh name overlaps provenance badge";

            // Summary counts and active preview indicator sit on the secondary line below the title row.
            std::vector<Label*> visibleLabels;
            CollectVisibleLabels(*foldout, visibleLabels);
            Label* countsLabel = nullptr;
            Label* activeLabel = nullptr;
            for (Label* label : visibleLabels)
            {
                if (label->HasClass("lod-submesh-counts"))
                    countsLabel = label;
                else if (label->HasClass("lod-submesh-active"))
                    activeLabel = label;
            }
            ASSERT_NE(countsLabel, nullptr) << "submesh " << submeshIndex << " missing counts summary";
            EXPECT_GT(countsLabel->GetLayoutWidth(), 0.0f);
            EXPECT_GT(countsLabel->GetLayoutHeight(), 0.0f);
            EXPECT_GE(countsLabel->GetLayoutX(), title->GetLayoutX() - kEdgeTolerancePx)
                << "counts summary should align under the submesh title";
            EXPECT_GE(countsLabel->GetLayoutY(), title->GetLayoutY() + title->GetLayoutHeight() - kEdgeTolerancePx)
                << "counts summary should sit below the title row";
            EXPECT_LE(countsLabel->GetLayoutX() + countsLabel->GetLayoutWidth(),
                      contentInnerRightPx + kEdgeTolerancePx);

            ASSERT_NE(activeLabel, nullptr) << "submesh " << submeshIndex << " missing active preview indicator";
            EXPECT_GT(activeLabel->GetLayoutWidth(), 0.0f);
            EXPECT_GT(activeLabel->GetLayoutHeight(), 0.0f);
            EXPECT_GE(activeLabel->GetLayoutY(), title->GetLayoutY() + title->GetLayoutHeight() - kEdgeTolerancePx)
                << "active preview indicator should sit below the title row";
            EXPECT_LE(activeLabel->GetLayoutX() + activeLabel->GetLayoutWidth(),
                      contentInnerRightPx + kEdgeTolerancePx);
            if (inspectorWidthPx >= kDefaultInspectorWidthPx)
            {
                const float countsCenterY = countsLabel->GetLayoutY() + countsLabel->GetLayoutHeight() * 0.5f;
                const float activeCenterY = activeLabel->GetLayoutY() + activeLabel->GetLayoutHeight() * 0.5f;
                EXPECT_NEAR(countsCenterY, activeCenterY, kSameRowCenterTolerancePx)
                    << "counts and active preview label should share line 2 at default width";
            }
            if (submeshIndex == 0u)
                EXPECT_EQ(activeLabel->GetText(), "shows LOD2");
            else if (submeshIndex == 1u)
            {
                EXPECT_EQ(activeLabel->GetText(), "shows LOD1");
                EXPECT_TRUE(activeLabel->HasClass("clamped"));
            }
        }

        // Check every visible row of the entire LOD tab with foldouts collapsed.
        CheckChildrenWithinRightEdge(*tab.AssetContent, contentInnerRightPx,
                                     "width=" + std::to_string(inspectorWidthPx) + " collapsed tab");

        // Expand the first two foldouts and verify the per-LOD detail lines also stay inside bounds.
        dynamic_cast<Foldout*>(foldoutElements[0])->Expand();
        dynamic_cast<Foldout*>(foldoutElements[1])->Expand();
        SettleLayout(fixture);

        CheckChildrenWithinRightEdge(*tab.AssetContent, contentInnerRightPx,
                                     "width=" + std::to_string(inspectorWidthPx) + " expanded tab");

        // Moving Preview LOD back to 0 hides the per-submesh active indicator again.
        previewSlider->SetValue(0.0f);
        SettleLayout(fixture);
        for (size_t submeshIndex = 0; submeshIndex < foldoutElements.size(); ++submeshIndex)
        {
            UIElement* activeBackAtZero = FindByClass(foldoutElements[submeshIndex], "lod-submesh-active");
            ASSERT_NE(activeBackAtZero, nullptr);
            EXPECT_FALSE(IsElementDisplayed(*activeBackAtZero));
        }
    }
}

// A generated chain of LOD Count 4 that continues with three continuation levels: the header counts the configured
// and the continuation levels apart, each continuation row says what it is, and Preview LOD reaches every level.
TEST_F(ModelInspectorLodLayoutTest, AChainThatContinuesNamesItsContinuationLevels)
{
    const TestUtils::ScopedTempDir tempDir{TestUtils::MakeUniqueTempDirectory("ge_model_inspector_continuation")};
    Mesh tuft = MakeBaseSubmesh("SM_Plant_Tuft_Continues", 4800u);
    AddGeneratedLod(tuft, 2400u, 0.004f);
    AddGeneratedLod(tuft, 1200u, 0.011f);
    AddGeneratedLod(tuft, 480u, 0.027f);
    AddGeneratedLod(tuft, 192u, 0.061f);
    AddGeneratedLod(tuft, 76u, 0.12f);
    AddGeneratedLod(tuft, 30u, 0.24f);
    tuft.ContinuationLODCount = 3u;
    tuft.ErrorOnlyLODCount = 3u;
    Vector<Mesh> meshes;
    meshes.push_back(std::move(tuft));
    auto model = std::make_unique<ModelAsset>(GUID::Generate(), tempDir.Path() / "Tuft.glb");
    model->SetMeshesForTest(std::move(meshes));

    InspectorLayoutFixture fixture;
    BuiltLodTab tab;
    if (!BuildAndLayOutLodTab(fixture, *model, kNarrowInspectorWidthPx, tab))
        GTEST_SKIP() << fixture.Diagnostic;

    auto* counts = dynamic_cast<Label*>(FindByClass(tab.AssetContent, "lod-submesh-counts"));
    ASSERT_NE(counts, nullptr);
    EXPECT_EQ(counts->GetText(), "4 LODs + 3 continuation, 4800 to 30 triangles");
    EXPECT_FALSE(counts->GetTooltip().empty()) << "the counts must say what a continuation level is";
    const float contentInnerRightPx =
        tab.AssetContent->GetLayoutX() + tab.AssetContent->GetLayoutWidth() - kAssetContentHorizontalInsetPx;
    CheckChildrenWithinRightEdge(*tab.AssetContent, contentInnerRightPx, "narrow tab with continuation levels");

    std::vector<Label*> labels;
    CollectVisibleLabels(*tab.AssetContent, labels);
    uint32 levelRows = 0;
    for (const Label* label : labels)
    {
        // A level row of the detail starts "LOD<k>: "; the Preview LOD readout starts "LOD <k>: ".
        const std::string& text = label->GetText();
        if (text.size() < 5u || text.rfind("LOD", 0) != 0 || text[3] < '1' || text[3] > '7' || text[4] != ':')
            continue;
        const uint32 level = static_cast<uint32>(text[3] - '0');
        ++levelRows;
        if (level >= 4u)
        {
            EXPECT_NE(text.find("continuation, shape error"), std::string::npos) << text;
            EXPECT_EQ(label->GetTooltip(), counts->GetTooltip()) << text;
        }
        else
        {
            EXPECT_NE(text.find("generated, error"), std::string::npos) << text;
            EXPECT_TRUE(label->GetTooltip().empty()) << text;
        }
    }
    EXPECT_EQ(levelRows, 6u) << "the detail must list LOD1 to LOD6";

    Slider* previewSlider = FindFirstElement<Slider>(*tab.AssetContent);
    ASSERT_NE(previewSlider, nullptr);
    EXPECT_EQ(previewSlider->GetMax(), 6.0f) << "Preview LOD must reach every level";
}

// Each level row states the size at which the renderer's own level scan starts that level: one pixel above it the
// scan picks a finer level, one pixel below it that level. Every error is under its slot's floor, so without the
// scan's rules (the density limit, the descending clamp) LOD3 to LOD6 would all read one size.
TEST_F(ModelInspectorLodLayoutTest, EachLevelRowStatesTheSizeAtWhichTheRendererStartsTheLevel)
{
    constexpr uint32 kViewHeightPx = Rendering::kLodSseFallbackViewportH;
    const TestUtils::ScopedTempDir tempDir{TestUtils::MakeUniqueTempDirectory("ge_model_inspector_level_start")};
    Mesh rock = MakeBaseSubmesh("SM_Rock_Continues", 20480u);
    for (const size_t triangles : {10240u, 5120u, 2048u, 818u, 326u, 130u, 52u})
        AddGeneratedLod(rock, triangles, 0.015f);
    rock.ContinuationLODCount = 4u;
    rock.ErrorOnlyLODCount = 4u;
    const Rendering::GPUMesh row =
        Rendering::MeshGPURegistry::BuildSelectionRow(rock, Rendering::LodSelectionMode::Sse);
    Vector<Mesh> meshes;
    meshes.push_back(std::move(rock));
    auto model = std::make_unique<ModelAsset>(GUID::Generate(), tempDir.Path() / "Rock.glb");
    model->SetMeshesForTest(std::move(meshes));

    InspectorLayoutFixture fixture;
    BuiltLodTab tab;
    if (!BuildAndLayOutLodTab(fixture, *model, kDefaultInspectorWidthPx, tab))
        GTEST_SKIP() << fixture.Diagnostic;

    const Engine::Renderer::ViewLodPolicy policy;
    const Engine::Renderer::ViewSseScales scales =
        policy.SseScales(Rendering::LodSelectionMode::Sse, kViewHeightPx, Rendering::kDefaultLodErrorBudgetPx,
                         Rendering::kDefaultLodSkinnedBudgetScale);
    const auto levelAtDiameter = [&](float diameterPx) {
        return Engine::Renderer::ViewLodPolicy::LevelAtRadius(row, 0.5f * diameterPx, kViewHeightPx, scales);
    };

    std::vector<Label*> labels;
    CollectVisibleLabels(*tab.AssetContent, labels);
    uint32 levelRows = 0;
    for (const Label* label : labels)
    {
        const std::string& text = label->GetText();
        if (text.size() < 5u || text.rfind("LOD", 0) != 0 || text[3] < '1' || text[3] > '7' || text[4] != ':')
            continue;
        const uint32 level = static_cast<uint32>(text[3] - '0');
        ++levelRows;
        const std::string_view kStart = "starts below ";
        const size_t start = text.find(kStart);
        ASSERT_NE(start, std::string::npos) << text;
        const float startPx = std::stof(text.substr(start + kStart.size()));
        // A row rounds to a pixel, or to a tenth of one under 10 px.
        const float roundingPx = startPx < 10.0f ? 0.1f : 1.0f;
        EXPECT_EQ(levelAtDiameter(startPx - roundingPx), level) << text;
        EXPECT_EQ(levelAtDiameter(startPx + roundingPx), level - 1u) << text;
        if (level == 7u)
            EXPECT_NE(text.find("52 triangles (<1%)"), std::string::npos) << text;
    }
    EXPECT_EQ(levelRows, 7u) << "the detail must list LOD1 to LOD7";

    // The readout of Preview LOD gives the share that the level's row gives.
    Slider* previewSlider = FindFirstElement<Slider>(*tab.AssetContent);
    ASSERT_NE(previewSlider, nullptr);
    previewSlider->SetValue(7.0f);
    EXPECT_TRUE(std::any_of(labels.begin(), labels.end(), [](const Label* label)
                            { return label->GetText() == "LOD 7: 52 tris (<1% of LOD0)"; }));
}

TEST_F(ModelInspectorLodLayoutTest, CustomGenerationRowsStayInsideDefaultInspectorWidth)
{
    std::filesystem::path tempDirPath;
    {
        const TestUtils::ScopedTempDir tempDir{TestUtils::MakeUniqueTempDirectory("ge_model_inspector_lod_custom")};
        tempDirPath = tempDir.Path();
        const std::filesystem::path assetsRoot = tempDir.Path() / "Assets";
        const std::filesystem::path modelPath = assetsRoot / "CustomGenerator.glb";
        std::filesystem::create_directories(assetsRoot);
        {
            std::ofstream out(modelPath, std::ios::binary);
            out << "placeholder";
        }

        AssetSourceDesc source{};
        source.Alias = "modellodlayoutcustom";
        source.Root = assetsRoot;
        source.AuthoritativeDbFile = tempDir.Path() / "AssetDatabase.assetdb";
        source.RegisterFileWatcher = false;
        AssetManager& assetManager = EngineCore::GetInstance().GetAssetManager();
        ASSERT_TRUE(assetManager.RegisterSource(source));
        ScopedSourceUnregister unregisterSource{source.Alias};
        ASSERT_FALSE(assetManager.ResolveAssetGuid(modelPath).IsNull());

        LodAssetSettings customSettings{};
        customSettings.UseGlobal = false;
        customSettings.Generate = true;
        customSettings.LodCount = 4u;
        customSettings.Save(assetManager.GetRegistry(), modelPath);

        std::unique_ptr<ModelAsset> model = MakeMultiSubmeshLodModel(modelPath);

        InspectorLayoutFixture fixture;
        BuiltLodTab tab;
        if (!BuildAndLayOutLodTab(fixture, *model, kDefaultInspectorWidthPx, tab))
            GTEST_SKIP() << fixture.Diagnostic;

        Slider* previewSlider = FindFirstElement<Slider>(*tab.AssetContent);
        ASSERT_NE(previewSlider, nullptr);
        previewSlider->SetValue(2.0f);
        SettleLayout(fixture);

        const float contentInnerRightPx =
            tab.AssetContent->GetLayoutX() + tab.AssetContent->GetLayoutWidth() - kAssetContentHorizontalInsetPx;
        ASSERT_GT(contentInnerRightPx, 0.0f);
        CheckChildrenWithinRightEdge(*tab.AssetContent, contentInnerRightPx,
                                     "custom generation settings at default width");
    }
    EXPECT_FALSE(std::filesystem::exists(tempDirPath))
        << "temporary custom-generation directory remained on disk: " << tempDirPath;
}

// The generation switch acts on a loaded character: turned off for the model, the character loads again with LOD0
// alone, and turned on again, it has its levels back. While generation is off, for the model or in the project, the page
// offers no press of Generate, which makes levels that the next load and the export do not have.
TEST_F(ModelInspectorLodLayoutTest, TheGenerationSwitchLoadsTheCharacterAgainWithoutItsLevelsAndWithThem)
{
    if (!IsMeshLODGenerationAvailable())
        GTEST_SKIP() << "meshoptimizer not compiled in";
    const ScopedLodImportSettings restoreProjectDefaults;
    LODImportSettings projectDefaults;
    projectDefaults.AutoGenerateOnImport = true; // the default that the editor seeds
    SetLODImportSettings(projectDefaults);

    const TestUtils::ScopedTempDir tempDir{TestUtils::MakeUniqueTempDirectory("ge_model_inspector_lod_switch")};
    AssetSourceDesc source{};
    source.Alias = "modellodswitch";
    source.Root = tempDir.Path() / "Assets";
    source.AuthoritativeDbFile = tempDir.Path() / "AssetDatabase.assetdb";
    source.RegisterFileWatcher = false;
    std::filesystem::create_directories(source.Root);
    const std::filesystem::path modelPath = source.Root / "Fox.glb";
    std::filesystem::copy_file(
        TestPaths::StagedRoot() / "Engine/Tests/Fixtures/HandleFrameBench/Assets/Models/Fox/Fox.glb", modelPath);
    AssetManager& assets = EngineCore::GetInstance().GetAssetManager();
    ASSERT_TRUE(assets.RegisterSource(source));
    const ScopedSourceUnregister unregisterSource{source.Alias};

    const GUID guid = assets.ResolveAssetGuid(modelPath);
    const auto character = std::dynamic_pointer_cast<ModelAsset>(assets.LoadAssetAsync(guid).get());
    ASSERT_NE(character, nullptr);
    ASSERT_TRUE(character->GetMesh(0).IsSkinned());
    const uint32 levels = character->GetMesh(0).LODCount();
    ASSERT_GT(levels, 1u);

    std::string diagnostic;
    {
        const auto lodTab = std::make_unique<UIElement>();
        ASSERT_TRUE(BuildLodTab(*lodTab, *character, diagnostic)) << diagnostic;
        PressGenerate(*lodTab); // from now on the page shows the hint when the settings differ from the generated ones
        Toggle* useProjectDefaults = FindToggleOfRow(*lodTab, "Use project defaults");
        ASSERT_NE(useProjectDefaults, nullptr);
        ASSERT_TRUE(useProjectDefaults->GetValue());
        useProjectDefaults->SetValue(false); // the model's own switch, Auto-generate LODs, is off by default
    }
    WaitForReload(assets, guid);
    EXPECT_EQ(character->GetMesh(0).LODCount(), 1u) << "the loaded character keeps its levels";
    {
        const auto lodTab = std::make_unique<UIElement>();
        ASSERT_TRUE(BuildLodTab(*lodTab, *character, diagnostic)) << diagnostic;
        CheckOffersNoGenerate(*lodTab, /*usesProjectDefaults*/ false);
        Toggle* useProjectDefaults = FindToggleOfRow(*lodTab, "Use project defaults");
        ASSERT_NE(useProjectDefaults, nullptr);
        ASSERT_FALSE(useProjectDefaults->GetValue());
        useProjectDefaults->SetValue(true);
    }
    WaitForReload(assets, guid);
    EXPECT_EQ(character->GetMesh(0).LODCount(), levels) << "the loaded character does not get its levels back";
    projectDefaults.AutoGenerateOnImport = false;
    SetLODImportSettings(projectDefaults);
    {
        const auto lodTab = std::make_unique<UIElement>();
        ASSERT_TRUE(BuildLodTab(*lodTab, *character, diagnostic)) << diagnostic;
        CheckOffersNoGenerate(*lodTab, /*usesProjectDefaults*/ true);
    }
}

// A model in a folder of four Hebrew letters, named with a CJK letter and four Hebrew letters, which no single-byte
// Windows code page holds together: a click on it opens its inspector on the tab chosen for it. Through the code page,
// the key of the tab throws.
TEST(ModelInspectorTabs, AModelNamedOutsideTheCodePageKeepsItsTab)
{
    const std::filesystem::path model = std::filesystem::path("Assets") /
                                        PathFromUtf8("\xD7\x90\xD7\x91\xD7\x92\xD7\x93") /
                                        PathFromUtf8("\xE4\xB8\xAD\xD7\xA9\xD7\x9C\xD7\x95\xD7\x9D.fbx");
    Editor::ModelInspectorTabs::Of(model) = Editor::ModelInspectorTab::Lod;
    EXPECT_EQ(Editor::ModelInspectorTabs::Of(model), Editor::ModelInspectorTab::Lod);
    Editor::ModelInspectorTabs::Of(model) = Editor::ModelInspectorTab::Model;
}

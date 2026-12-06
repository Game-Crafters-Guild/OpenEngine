// The retarget map inspector: the rows name the map's two models; a model that is not set, or a model id that
// names no asset in the project, is an error notice; an op with no params shows no params text.

#include <gtest/gtest.h>

#include "InspectorRegistry.h"
#include "Inspectors/RetargetMapInspector.h"

#include "Animation/RetargetMap.h"
#include "AssetCore/GUID.h"
#include "Assets/AssetManager.h"
#include "Core/Engine.h"
#include "UI/Controls/InspectorNotice.h"
#include "UI/Controls/Label.h"
#include "UI/Controls/TextArea.h"
#include "UI/UIElement.h"

#include "../TestTempDir.h"

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <system_error>
#include <vector>

using namespace GameEngine;

namespace
{

// The text of each error notice under `root`, in tree order.
void CollectErrorNotices(UIElement* root, std::vector<std::string>& out)
{
    if (auto* notice = dynamic_cast<EditorUI::InspectorNotice*>(root))
    {
        if (!notice->HasClass("inspector-notice-error"))
            return;
        std::vector<UIElement*> stack{notice};
        while (!stack.empty())
        {
            UIElement* element = stack.back();
            stack.pop_back();
            if (auto* label = dynamic_cast<Label*>(element); label && label->HasClass("inspector-notice-text"))
                out.push_back(label->GetText());
            for (const auto& child : element->GetChildren())
                stack.push_back(child.get());
        }
        return;
    }
    for (const auto& child : root->GetChildren())
        CollectErrorNotices(child.get(), out);
}

// The text of each label and the value of each op params text area under `root`.
void CollectTexts(UIElement* root, std::vector<std::string>& labels, std::vector<std::string>& params)
{
    if (auto* label = dynamic_cast<Label*>(root))
        labels.push_back(label->GetText());
    if (auto* area = dynamic_cast<TextArea*>(root); area && area->HasClass("retarget-map-op-params"))
        params.push_back(area->GetValue());
    for (const auto& child : root->GetChildren())
        CollectTexts(child.get(), labels, params);
}

// A map and the inspector built for it; the map lives as long as the inspector's handlers.
struct InspectedMap
{
    std::unique_ptr<Animation::RetargetMap> Map;
    std::unique_ptr<UIElement> Root;
};

class RetargetMapInspectorTests : public ::testing::Test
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
        s_Root = TestUtils::MakeUniqueTempDirectory("retarget_map_inspector");
        std::filesystem::create_directories(s_Root);
        AssetSourceDesc source{};
        source.Alias = "retargetmapinspector";
        source.Root = s_Root;
        ASSERT_TRUE(engine.GetAssetManager().RegisterSource(source));
        RegisterRetargetMapInspector();
    }

    static void TearDownTestSuite()
    {
        std::error_code ec;
        std::filesystem::remove_all(s_Root, ec);
    }

    // A model file the registry records; the inspector only reads its record.
    static GUID RecordedModel(const std::string& fileName)
    {
        const std::filesystem::path path = s_Root / fileName;
        std::ofstream(path, std::ios::binary) << "glTF";
        const GUID guid = EngineCore::GetInstance().GetAssetManager().ResolveAssetGuid(path);
        EXPECT_FALSE(guid.IsNull()) << "the registry did not take " << path.string();
        return guid;
    }

    // The inspector built for a map with these two models and this op stack.
    static InspectedMap Inspect(const GUID& sourceModel, const GUID& targetModel,
                                std::vector<Animation::OpStackEntry> ops = {})
    {
        InspectedMap inspected{std::make_unique<Animation::RetargetMap>(GUID::Generate(), s_Root / "Map.retargetmap.json"),
                               std::make_unique<UIElement>()};
        inspected.Map->SetSourceModelRef(sourceModel);
        inspected.Map->SetTargetModelRef(targetModel);
        inspected.Map->OpStackMutable() = std::move(ops);
        InspectorFn* inspector = InspectorRegistry::Get().TryGetAssetInspector(AssetType::RetargetMap);
        EXPECT_NE(inspector, nullptr);
        InspectorContext ctx{};
        ctx.Parent = inspected.Root.get();
        ctx.Object = static_cast<Asset*>(inspected.Map.get());
        if (inspector)
            (*inspector)(ctx);
        return inspected;
    }

    // The error notices the inspector shows for a map with these two models.
    static std::vector<std::string> ErrorNotices(const GUID& sourceModel, const GUID& targetModel)
    {
        const InspectedMap inspected = Inspect(sourceModel, targetModel);
        std::vector<std::string> texts;
        CollectErrorNotices(inspected.Root.get(), texts);
        return texts;
    }

    static inline std::filesystem::path s_Root;
};

} // namespace

TEST_F(RetargetMapInspectorTests, AMapBetweenTwoRecordedModelsShowsNoErrorAndNamesTheModels)
{
    const GUID fox = RecordedModel("Fox.glb");
    const GUID duck = RecordedModel("Duck.glb");
    EXPECT_TRUE(ErrorNotices(fox, duck).empty());
    const InspectedMap inspected = Inspect(fox, duck);
    std::vector<std::string> labels, params;
    CollectTexts(inspected.Root.get(), labels, params);
    EXPECT_NE(std::find(labels.begin(), labels.end(), "Source model: Fox"), labels.end());
    EXPECT_NE(std::find(labels.begin(), labels.end(), "Target model: Duck"), labels.end());
}

TEST_F(RetargetMapInspectorTests, AnOpWithNoParamsShowsNoParamsText)
{
    const std::vector<Animation::OpStackEntry> ops = {{"FootLock", nlohmann::json()},
                                                      {"LookAt", nlohmann::json{{"weight", 0.5}}},
                                                      {"FootLock", nlohmann::json::object()}};
    const InspectedMap inspected = Inspect(RecordedModel("Fox4.glb"), RecordedModel("Duck4.glb"), ops);
    std::vector<std::string> labels, params;
    CollectTexts(inspected.Root.get(), labels, params);
    ASSERT_EQ(params.size(), 2u);
    EXPECT_EQ(nlohmann::json::parse(params[0]), ops[1].Params);
    EXPECT_EQ(params[1], "{}");
}

TEST_F(RetargetMapInspectorTests, AModelIdThatNamesNoAssetShowsOneErrorNamingTheModelAndTheId)
{
    const GUID gone = GUID::Generate();
    const std::vector<std::string> notices = ErrorNotices(RecordedModel("Fox2.glb"), gone);
    ASSERT_EQ(notices.size(), 1u);
    EXPECT_NE(notices[0].find("target model"), std::string::npos) << notices[0];
    EXPECT_NE(notices[0].find(gone.ToString()), std::string::npos) << notices[0];
    EXPECT_NE(notices[0].find("not in the project"), std::string::npos) << notices[0];
}

TEST_F(RetargetMapInspectorTests, AModelThatIsNotSetShowsOnlyTheNotSetError)
{
    const std::vector<std::string> notices = ErrorNotices(RecordedModel("Fox3.glb"), GUID());
    ASSERT_EQ(notices.size(), 1u);
    EXPECT_NE(notices[0].find("is not set"), std::string::npos) << notices[0];
    const InspectedMap inspected = Inspect(RecordedModel("Fox5.glb"), GUID());
    std::vector<std::string> labels, params;
    CollectTexts(inspected.Root.get(), labels, params);
    EXPECT_NE(std::find(labels.begin(), labels.end(), "Target model: not set"), labels.end());
}

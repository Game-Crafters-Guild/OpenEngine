// The retarget map inspector: two fields hold the map's two models and save a new choice; a model that is not set, or
// a model id that names no asset in the project, is an error notice; an op with no params shows no params text.

#include <gtest/gtest.h>

#include "InspectorRegistry.h"
#include "Inspectors/RetargetMapInspector.h"

#include "Animation/RetargetMap.h"
#include "AssetCore/AssetSave.h"
#include "AssetCore/GUID.h"
#include "Assets/AssetManager.h"
#include "Assets/AssetRegistry.h"
#include "Assets/FollowedAssetPath.h"
#include "Core/Engine.h"
#include "Editor/DragDropPayloads.h"
#include "FileSystem/SharedFileRead.h"
#include "UI/AssetField.h"
#include "UI/Controls/Button.h"
#include "UI/Controls/InspectorNotice.h"
#include "UI/Controls/Label.h"
#include "UI/Controls/TextArea.h"
#include "UI/Interaction/DropTarget.h"
#include "UI/UIElement.h"
#include "UI/UIEvents.h"
#include "UI/UIManager.h"
#include "UI/UiDispatcher.h"
#include "UndoRedo/UndoRedoService.h"

#include "../ScopedReadOnlyFile.h"
#include "../ScopedUnreadableFile.h"
#include "../TestTempDir.h"
#include "Assets/SourceAssetSaveFailure.h"
#include "SceneViewNoticeRecorder.h"
#include "UIElementSearch.h"

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <memory>
#include <optional>
#include <string>
#include <system_error>
#include <utility>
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

// The asset fields under `root`, in tree order: the source model and the target model.
void CollectAssetFields(UIElement* root, std::vector<AssetField*>& out)
{
    if (auto* field = dynamic_cast<AssetField*>(root))
        out.push_back(field);
    for (const auto& child : root->GetChildren())
        CollectAssetFields(child.get(), out);
}

// A map and the inspector built for it; the map lives as long as the inspector's handlers.
struct InspectedMap
{
    std::shared_ptr<Animation::RetargetMap> Map;
    std::unique_ptr<UIElement> Root;
};

UI::Interaction::DropRequest DropOf(const std::filesystem::path& file)
{
    UI::Interaction::DropRequest request;
    request.payload = UI::Interaction::DragPayload::Create(Editor::AssetPathsDragPayload{{file}, {}, false});
    return request;
}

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
                                std::vector<Animation::OpStackEntry> ops = {}, Editor::UndoRedoService* undo = nullptr,
                                const std::filesystem::path& file = s_Root / "Map.retargetmap.json")
    {
        // The map is a new one, so the file of the test before goes.
        std::filesystem::remove(file);
        InspectedMap inspected{std::make_shared<Animation::RetargetMap>(GUID::Generate(), file),
                               std::make_unique<UIElement>()};
        inspected.Map->SetSourceModelRef(sourceModel);
        inspected.Map->SetTargetModelRef(targetModel);
        inspected.Map->OpStackMutable() = std::move(ops);
        InspectorFn* inspector = InspectorRegistry::Get().TryGetAssetInspector(AssetType::RetargetMap);
        EXPECT_NE(inspector, nullptr);
        InspectorContext ctx{};
        ctx.Parent = inspected.Root.get();
        ctx.Object = static_cast<Asset*>(inspected.Map.get());
        ctx.Undo = undo;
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

TEST_F(RetargetMapInspectorTests, AMapBetweenTwoRecordedModelsShowsNoErrorAndItsModels)
{
    const GUID fox = RecordedModel("Fox.glb");
    const GUID duck = RecordedModel("Duck.glb");
    EXPECT_TRUE(ErrorNotices(fox, duck).empty());
    const InspectedMap inspected = Inspect(fox, duck);
    std::vector<AssetField*> models;
    CollectAssetFields(inspected.Root.get(), models);
    ASSERT_EQ(models.size(), 2u);
    EXPECT_EQ(models[0]->GetValue(), fox);
    EXPECT_EQ(models[1]->GetValue(), duck);
}

// A map that names a wrong model is corrected by a drop of the right model on its field. The file has the new pair, and
// each choice is one undo step.
TEST_F(RetargetMapInspectorTests, AModelThatIsDroppedOnAFieldIsSavedInTheMapAsOneUndoStep)
{
    Editor::UndoRedoService undo;
    const GUID fox = RecordedModel("Fox6.glb");
    const GUID duck = RecordedModel("Duck6.glb");
    const GUID goose = RecordedModel("Goose6.glb");
    const InspectedMap inspected = Inspect(goose, goose, {}, &undo);
    AssetManager& assets = EngineCore::GetInstance().GetAssetManager();
    assets.RegisterLoadedAsset(inspected.Map->GetGUID(), inspected.Map);
    std::vector<AssetField*> models;
    CollectAssetFields(inspected.Root.get(), models);
    ASSERT_EQ(models.size(), 2u);
    models[0]->PerformDrop(DropOf(s_Root / "Fox6.glb"));
    models[1]->PerformDrop(DropOf(s_Root / "Duck6.glb"));

    Animation::RetargetMap saved(GUID::Generate(), inspected.Map->GetPath());
    ASSERT_TRUE(saved.Load());
    EXPECT_EQ(saved.SourceModelRef(), fox);
    EXPECT_EQ(saved.TargetModelRef(), duck);

    EXPECT_EQ(undo.GetUndoCount(), 2u);
    undo.Undo();
    ASSERT_TRUE(saved.Load());
    EXPECT_EQ(saved.SourceModelRef(), fox);
    EXPECT_EQ(saved.TargetModelRef(), goose);
    undo.Undo();
    ASSERT_TRUE(saved.Load());
    EXPECT_EQ(saved.SourceModelRef(), goose);
    undo.Clear();
    assets.UnregisterLoadedAsset(inspected.Map->GetGUID());
}

TEST_F(RetargetMapInspectorTests, AnUndoAfterAFailedReloadChangesNeitherTheFileNorTheMap)
{
    Editor::UndoRedoService undo;
    const GUID duck = RecordedModel("Duck7.glb");
    const GUID goose = RecordedModel("Goose7.glb");
    const InspectedMap inspected = Inspect(goose, goose, {}, &undo);
    AssetManager& assets = EngineCore::GetInstance().GetAssetManager();
    assets.RegisterLoadedAsset(inspected.Map->GetGUID(), inspected.Map);
    std::vector<AssetField*> models;
    CollectAssetFields(inspected.Root.get(), models);
    ASSERT_EQ(models.size(), 2u);
    models[1]->PerformDrop(DropOf(s_Root / "Duck7.glb"));
    ASSERT_EQ(inspected.Map->TargetModelRef(), duck);
    ASSERT_EQ(undo.GetUndoCount(), 1u);

    const std::filesystem::path file = inspected.Map->GetPath();
    String saved;
    ASSERT_TRUE(ReadFileTextShared(file, saved));
    const std::string merged = "<<<<<<< HEAD\n" + std::string(saved);
    std::ofstream(file, std::ios::binary) << merged;
    ASSERT_EQ(inspected.Map->Reload(), ReloadOutcome::Failed);
    const GUID source = inspected.Map->SourceModelRef();
    const GUID target = inspected.Map->TargetModelRef();
    ASSERT_NE(source, goose) << "premise: a map that did not load holds less than its file";

    undo.Undo();
    String after;
    ASSERT_TRUE(ReadFileTextShared(file, after));
    EXPECT_EQ(std::string(after), merged);
    EXPECT_EQ(inspected.Map->SourceModelRef(), source);
    EXPECT_EQ(inspected.Map->TargetModelRef(), target);
    undo.Clear();
    assets.UnregisterLoadedAsset(inspected.Map->GetGUID());
}

// A pull changes the map after a pick of a model, and the editor reads it. The undo of the pick keeps a model that the
// pull chose, and it takes back the pick when the pull changed something else in the map.
TEST_F(RetargetMapInspectorTests, AnUndoOfAModelKeepsTheModelsOfAPull)
{
    const GUID duck = RecordedModel("Duck8.glb");
    const GUID goose = RecordedModel("Goose8.glb");
    const GUID swan = RecordedModel("Swan8.glb");
    AssetManager& assets = EngineCore::GetInstance().GetAssetManager();
    enum class Pull
    {
        Source,
        Target,
        TheModelOfBefore,
        AnOp,
    };
    for (const Pull pull : {Pull::Source, Pull::Target, Pull::TheModelOfBefore, Pull::AnOp})
    {
        SCOPED_TRACE(static_cast<int>(pull));
        Editor::UndoRedoService undo;
        const InspectedMap inspected = Inspect(goose, goose, {}, &undo);
        assets.RegisterLoadedAsset(inspected.Map->GetGUID(), inspected.Map);
        std::vector<AssetField*> models;
        CollectAssetFields(inspected.Root.get(), models);
        ASSERT_EQ(models.size(), 2u);
        models[1]->PerformDrop(DropOf(s_Root / "Duck8.glb"));
        ASSERT_EQ(undo.GetUndoCount(), 1u);

        const std::filesystem::path file = inspected.Map->GetPath();
        Animation::RetargetMap other(GUID::Generate(), file);
        ASSERT_TRUE(other.Load());
        if (pull == Pull::Source)
            other.SetSourceModelRef(swan);
        else if (pull != Pull::AnOp)
            other.SetTargetModelRef(pull == Pull::Target ? swan : goose);
        else
            other.OpStackMutable().push_back({"FootLock", nlohmann::json::object()});
        ASSERT_TRUE(other.SaveToPath(file));
        ASSERT_EQ(inspected.Map->Reload(), ReloadOutcome::Reloaded);

        const bool isRefused = pull == Pull::Source || pull == Pull::Target;
        EXPECT_EQ(undo.Undo(), !isRefused);
        EXPECT_EQ(undo.GetRefusal().has_value(), isRefused);
        EXPECT_EQ(undo.GetUndoCount(), isRefused ? 1u : 0u);
        Animation::RetargetMap stored(GUID::Generate(), file);
        ASSERT_TRUE(stored.Load());
        EXPECT_EQ(stored.SourceModelRef(), pull == Pull::Source ? swan : goose);
        EXPECT_EQ(stored.TargetModelRef(), pull == Pull::Target ? swan : pull == Pull::Source ? duck : goose);
        EXPECT_EQ(stored.OpStack().size(), pull == Pull::AnOp ? 1u : 0u);
        undo.Clear();
        assets.UnregisterLoadedAsset(inspected.Map->GetGUID());
    }
}

// The editor lets the map of a step go and loads its file again. A file that was away for a while has another GUID
// then. The undo changes the map that is loaded from the file now, and the file alone when none is loaded.
TEST_F(RetargetMapInspectorTests, AnUndoOfAModelFindsTheMapByItsFile)
{
    const GUID duck = RecordedModel("Duck11.glb");
    const GUID goose = RecordedModel("Goose11.glb");
    ASSERT_NE(duck, goose);
    AssetManager& assets = EngineCore::GetInstance().GetAssetManager();
    for (const bool isLoadedAgain : {true, false})
    {
        SCOPED_TRACE(isLoadedAgain ? "loaded again" : "not loaded");
        Editor::UndoRedoService undo;
        const InspectedMap inspected = Inspect(goose, goose, {}, &undo);
        assets.RegisterLoadedAsset(inspected.Map->GetGUID(), inspected.Map);
        std::vector<AssetField*> models;
        CollectAssetFields(inspected.Root.get(), models);
        ASSERT_EQ(models.size(), 2u);
        models[1]->PerformDrop(DropOf(s_Root / "Duck11.glb"));
        ASSERT_EQ(undo.GetUndoCount(), 1u);
        assets.UnregisterLoadedAsset(inspected.Map->GetGUID());

        const std::filesystem::path file = inspected.Map->GetPath();
        const GUID guid = assets.ResolveAssetGuid(file);
        ASSERT_FALSE(guid.IsNull());
        ASSERT_NE(guid, inspected.Map->GetGUID());
        const auto again = std::make_shared<Animation::RetargetMap>(guid, file);
        ASSERT_TRUE(again->Load());
        if (isLoadedAgain)
            assets.RegisterLoadedAsset(guid, again);

        EXPECT_TRUE(undo.Undo()) << undo.GetLastError();
        Animation::RetargetMap stored(GUID::Generate(), file);
        ASSERT_TRUE(stored.Load());
        EXPECT_EQ(stored.TargetModelRef(), goose);
        EXPECT_EQ(again->TargetModelRef(), isLoadedAgain ? goose : duck);
        EXPECT_TRUE(inspected.Map->TargetModelRef().IsNull()) << "the step wrote into a map that the manager unloaded";
        undo.Clear();
        if (isLoadedAgain)
            assets.UnregisterLoadedAsset(guid);
    }
}

// The user deletes the map without a way back, and another map gets its name. The undo of a pick leaves that map alone
// and tells the user.
TEST_F(RetargetMapInspectorTests, AnUndoOfAModelLeavesAnotherMapWithTheNameAlone)
{
    const GUID goose = RecordedModel("Goose12.glb");
    ASSERT_NE(RecordedModel("Duck12.glb"), goose);
    AssetManager& assets = EngineCore::GetInstance().GetAssetManager();
    Editor::UndoRedoService undo;
    std::vector<std::string> told;
    undo.SetSkippedStepNotice([&told](const std::string& text) { told.push_back(text); });
    const InspectedMap inspected = Inspect(goose, goose, {}, &undo);
    assets.RegisterLoadedAsset(inspected.Map->GetGUID(), inspected.Map);
    std::vector<AssetField*> models;
    CollectAssetFields(inspected.Root.get(), models);
    ASSERT_EQ(models.size(), 2u);
    models[1]->PerformDrop(DropOf(s_Root / "Duck12.glb"));
    ASSERT_EQ(undo.GetUndoCount(), 1u);

    const std::filesystem::path file = inspected.Map->GetPath();
    Editor::FollowedAssetPath::DeletedPaths deleted;
    deleted.Hold(&assets, file);
    std::filesystem::remove(file);
    Animation::RetargetMap other(GUID::Generate(), file);
    other.SetSourceModelRef(goose);
    other.SetTargetModelRef(goose);
    other.OpStackMutable().push_back({"FootLock", nlohmann::json::object()});
    ASSERT_TRUE(other.SaveToPath(file));
    String before;
    ASSERT_TRUE(ReadFileTextShared(file, before));

    EXPECT_TRUE(undo.Undo()) << undo.GetLastError();
    String after;
    ASSERT_TRUE(ReadFileTextShared(file, after));
    EXPECT_EQ(std::string(after), std::string(before));
    ASSERT_EQ(told.size(), 1u);
    EXPECT_NE(told.front().find("another file has its name now"), std::string::npos) << told.front();
    undo.Clear();
    assets.UnregisterLoadedAsset(inspected.Map->GetGUID());
}

// Another program deletes the file of a loaded map. The undo of a pick makes it again with the name that it had, and
// the map can be saved after it.
TEST_F(RetargetMapInspectorTests, AnUndoThatMakesADeletedMapAgainKeepsTheLettersOfItsName)
{
    const GUID goose = RecordedModel("Goose13.glb");
    ASSERT_NE(RecordedModel("Duck13.glb"), goose);
    AssetManager& assets = EngineCore::GetInstance().GetAssetManager();
    Editor::UndoRedoService undo;
    const std::filesystem::path file = s_Root / "Map.retargetmap.json";
    const InspectedMap inspected = Inspect(goose, goose, {}, &undo, file);
    ASSERT_EQ(inspected.Map->Save(), SaveAnswer::Saved);
    assets.RegisterLoadedAsset(inspected.Map->GetGUID(), inspected.Map);
    std::vector<AssetField*> models;
    CollectAssetFields(inspected.Root.get(), models);
    ASSERT_EQ(models.size(), 2u);
    models[1]->PerformDrop(DropOf(s_Root / "Duck13.glb"));
    ASSERT_EQ(undo.GetUndoCount(), 1u);
    ASSERT_TRUE(std::filesystem::remove(file));

    EXPECT_FALSE(undo.Undo());
    const std::optional<Editor::UndoRedoService::ReplayRefusal> refusal = undo.GetRefusal();
    ASSERT_TRUE(refusal);
    EXPECT_EQ(refusal->Text, "'Map.retargetmap.json' is gone. Undo would make it again.");
    EXPECT_TRUE(undo.ReplayAnyway(*refusal)) << undo.GetLastError();
    std::vector<std::string> names;
    for (const auto& entry : std::filesystem::directory_iterator(s_Root))
        names.push_back(entry.path().filename().string());
    EXPECT_NE(std::ranges::find(names, "Map.retargetmap.json"), names.end());
    EXPECT_EQ(inspected.Map->TargetModelRef(), goose);
    EXPECT_EQ(inspected.Map->Save(), SaveAnswer::Saved) << "the map does not know the file that the undo made";
    undo.Clear();
    assets.UnregisterLoadedAsset(inspected.Map->GetGUID());
}

// No character plays a clip of its own model through a map, so a map between one model and itself is an error.
TEST_F(RetargetMapInspectorTests, AMapThatNamesOneModelTwiceShowsOneError)
{
    const GUID fox = RecordedModel("Fox7.glb");
    const std::vector<std::string> notices = ErrorNotices(fox, fox);
    ASSERT_EQ(notices.size(), 1u);
    EXPECT_NE(notices[0].find("are one model"), std::string::npos) << notices[0];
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
    std::vector<AssetField*> models;
    CollectAssetFields(inspected.Root.get(), models);
    ASSERT_EQ(models.size(), 2u);
    EXPECT_TRUE(models[1]->GetValue().IsNull());
}

// A merge leaves its conflict markers in the map's file, and the editor reloads it. An edit does not write over the
// merge and does not stay in memory.
TEST_F(RetargetMapInspectorTests, AnEditAfterAFailedReloadKeepsTheFile)
{
    const InspectedMap inspected = Inspect(GUID(), GUID());
    const std::filesystem::path file = inspected.Map->GetPath();
    ASSERT_TRUE(inspected.Map->SaveToPath(file));
    const auto textOfFile = [&file]()
    {
        String text;
        EXPECT_TRUE(ReadFileTextShared(file, text));
        return std::string(text);
    };
    const std::string merged = "<<<<<<< HEAD\n" + textOfFile();
    std::ofstream(file, std::ios::binary) << merged;
    ASSERT_EQ(inspected.Map->Reload(), ReloadOutcome::Failed);

    std::vector<Button*> buttons;
    EditorTesting::CollectAll<Button>(*inspected.Root, buttons);
    const auto add = std::ranges::find_if(buttons, [](const Button* button)
                                          { return button->HasClass("retarget-map-op-add-btn"); });
    ASSERT_NE(add, buttons.end());
    UIEvent click{};
    click.Id = kEventButtonClick;
    (*add)->DispatchEvent(click);
    EXPECT_EQ(textOfFile(), merged);
    EXPECT_TRUE(inspected.Map->OpStack().empty()) << "the inspector shows an op that no file has";
}

// The map's file cannot be written: a model drop leaves the file and the map as they were, adds no undo step, and the
// Editor says so once.
TEST_F(RetargetMapInspectorTests, AModelDropThatCannotWriteTheFileKeepsTheMapAndSaysSo)
{
    Editor::UndoRedoService undo;
    const GUID goose = RecordedModel("Goose8.glb");
    ASSERT_NE(RecordedModel("Duck8.glb"), goose);
    const InspectedMap inspected = Inspect(goose, goose, {}, &undo);
    AssetManager& assets = EngineCore::GetInstance().GetAssetManager();
    assets.RegisterLoadedAsset(inspected.Map->GetGUID(), inspected.Map);
    const std::filesystem::path file = inspected.Map->GetPath();
    ASSERT_TRUE(inspected.Map->SaveToPath(file));
    String before;
    ASSERT_TRUE(ReadFileTextShared(file, before));
    std::vector<AssetField*> models;
    CollectAssetFields(inspected.Root.get(), models);
    ASSERT_EQ(models.size(), 2u);
    Editor::TestStubs::SceneViewNoticeCount() = 0;
    Editor::TestStubs::LastSceneViewNotice().clear();
    {
        const TestUtils::ScopedReadOnlyFile readOnly(file);
        models[1]->PerformDrop(DropOf(s_Root / "Duck8.glb"));
    }
    Editor::NoteSourceAssetSaved(file);

    String after;
    ASSERT_TRUE(ReadFileTextShared(file, after));
    EXPECT_EQ(std::string(after), std::string(before));
    EXPECT_EQ(inspected.Map->TargetModelRef(), goose) << "the inspector shows a model that no file has";
    EXPECT_EQ(undo.GetUndoCount(), 0u);
    EXPECT_EQ(Editor::TestStubs::SceneViewNoticeCount(), 1u);
    const std::string& notice = Editor::TestStubs::LastSceneViewNotice();
    EXPECT_NE(notice.find("Retarget Map: cannot write"), std::string::npos) << notice;
    EXPECT_NE(notice.find("the file is as it was. Make"), std::string::npos) << notice;
    undo.Clear();
    assets.UnregisterLoadedAsset(inspected.Map->GetGUID());
}

// Another program holds the map's file, so nobody knows if it changed, and a reload cannot give the old model back. The
// drop is refused before it changes the map, and it works when the file reads again.
TEST_F(RetargetMapInspectorTests, AModelDropWhileTheFileDoesNotReadChangesNothing)
{
    Editor::UndoRedoService undo;
    const GUID goose = RecordedModel("Goose10.glb");
    const GUID duck = RecordedModel("Duck10.glb");
    ASSERT_NE(duck, goose);
    InspectedMap inspected = Inspect(goose, goose, {}, &undo);
    UIManager ui{nullptr}; // the inspector is built again in the next frame
    ui.SetRoot(std::move(inspected.Root));
    AssetManager& assets = EngineCore::GetInstance().GetAssetManager();
    assets.RegisterLoadedAsset(inspected.Map->GetGUID(), inspected.Map);
    const std::filesystem::path file = inspected.Map->GetPath();
    ASSERT_TRUE(inspected.Map->SaveToPath(file));
    std::vector<AssetField*> models;
    CollectAssetFields(ui.GetRootElement(), models);
    ASSERT_EQ(models.size(), 2u);
    bool isHeld = false;
    {
        const TestUtils::ScopedUnreadableFile held(file);
        isHeld = held.Holds();
        if (isHeld)
            models[1]->PerformDrop(DropOf(s_Root / "Duck10.glb"));
    }
    Editor::NoteSourceAssetSaved(file);
    EXPECT_EQ(inspected.Map->TargetModelRef(), goose) << "the map keeps a model that no file has";
    EXPECT_EQ(undo.GetUndoCount(), 0u);

    ui.GetDispatcher()->Drain();
    models.clear();
    CollectAssetFields(ui.GetRootElement(), models);
    ASSERT_EQ(models.size(), 2u);
    EXPECT_EQ(models[1]->GetValue(), goose) << "the field shows a model that the map does not have";
    models[1]->PerformDrop(DropOf(s_Root / "Duck10.glb"));
    EXPECT_EQ(inspected.Map->TargetModelRef(), duck);
    EXPECT_EQ(undo.GetUndoCount(), 1u);
    undo.Clear();
    assets.UnregisterLoadedAsset(inspected.Map->GetGUID());
    if (!isHeld)
        GTEST_SKIP() << "This user can read each file.";
}

// The map's file cannot be written: an undo of a model drop is refused, and the map keeps the model its file names.
TEST_F(RetargetMapInspectorTests, AnUndoThatCannotWriteTheFileKeepsTheMapAsItsFileHasIt)
{
    Editor::UndoRedoService undo;
    const GUID goose = RecordedModel("Goose9.glb");
    const GUID duck = RecordedModel("Duck9.glb");
    ASSERT_NE(duck, goose);
    const InspectedMap inspected = Inspect(goose, goose, {}, &undo);
    AssetManager& assets = EngineCore::GetInstance().GetAssetManager();
    assets.RegisterLoadedAsset(inspected.Map->GetGUID(), inspected.Map);
    std::vector<AssetField*> models;
    CollectAssetFields(inspected.Root.get(), models);
    ASSERT_EQ(models.size(), 2u);
    models[1]->PerformDrop(DropOf(s_Root / "Duck9.glb"));
    ASSERT_EQ(inspected.Map->TargetModelRef(), duck);
    ASSERT_EQ(undo.GetUndoCount(), 1u);
    const std::filesystem::path file = inspected.Map->GetPath();
    String before;
    ASSERT_TRUE(ReadFileTextShared(file, before));

    {
        const TestUtils::ScopedReadOnlyFile readOnly(file);
        undo.Undo();
    }
    Editor::NoteSourceAssetSaved(file);

    String after;
    ASSERT_TRUE(ReadFileTextShared(file, after));
    EXPECT_EQ(std::string(after), std::string(before));
    EXPECT_EQ(inspected.Map->TargetModelRef(), duck) << "the inspector shows a model that no file has";
    EXPECT_EQ(undo.GetUndoCount(), 1u);
    undo.Clear();
    assets.UnregisterLoadedAsset(inspected.Map->GetGUID());
}

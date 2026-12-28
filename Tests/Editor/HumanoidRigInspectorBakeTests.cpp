// The Humanoid Rig inspector's "Bake from clip frame" row: a clip field, a time and the Bake button. A bake writes the
// clip's rotations into the rig as one undo step; a clip with no track of the rig's bone names bakes nothing and says why.
// The bake finds the clip's model by GUID or by path; a clip whose model is not in the project, or did not load, bakes
// and says so. Also the source bone field of a body slot: an empty name that stays empty is no edit.
#include "Inspectors/HumanoidRigInspector.h"

#include "InspectorRegistry.h"

#include "Animation/AnimationClip.h"
#include "Animation/HumanBone.h"
#include "Animation/Humanoid/HumanoidRig.h"
#include "Animation/Skeleton/SkeletonData.h"
#include "AssetCore/AssetRegistry.h"
#include "AssetCore/AssetTypes.h"
#include "AssetCore/GUID.h"
#include "Assets/AssetManager.h"
#include "Assets/AssetRegistry.h"
#include "Assets/ModelAsset.h"
#include "Core/Application.h"
#include "Core/Engine.h"
#include "ECSModules/Rendering/ClipStore.h"
#include "ECSModules/Rendering/SkeletonStore.h"
#include "Editor/DragDropPayloads.h"
#include "FileSystem/SharedFileRead.h"
#include "Input/KeyCodes.h"
#include "Scripting/ScriptsConfig.h"
#include "Types/PathUtils.h"
#include "UI/AssetField.h"
#include "UI/Controls/Button.h"
#include "UI/Controls/FloatField.h"
#include "UI/Controls/Label.h"
#include "UI/Controls/TextField.h"
#include "UI/Interaction/DropTarget.h"
#include "UI/UIElement.h"
#include "UI/UIEvents.h"
#include "UI/UIManager.h"
#include "UndoRedo/UndoRedoService.h"

#include "Assets/SourceAssetSaveFailure.h"
#include "InspectorLayoutFixture.h"
#include "SceneViewNoticeRecorder.h"
#include "ScopedReadOnlyFile.h"
#include "ScopedUnreadableFile.h"
#include "TestTempDir.h"

#include <cmath>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <vector>

#include <gtest/gtest.h>

using namespace GameEngine;
using InspectorLayoutTesting::FindByClass;

namespace
{

constexpr float kHalfAngle = 0.5f * 30.0f * 3.14159265f / 180.0f;

// A model whose load request is in flight: the asset manager holds it in the Loading state.
class ModelInFlight final : public ModelAsset
{
  public:
    using ModelAsset::ModelAsset;
    void StartLoad() { SetState(AssetState::Loading); }
};

void InitializeEditorEngine()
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

// A rotation track named `trackName` of skeleton bone `boneIndex`: no turn at 0 s, `halfAngle` * 2 radians about X
// at 1 s.
Animation::AnimChannel MakeTrack(const std::string& trackName, uint32 boneIndex, float halfAngle)
{
    Animation::AnimChannel channel;
    channel.boneIndex = boneIndex;
    channel.targetName = trackName;
    channel.path = Animation::AnimPath::Rotation;
    channel.interp = Animation::AnimInterp::Linear;
    Animation::AnimKeyframe key{};
    key.rotation[3] = 1.0f;
    channel.keys.push_back(key);
    key.time = 1.0f;
    key.rotation[0] = std::sin(halfAngle);
    key.rotation[3] = std::cos(halfAngle);
    channel.keys.push_back(key);
    return channel;
}

// A clip of 1 s with the tracks `channels`.
std::shared_ptr<Animation::AnimationClip> MakeClipOfTracks(std::vector<Animation::AnimChannel> channels)
{
    auto clip = std::make_shared<Animation::AnimationClip>(GUID::Generate(), std::filesystem::path("test://bake.anim"));
    clip->SetChannelsAndDurationForTest(std::move(channels), 1.0f);
    return clip;
}

// A clip with one rotation track named `trackName`: no turn at 0 s, 30 degrees about X at 1 s.
std::shared_ptr<Animation::AnimationClip> MakeClip(const std::string& trackName)
{
    return MakeClipOfTracks({MakeTrack(trackName, 0, kHalfAngle)});
}

void Click(Button& button)
{
    UIEvent event{};
    event.Id = kEventButtonClick;
    event.Target = &button;
    event.CurrentTarget = &button;
    button.DispatchEvent(event);
}

class HumanoidRigInspectorBakeTest : public ::testing::Test
{
protected:
    static void SetUpTestSuite()
    {
        InitializeEditorEngine();
        RegisterHumanoidRigInspector();
    }

    void SetUp() override
    {
        m_TempDir = std::make_unique<TestUtils::ScopedTempDir>(TestUtils::MakeUniqueTempDirectory("ge_humanoid_rig_bake"));
        m_Manager.SetRoot(std::make_unique<UIElement>());
        auto container = std::make_unique<UIElement>("div");
        m_Parent = container.get();
        m_Manager.GetRootElement()->AddChild(std::move(container));

        m_Rig = std::make_unique<Animation::HumanoidRig>(GUID::Generate(), m_TempDir->Path() / "body.humanoidrig.json");
        Animation::HumanoidBoneMapping spine;
        spine.Canonical = Animation::HumanBone::Spine;
        spine.SourceBoneName = "src:Spine";
        m_Rig->BoneMapMutable().push_back(spine);
        ASSERT_TRUE(m_Rig->SaveToPath(m_Rig->GetPath()));

        InspectorFn* inspector = InspectorRegistry::Get().TryGetAssetInspector(AssetType::HumanoidRig);
        ASSERT_NE(inspector, nullptr);
        InspectorContext context{};
        context.Parent = m_Parent;
        context.Object = m_Rig.get();
        context.Undo = &m_Undo;
        (*inspector)(context);
    }

    void TearDown() override
    {
        AssetManager& assets = EngineCore::GetInstance().GetAssetManager();
        for (const GUID& guid : m_LoadedGuids)
            assets.UnregisterLoadedAsset(guid);
        AssetRegistry& registry = assets.GetRegistry();
        for (const GUID& guid : m_RegisteredGuids)
            registry.UnregisterAsset(guid);
        m_Manager.GetDispatcher()->Drain();
        m_Rig.reset();
        m_TempDir.reset();
    }

    // Registers a clip file whose clip is `clip`, and drops it on the row's clip field.
    void ChooseClip(const std::shared_ptr<Animation::AnimationClip>& clip)
    {
        const std::filesystem::path path = m_TempDir->Path() / (clip->GetGUID().ToString() + ".anim");
        std::ofstream(path) << "{}";
        AssetMetadata metadata{};
        metadata.Guid = clip->GetGUID();
        metadata.Type = AssetType::Animation;
        metadata.Name = path.stem().string();
        metadata.Extension = path.extension().string();
        metadata.Path = path;
        ASSERT_TRUE(EngineCore::GetInstance().GetAssetManager().GetRegistry().RegisterAssetMetadata(metadata));
        m_RegisteredGuids.push_back(metadata.Guid);
        Engine::Renderer::ClipStore::Instance().RegisterRuntimeClip(clip->GetGUID(), clip);

        auto* field = dynamic_cast<AssetField*>(FindByClass(m_Parent, "humanoid-rig-retargetpose-bake-clip"));
        ASSERT_NE(field, nullptr);
        UI::Interaction::DropRequest request{};
        request.payload = UI::Interaction::DragPayload::Create(Editor::AssetPathsDragPayload{{path}, {}, false});
        field->PerformDrop(request);
        ASSERT_EQ(field->GetValue(), clip->GetGUID());
    }

    // Registers a model file at `path` in the project, with no asset loaded for it.
    void RegisterModelFile(const std::filesystem::path& path, AssetMetadata& metadata)
    {
        std::ofstream(path) << "";
        metadata.Guid = GUID::Generate();
        metadata.Type = AssetType::Model;
        metadata.Name = path.stem().string();
        metadata.Extension = path.extension().string();
        metadata.Path = path;
        ASSERT_TRUE(EngineCore::GetInstance().GetAssetManager().GetRegistry().RegisterAssetMetadata(metadata));
        m_RegisteredGuids.push_back(metadata.Guid);
    }

    // Registers a loaded model file at `path` whose skeleton has two bones named "src:Spine", bone 0 and bone 1.
    void AddModelOfTwoSpines(const std::filesystem::path& path)
    {
        auto& store = Engine::Renderer::SkeletonStore::Instance();
        const uint32 skeletonId = store.CreateSkeleton(2);
        Animation::SkeletonData* skeleton = store.Get(skeletonId);
        ASSERT_NE(skeleton, nullptr);
        skeleton->BoneNames = {"src:Spine", "src:Spine"};
        skeleton->BuildBoneNameLookup();

        AssetMetadata metadata{};
        ASSERT_NO_FATAL_FAILURE(RegisterModelFile(path, metadata));
        AssetManager& assets = EngineCore::GetInstance().GetAssetManager();
        m_Model = MakeShared<ModelInFlight>(metadata.Guid, path);
        m_Model->SetSkeletonIdForTest(skeletonId);
        assets.RegisterLoadedAsset(metadata.Guid, m_Model);
        m_LoadedGuids.push_back(metadata.Guid);
    }

    void SetBakeTime(float seconds)
    {
        auto* time = dynamic_cast<FloatField*>(FindByClass(m_Parent, "humanoid-rig-retargetpose-bake-time"));
        ASSERT_NE(time, nullptr);
        time->SetValue(seconds);
        time->NotifyValueChanged();
    }

    Button* BakeButton() { return dynamic_cast<Button*>(FindByClass(m_Parent, "humanoid-rig-retargetpose-bake")); }

    std::string ResultText()
    {
        auto* label = dynamic_cast<Label*>(FindByClass(m_Parent, "humanoid-rig-retargetpose-bake-result"));
        return label ? label->GetText() : std::string();
    }

    float SpineW() const { return m_Rig->BoneMap().front().RetargetPoseRotation.GetGLM().w; }

    Editor::UndoRedoService m_Undo;
    UIManager m_Manager{nullptr};
    UIElement* m_Parent = nullptr;
    std::unique_ptr<TestUtils::ScopedTempDir> m_TempDir;
    std::unique_ptr<Animation::HumanoidRig> m_Rig;
    std::vector<GUID> m_RegisteredGuids;
    std::vector<GUID> m_LoadedGuids;
    SharedPtr<ModelInFlight> m_Model;
};

TEST_F(HumanoidRigInspectorBakeTest, BakeWritesTheClipFrameAsOneUndoStep)
{
    ASSERT_NE(BakeButton(), nullptr);
    EXPECT_FALSE(BakeButton()->IsEnabled()) << "Bake needs a clip";

    ChooseClip(MakeClip("src:Spine"));
    auto* time = dynamic_cast<FloatField*>(FindByClass(m_Parent, "humanoid-rig-retargetpose-bake-time"));
    ASSERT_NE(time, nullptr);
    time->SetValue(1.0f);
    time->NotifyValueChanged();
    ASSERT_TRUE(BakeButton()->IsEnabled());
    Click(*BakeButton());

    EXPECT_NEAR(SpineW(), std::cos(kHalfAngle), 1e-4f);
    EXPECT_NEAR(m_Rig->BoneMap().front().RetargetPoseRotation.GetGLM().x, std::sin(kHalfAngle), 1e-4f);
    EXPECT_EQ(m_Undo.GetUndoCount(), 1u);
    m_Manager.GetDispatcher()->Drain();
    EXPECT_EQ(ResultText().rfind("Baked 1 bone", 0), 0u) << ResultText();
    ASSERT_NE(BakeButton(), nullptr) << "the rebuilt row keeps its Bake button";
    EXPECT_TRUE(BakeButton()->IsEnabled()) << "the rebuilt row keeps the chosen clip";

    m_Undo.Undo();
    EXPECT_NEAR(SpineW(), 1.0f, 1e-5f) << "one undo step restores the rig";
}

// Another program changed the rig's file since the rig read it, so the bake is not saved. The line does not say that it
// baked.
TEST_F(HumanoidRigInspectorBakeTest, ABakeThatIsNotSavedSaysSo)
{
    ChooseClip(MakeClip("src:Spine"));
    SetBakeTime(1.0f);
    String text;
    ASSERT_TRUE(ReadFileTextShared(m_Rig->GetPath(), text));
    const std::string pulled = std::string(text) + "\n";
    std::ofstream(m_Rig->GetPath().OnDisk(), std::ios::binary) << pulled;
    Click(*BakeButton());

    EXPECT_NEAR(SpineW(), 1.0f, 1e-5f);
    ASSERT_TRUE(ReadFileTextShared(m_Rig->GetPath(), text));
    EXPECT_EQ(std::string(text), pulled);
    m_Manager.GetDispatcher()->Drain();
    EXPECT_EQ(ResultText().rfind("Nothing baked: the rig file could not be saved", 0), 0u) << ResultText();
}

// Another program holds the rig's file, so nobody knows if it changed, and a reload cannot give the old pose back. The
// bake is refused before it changes the rig, and it works when the file reads again.
TEST_F(HumanoidRigInspectorBakeTest, ABakeWhileTheFileDoesNotReadChangesNothing)
{
    ChooseClip(MakeClip("src:Spine"));
    SetBakeTime(1.0f);
    {
        const TestUtils::ScopedUnreadableFile held(m_Rig->GetPath());
        if (!held.Holds())
            GTEST_SKIP() << "This user can read each file.";
        Click(*BakeButton());
    }
    Editor::NoteSourceAssetSaved(m_Rig->GetPath());
    EXPECT_NEAR(SpineW(), 1.0f, 1e-5f) << "the rig keeps a pose that no file has";
    EXPECT_EQ(m_Undo.GetUndoCount(), 0u);
    m_Manager.GetDispatcher()->Drain();
    EXPECT_NE(ResultText().find("not saved"), std::string::npos) << ResultText();

    Click(*BakeButton());
    EXPECT_LT(SpineW(), 0.99f);
    EXPECT_EQ(m_Undo.GetUndoCount(), 1u);
}

// A bone with no source bone: a letter is typed, taken back, and Enter pressed. The name is empty as before, so the rig
// gets no mapping for the bone and there is no undo step. A name that stays adds both.
TEST_F(HumanoidRigInspectorBakeTest, ABoneNameThatStaysEmptyAddsNoMapping)
{
    auto* field = dynamic_cast<TextField*>(FindByClass(m_Parent, "humanoid-rig-slot-source"));
    ASSERT_NE(field, nullptr);
    ASSERT_TRUE(field->GetValue().empty()) << "the first bone of the list has a source bone";
    field->OnFocusChanged(true);
    ASSERT_TRUE(field->OnChar('x'));
    ASSERT_TRUE(field->OnKey(Input::kKeyCode_Backspace, 0, nullptr));
    ASSERT_TRUE(field->OnKey(Input::kKeyCode_Enter, 0, nullptr));
    EXPECT_EQ(m_Rig->BoneMap().size(), 1u);
    EXPECT_EQ(m_Undo.GetUndoCount(), 0u);

    ASSERT_TRUE(field->OnChar('x'));
    ASSERT_TRUE(field->OnKey(Input::kKeyCode_Enter, 0, nullptr));
    ASSERT_EQ(m_Rig->BoneMap().size(), 2u);
    EXPECT_EQ(m_Rig->BoneMap().back().SourceBoneName, "x");
    EXPECT_EQ(m_Undo.GetUndoCount(), 1u);
}

// The file names a bone with no source bone and was written by hand. X on that slot has nothing to clear, so the file
// keeps its text and there is no undo step.
TEST_F(HumanoidRigInspectorBakeTest, AClearOfAnEmptyBoneNameLeavesTheFileAsItIs)
{
    m_Rig->BoneMapMutable().front().Canonical = Animation::HumanBone::Hips;
    m_Rig->BoneMapMutable().front().SourceBoneName.clear();
    ASSERT_TRUE(m_Rig->SaveToPath(m_Rig->GetPath()));
    std::ofstream(m_Rig->GetPath().OnDisk(), std::ios::app | std::ios::binary) << "\n\n";
    ASSERT_EQ(m_Rig->Reload(), ReloadOutcome::Reloaded);
    String before;
    ASSERT_TRUE(ReadFileTextShared(m_Rig->GetPath(), before));

    auto* clear = dynamic_cast<Button*>(FindByClass(m_Parent, "humanoid-rig-slot-clear"));
    ASSERT_NE(clear, nullptr);
    Click(*clear);

    String after;
    ASSERT_TRUE(ReadFileTextShared(m_Rig->GetPath(), after));
    EXPECT_EQ(std::string(after), std::string(before));
    EXPECT_EQ(m_Undo.GetUndoCount(), 0u);
}

// A time past the clip's end bakes its last frame, and the row shows the time that was baked.
TEST_F(HumanoidRigInspectorBakeTest, ATimePastTheClipsEndBakesItsLastFrame)
{
    ChooseClip(MakeClip("src:Spine"));
    auto* time = dynamic_cast<FloatField*>(FindByClass(m_Parent, "humanoid-rig-retargetpose-bake-time"));
    ASSERT_NE(time, nullptr);
    time->SetValue(5.0f);
    time->NotifyValueChanged();
    Click(*BakeButton());

    EXPECT_NEAR(SpineW(), std::cos(kHalfAngle), 1e-4f) << "the clip's last frame turns the spine 30 degrees";
    m_Manager.GetDispatcher()->Drain();
    EXPECT_NE(ResultText().find("at 1 s."), std::string::npos) << ResultText();
    time = dynamic_cast<FloatField*>(FindByClass(m_Parent, "humanoid-rig-retargetpose-bake-time"));
    ASSERT_NE(time, nullptr);
    EXPECT_EQ(time->GetValue(), 1.0f) << "the clip is 1 s long";
}

// An undo of the bake takes away the line that tells what the bake did.
TEST_F(HumanoidRigInspectorBakeTest, AnUndoOfTheBakeClearsItsResultLine)
{
    ChooseClip(MakeClip("src:Spine"));
    auto* time = dynamic_cast<FloatField*>(FindByClass(m_Parent, "humanoid-rig-retargetpose-bake-time"));
    ASSERT_NE(time, nullptr);
    time->SetValue(1.0f);
    time->NotifyValueChanged();
    Click(*BakeButton());
    m_Manager.GetDispatcher()->Drain();
    ASSERT_EQ(ResultText().rfind("Baked 1 bone", 0), 0u) << ResultText();

    m_Undo.Undo();
    m_Manager.GetDispatcher()->Drain();
    EXPECT_EQ(ResultText(), "");
}

// A merge leaves its conflict markers in the rig's file, and the editor reloads it. Neither an edit nor Undo writes
// over the merge, and the refused edit does not stay in memory.
TEST_F(HumanoidRigInspectorBakeTest, AnEditAndAnUndoAfterAFailedReloadKeepTheFile)
{
    ChooseClip(MakeClip("src:Spine"));
    auto* time = dynamic_cast<FloatField*>(FindByClass(m_Parent, "humanoid-rig-retargetpose-bake-time"));
    ASSERT_NE(time, nullptr);
    time->SetValue(1.0f);
    time->NotifyValueChanged();
    Click(*BakeButton());
    ASSERT_EQ(m_Undo.GetUndoCount(), 1u);
    String text;
    ASSERT_TRUE(ReadFileTextShared(m_Rig->GetPath(), text));
    const std::string merged = "<<<<<<< HEAD\n" + std::string(text);
    std::ofstream(m_Rig->GetPath().OnDisk(), std::ios::binary) << merged;
    ASSERT_EQ(m_Rig->Reload(), ReloadOutcome::Failed);

    auto* add = dynamic_cast<Button*>(FindByClass(m_Parent, "humanoid-rig-attachment-add"));
    ASSERT_NE(add, nullptr);
    Click(*add);
    EXPECT_TRUE(m_Rig->Attachments().empty()) << "the inspector shows an attachment that no file has";
    ASSERT_TRUE(ReadFileTextShared(m_Rig->GetPath(), text));
    EXPECT_EQ(std::string(text), merged) << "the edit wrote over the merge";
    m_Undo.Undo();
    ASSERT_TRUE(ReadFileTextShared(m_Rig->GetPath(), text));
    EXPECT_EQ(std::string(text), merged);

    const std::string pulled = merged.substr(merged.find('\n') + 1) + "\n";
    std::ofstream(m_Rig->GetPath().OnDisk(), std::ios::binary) << pulled;
    ASSERT_EQ(m_Rig->Reload(), ReloadOutcome::Reloaded);
    m_Undo.Redo();
    m_Undo.Undo();
    ASSERT_TRUE(ReadFileTextShared(m_Rig->GetPath(), text));
    EXPECT_EQ(std::string(text), pulled) << "Undo wrote over a pull that loads";
}

// The rig's file cannot be written: the bake's line says that it is not saved, the file and the rig keep the last saved
// pose, no undo step is added, and the Editor says so once.
TEST_F(HumanoidRigInspectorBakeTest, ABakeThatCannotWriteTheFileSaysItIsNotSaved)
{
    ChooseClip(MakeClip("src:Spine"));
    SetBakeTime(1.0f);
    String before;
    ASSERT_TRUE(ReadFileTextShared(m_Rig->GetPath(), before));
    Editor::TestStubs::SceneViewNoticeCount() = 0;
    Editor::TestStubs::LastSceneViewNotice().clear();
    {
        const TestUtils::ScopedReadOnlyFile readOnly(m_Rig->GetPath());
        Click(*BakeButton());
    }
    Editor::NoteSourceAssetSaved(m_Rig->GetPath());
    m_Manager.GetDispatcher()->Drain();

    EXPECT_NE(ResultText().find("not saved"), std::string::npos) << ResultText();
    String after;
    ASSERT_TRUE(ReadFileTextShared(m_Rig->GetPath(), after));
    EXPECT_EQ(std::string(after), std::string(before));
    EXPECT_NEAR(SpineW(), 1.0f, 1e-5f) << "the inspector shows a pose that no file has";
    EXPECT_EQ(m_Undo.GetUndoCount(), 0u);
    EXPECT_EQ(Editor::TestStubs::SceneViewNoticeCount(), 1u);
    const std::string& notice = Editor::TestStubs::LastSceneViewNotice();
    EXPECT_NE(notice.find("Humanoid Rig: cannot write"), std::string::npos) << notice;
    EXPECT_NE(notice.find("the file is as it was. Make"), std::string::npos) << notice;
}

// A clip whose model's GUID and path are both in no project has no skeleton: the bake goes by track names, and its line
// names the model by its path.
TEST_F(HumanoidRigInspectorBakeTest, AClipWhoseModelIdAndPathAreInNoProjectNamesTheModel)
{
    const std::shared_ptr<Animation::AnimationClip> clip = MakeClip("src:Spine");
    clip->SetSource(AssetReference(GUID::Generate(), AssetType::Model, "Characters/Knight.gltf"), 0);
    ChooseClip(clip);
    auto* time = dynamic_cast<FloatField*>(FindByClass(m_Parent, "humanoid-rig-retargetpose-bake-time"));
    ASSERT_NE(time, nullptr);
    time->SetValue(1.0f);
    time->NotifyValueChanged();
    Click(*BakeButton());

    m_Manager.GetDispatcher()->Drain();
    EXPECT_EQ(ResultText().rfind("Baked 1 bone", 0), 0u) << ResultText();
    EXPECT_NE(ResultText().find("model 'Characters/Knight.gltf' is not in the project"), std::string::npos)
        << ResultText();
}

TEST_F(HumanoidRigInspectorBakeTest, AClipOfAnotherSkeletonBakesNothingAndSaysWhy)
{
    ChooseClip(MakeClip("mixamorig:Spine"));
    Click(*BakeButton());

    EXPECT_NEAR(SpineW(), 1.0f, 1e-5f);
    EXPECT_EQ(m_Undo.GetUndoCount(), 0u);
    m_Manager.GetDispatcher()->Drain();
    EXPECT_NE(ResultText().find("no rotation track of this clip has the name of a source bone"), std::string::npos)
        << ResultText();
}

TEST_F(HumanoidRigInspectorBakeTest, AClipThatNamesItsModelByPathBakesTheTrackOfTheRigsBone)
{
    const std::filesystem::path modelPath = m_TempDir->Path() / "body.fbx";
    AddModelOfTwoSpines(modelPath);
    m_Rig->BoneMapMutable().front().SourceBoneOccurrence = 1;
    // Bone 0 turns 60 degrees, bone 1 (the rig's bone) turns 30 degrees. The clip names its model by path only.
    auto clip = MakeClipOfTracks({MakeTrack("src:Spine", 0, 2.0f * kHalfAngle), MakeTrack("src:Spine", 1, kHalfAngle)});
    clip->SetSource(AssetReference(GUID::Null(), AssetType::Model, PathToUtf8(modelPath)), 0u);
    ChooseClip(clip);
    SetBakeTime(1.0f);
    Click(*BakeButton());

    EXPECT_NEAR(SpineW(), std::cos(kHalfAngle), 1e-4f) << "the bake takes the track of the model's bone 1";
    m_Manager.GetDispatcher()->Drain();
    EXPECT_EQ(ResultText().rfind("Baked 1 bone", 0), 0u) << ResultText();
    EXPECT_EQ(ResultText().find("not in the project"), std::string::npos) << ResultText();
}

TEST_F(HumanoidRigInspectorBakeTest, AClipWhoseModelIsNotInTheProjectBakesAndSaysSo)
{
    auto clip = MakeClip("src:Spine");
    clip->SetSource(AssetReference(GUID::Null(), AssetType::Model, PathToUtf8(m_TempDir->Path() / "gone.fbx")), 0u);
    ChooseClip(clip);
    SetBakeTime(1.0f);
    Click(*BakeButton());

    EXPECT_NEAR(SpineW(), std::cos(kHalfAngle), 1e-4f) << "the bake takes the first track of the name";
    m_Manager.GetDispatcher()->Drain();
    EXPECT_NE(ResultText().find("gone.fbx' is not in the project"), std::string::npos) << ResultText();
}

TEST_F(HumanoidRigInspectorBakeTest, AClipWhoseModelIsLoadingBakesNothingYetAndSaysSo)
{
    const std::filesystem::path modelPath = m_TempDir->Path() / "body.fbx";
    AddModelOfTwoSpines(modelPath);
    m_Model->StartLoad();
    m_Rig->BoneMapMutable().front().SourceBoneOccurrence = 1;
    auto clip = MakeClipOfTracks({MakeTrack("src:Spine", 0, 2.0f * kHalfAngle), MakeTrack("src:Spine", 1, kHalfAngle)});
    clip->SetSource(AssetReference(GUID::Null(), AssetType::Model, PathToUtf8(modelPath)), 0u);
    ChooseClip(clip);
    SetBakeTime(1.0f);
    Click(*BakeButton());

    EXPECT_NEAR(SpineW(), 1.0f, 1e-5f) << "the bake takes no track while the clip's model loads";
    EXPECT_EQ(m_Undo.GetUndoCount(), 0u);
    m_Manager.GetDispatcher()->Drain();
    EXPECT_EQ(ResultText().rfind("Nothing baked yet: the clip's model", 0), 0u) << ResultText();
}

// A model that is in the project but whose load failed gives no skeleton: the bake goes by track names, and its line
// says that the model could not be loaded.
TEST_F(HumanoidRigInspectorBakeTest, AClipWhoseModelFailedToLoadBakesByNamesAndSaysSo)
{
    const std::filesystem::path modelPath = m_TempDir->Path() / "broken.fbx";
    AssetMetadata metadata{};
    ASSERT_NO_FATAL_FAILURE(RegisterModelFile(modelPath, metadata));
    // Stands for a load that ended with no asset: the manager then answers each request at once with none.
    AssetManager& assets = EngineCore::GetInstance().GetAssetManager();
    assets.SuppressLoadRetries(metadata.Guid, metadata, "the file holds no model");
    ASSERT_TRUE(assets.IsLoadSuppressed(metadata.Guid));
    auto clip = MakeClip("src:Spine");
    clip->SetSource(AssetReference(GUID::Null(), AssetType::Model, PathToUtf8(modelPath)), 0u);
    ChooseClip(clip);
    SetBakeTime(1.0f);
    Click(*BakeButton());

    EXPECT_NEAR(SpineW(), std::cos(kHalfAngle), 1e-4f) << "the bake takes the first track of the name";
    m_Manager.GetDispatcher()->Drain();
    EXPECT_EQ(ResultText().rfind("Baked 1 bone", 0), 0u) << ResultText();
    EXPECT_NE(ResultText().find("broken.fbx' could not be loaded"), std::string::npos) << ResultText();
    EXPECT_EQ(ResultText().find("not in the project"), std::string::npos) << ResultText();
}

TEST_F(HumanoidRigInspectorBakeTest, AClipOfAnotherSkeletonWhoseModelIsNotInTheProjectSaysBoth)
{
    auto clip = MakeClip("mixamorig:Spine");
    clip->SetSource(AssetReference(GUID::Null(), AssetType::Model, PathToUtf8(m_TempDir->Path() / "gone.fbx")), 0u);
    ChooseClip(clip);
    Click(*BakeButton());

    m_Manager.GetDispatcher()->Drain();
    EXPECT_EQ(ResultText().rfind("Nothing baked: no rotation track", 0), 0u) << ResultText();
    EXPECT_NE(ResultText().find("gone.fbx' is not in the project either."), std::string::npos) << ResultText();
    EXPECT_EQ(ResultText().find("took the first"), std::string::npos) << ResultText();
}

} // namespace

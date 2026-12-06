// The Audio Emitter inspector's Audio Clip row: first in the section, bound to AudioEmitter::clipGuid,
// filtered to AssetType::Audio, and recording undo, notifications and multi-selection edits.

#include "Inspectors/AudioEmitterInspector.h"
#include "InspectorRegistry.h"

#include "AssetCore/Asset.h"
#include "AssetCore/AssetTypes.h"
#include "AssetCore/GUID.h"
#include "Assets/AssetManager.h"
#include "Assets/AssetRegistry.h"
#include "Components/Audio/AudioEmitter.h"
#include "Core/Application.h"
#include "Core/Engine.h"
#include "ECS/ECSTemplates.h"
#include "ECS/Entity.h"
#include "ECS/World.h"
#include "Editor/DragDropPayloads.h"
#include "EditorChangeNotifications.h"
#include "Input/KeyCodes.h"
#include "Scripting/ScriptsConfig.h"
#include "Types/StringUtils.h"
#include "UI/AssetField.h"
#include "UI/Controls/Dropdown.h"
#include "UI/Controls/Label.h"
#include "UI/Controls/SearchDialog.h"
#include "UI/Controls/TextField.h"
#include "UI/Controls/Toggle.h"
#include "UI/Interaction/DropTarget.h"
#include "UI/UIElement.h"
#include "UI/UIEvents.h"
#include "UI/UIManager.h"
#include "UndoRedo/UndoRedoService.h"

#include "InspectorLayoutFixture.h"
#include "TestTempDir.h"
#include "UIElementSearch.h"

#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

#include <gtest/gtest.h>

using namespace GameEngine;
using InspectorLayoutTesting::FindByClass;

namespace
{

constexpr const char* kAudioClipRowLabel = "Audio Clip";

using EditorTesting::FindFirst;

std::string RowLabelText(UIElement& row)
{
    if (UIElement* element = FindByClass(&row, "inspector-label"))
    {
        if (auto* label = dynamic_cast<Label*>(element))
            return label->GetText();
    }
    return {};
}

UIElement* FindRowByLabel(UIElement& parent, std::string_view labelText)
{
    for (const auto& child : parent.GetChildren())
    {
        if (RowLabelText(*child) == labelText)
            return child.get();
    }
    return nullptr;
}

void WriteDummyFile(const std::filesystem::path& path)
{
    std::error_code errorCode;
    std::filesystem::create_directories(path.parent_path(), errorCode);
    std::ofstream output(path, std::ios::binary | std::ios::trunc);
    ASSERT_TRUE(output.is_open()) << path.string();
    output << "RIFF";
}

UI::Interaction::DropRequest MakeAssetDropRequest(const std::filesystem::path& path)
{
    UI::Interaction::DropRequest request{};
    request.payload = UI::Interaction::DragPayload::Create(Editor::AssetPathsDragPayload{{path}, {}, false});
    return request;
}

void SendMouseUp(UIElement& receiver, UIElement& target)
{
    UIEvent event{};
    event.Id = kEventMouseUp;
    event.Button = 0;
    event.Target = &target;
    event.CurrentTarget = &receiver;
    receiver.DispatchEvent(event);
}

void SendKeyDown(UIElement& element, int key)
{
    UIEvent event{};
    event.Id = kEventKeyDown;
    event.Key = key;
    event.Target = &element;
    event.CurrentTarget = &element;
    element.OnEvent(event);
}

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

class AudioEmitterInspectorTest : public ::testing::Test
{
protected:
    static void SetUpTestSuite()
    {
        InitializeEditorEngine();
        RegisterAudioEmitterInspector();
    }

    void SetUp() override
    {
        m_TempDir = std::make_unique<TestUtils::ScopedTempDir>(
            TestUtils::MakeUniqueTempDirectory("ge_audio_emitter_inspector"));
        m_Manager.SetRoot(std::make_unique<UIElement>());
        auto container = std::make_unique<UIElement>("div");
        m_Parent = container.get();
        m_Manager.GetRootElement()->AddChild(std::move(container));
        m_NotificationToken = m_Notifications.SubscribeComponentChanged(
            [this](const Editor::EditorChangeNotifications::ComponentChangedEvent& event)
            { m_Events.push_back(event); });
    }

    void TearDown() override
    {
        m_Notifications.Unsubscribe(m_NotificationToken);
        AssetRegistry& registry = EngineCore::GetInstance().GetAssetManager().GetRegistry();
        for (const GUID& guid : m_RegisteredGuids)
            registry.UnregisterAsset(guid);
        m_RegisteredGuids.clear();
        m_TempDir.reset();
    }

    GUID RegisterTempAsset(const std::string& fileName, AssetType assetType)
    {
        const std::filesystem::path filePath = m_TempDir->Path() / fileName;
        WriteDummyFile(filePath);
        AssetMetadata metadata{};
        metadata.Guid = GUID::Generate();
        metadata.Type = assetType;
        metadata.Name = filePath.stem().string();
        metadata.Extension = filePath.extension().string();
        metadata.Path = filePath;
        AssetRegistry& registry = EngineCore::GetInstance().GetAssetManager().GetRegistry();
        EXPECT_TRUE(registry.RegisterAssetMetadata(metadata));
        m_RegisteredGuids.push_back(metadata.Guid);
        return metadata.Guid;
    }

    void BuildInspectorWithContext(const InspectorContext& context)
    {
        InspectorFn* inspector = InspectorRegistry::Get().TryGetComponentInspector<Components::AudioEmitter>();
        ASSERT_NE(inspector, nullptr);
        (*inspector)(context);
    }

    AssetField* FirstRowClipField()
    {
        if (!m_Parent || m_Parent->GetChildren().empty())
            return nullptr;
        return FindFirst<AssetField>(*m_Parent->GetChildren().front());
    }

    ECS::World m_World{nullptr};
    Editor::UndoRedoService m_Undo;
    Editor::EditorChangeNotifications m_Notifications;
    Editor::EditorChangeNotifications::SubscriptionToken m_NotificationToken{};
    std::vector<Editor::EditorChangeNotifications::ComponentChangedEvent> m_Events;
    UIManager m_Manager{nullptr};
    UIElement* m_Parent = nullptr;
    std::unique_ptr<TestUtils::ScopedTempDir> m_TempDir;
    std::vector<GUID> m_RegisteredGuids;
};

TEST_F(AudioEmitterInspectorTest, AudioClipRowIsFirstAndBindsToClipGuid)
{
    const GUID clipGuid = RegisterTempAsset("Footstep.wav", AssetType::Audio);
    Components::AudioEmitter emitter{};
    emitter.clipGuid.Set(clipGuid);
    const ECS::EntityHandle entity = m_World.Create(emitter).GetHandle();

    std::filesystem::path revealedPath;
    InspectorContext context{};
    context.Parent = m_Parent;
    context.World = &m_World;
    context.Entity = entity;
    context.Undo = &m_Undo;
    context.ChangeNotifications = &m_Notifications;
    context.PingAssetPreserveInspector = [&revealedPath](const std::filesystem::path& path) { revealedPath = path; };
    BuildInspectorWithContext(context);

    ASSERT_GE(m_Parent->GetChildren().size(), 2u);
    UIElement& firstRow = *m_Parent->GetChildren()[0];
    UIElement& secondRow = *m_Parent->GetChildren()[1];
    EXPECT_EQ(RowLabelText(firstRow), kAudioClipRowLabel);
    EXPECT_EQ(RowLabelText(secondRow), "Channel");

    AssetField* clipField = FindFirst<AssetField>(firstRow);
    ASSERT_NE(clipField, nullptr) << "first row has no AssetField for AudioEmitter::clipGuid";
    EXPECT_EQ(clipField->GetValue(), clipGuid);

    UIElement* nameElement = FindByClass(clipField, "asset-field-name");
    ASSERT_NE(nameElement, nullptr);
    auto* nameLabel = dynamic_cast<Label*>(nameElement);
    ASSERT_NE(nameLabel, nullptr);
    EXPECT_EQ(nameLabel->GetText(), "Footstep");

    UIElement* iconElement = FindByClass(clipField, "asset-field-icon");
    ASSERT_NE(iconElement, nullptr);
    EXPECT_TRUE(iconElement->HasClass("icon-audio"));
    EXPECT_FALSE(iconElement->HasClass("hidden"));

    SendMouseUp(*clipField, *nameElement);
    EXPECT_TRUE(ContainsIgnoreCase(revealedPath.generic_string(), "Footstep.wav"));
}

TEST_F(AudioEmitterInspectorTest, AudioClipFieldFiltersDropAndPickerToAudioAssets)
{
    const std::string uniqueAudioStem = "GeIssue4040AudioClip";
    const std::string uniqueTextureStem = "GeIssue4040NonAudioTex";
    const GUID audioGuid = RegisterTempAsset(uniqueAudioStem + ".wav", AssetType::Audio);
    (void)RegisterTempAsset(uniqueTextureStem + ".png", AssetType::Texture);

    const std::filesystem::path wavPath = m_TempDir->Path() / (uniqueAudioStem + ".wav");
    const std::filesystem::path oggPath = m_TempDir->Path() / "Ambient.ogg";
    const std::filesystem::path mp3Path = m_TempDir->Path() / "Voice.mp3";
    const std::filesystem::path flacPath = m_TempDir->Path() / "Music.flac";
    const std::filesystem::path pngPath = m_TempDir->Path() / (uniqueTextureStem + ".png");
    const std::filesystem::path materialPath = m_TempDir->Path() / "Ground.material";
    WriteDummyFile(oggPath);
    WriteDummyFile(mp3Path);
    WriteDummyFile(flacPath);
    WriteDummyFile(materialPath);

    const ECS::EntityHandle entity = m_World.Create(Components::AudioEmitter{}).GetHandle();
    InspectorContext context{};
    context.Parent = m_Parent;
    context.World = &m_World;
    context.Entity = entity;
    context.Undo = &m_Undo;
    context.ChangeNotifications = &m_Notifications;
    BuildInspectorWithContext(context);

    AssetField* clipField = FirstRowClipField();
    ASSERT_NE(clipField, nullptr);

    EXPECT_TRUE(clipField->CanDrop(MakeAssetDropRequest(wavPath)).Allowed);
    EXPECT_TRUE(clipField->CanDrop(MakeAssetDropRequest(oggPath)).Allowed);
    EXPECT_TRUE(clipField->CanDrop(MakeAssetDropRequest(mp3Path)).Allowed);
    EXPECT_TRUE(clipField->CanDrop(MakeAssetDropRequest(flacPath)).Allowed);
    const UI::Interaction::DropFeedback pngFeedback = clipField->CanDrop(MakeAssetDropRequest(pngPath));
    EXPECT_FALSE(pngFeedback.Allowed);
    EXPECT_FALSE(pngFeedback.Reason.empty());
    EXPECT_FALSE(clipField->CanDrop(MakeAssetDropRequest(materialPath)).Allowed);

    UIElement* pickButton = FindByClass(clipField, "asset-field-pick");
    ASSERT_NE(pickButton, nullptr);
    SendMouseUp(*clipField, *pickButton);
    auto* dialog = FindFirst<SearchDialog>(*m_Manager.GetRootElement());
    ASSERT_NE(dialog, nullptr) << "picker button opened no SearchDialog";
    m_Manager.GetDispatcher()->Drain();

    TextField* queryField = FindFirst<TextField>(*dialog);
    ASSERT_NE(queryField, nullptr);
    auto* placeholderLabel = dynamic_cast<Label*>(FindByClass(queryField, "field-placeholder"));
    ASSERT_NE(placeholderLabel, nullptr);
    EXPECT_EQ(placeholderLabel->GetText(), "Search audio clips");
    auto* statusLabel = dynamic_cast<Label*>(FindByClass(dialog, "search-dialog-status-text"));
    ASSERT_NE(statusLabel, nullptr);

    queryField->SetValue(uniqueTextureStem);
    queryField->NotifyValueChanging();
    m_Manager.GetDispatcher()->Drain();
    EXPECT_EQ(statusLabel->GetText(), "No results found")
        << "non-audio texture appeared in Audio Clip picker results";

    queryField->SetValue(uniqueAudioStem);
    queryField->NotifyValueChanging();
    m_Manager.GetDispatcher()->Drain();
    EXPECT_EQ(statusLabel->GetText(), "1 result")
        << "audio clip missing from Audio Clip picker results";

    SendKeyDown(*dialog, Input::kKeyCode_Enter);
    m_Manager.GetDispatcher()->Drain();
    EXPECT_EQ(m_World.GetComponent<Components::AudioEmitter>(entity)->clipGuid.ToGuid(), audioGuid);
    EXPECT_EQ(m_Undo.GetUndoCount(), 1u);
}

TEST_F(AudioEmitterInspectorTest, ChangingAndClearingClipRecordsUndoAndNotifies)
{
    const GUID firstGuid = RegisterTempAsset("FirstClip.wav", AssetType::Audio);
    const GUID secondGuid = RegisterTempAsset("SecondClip.wav", AssetType::Audio);
    const std::filesystem::path firstPath = m_TempDir->Path() / "FirstClip.wav";
    const std::filesystem::path secondPath = m_TempDir->Path() / "SecondClip.wav";

    const ECS::EntityHandle entity = m_World.Create(Components::AudioEmitter{}).GetHandle();
    InspectorContext context{};
    context.Parent = m_Parent;
    context.World = &m_World;
    context.Entity = entity;
    context.Undo = &m_Undo;
    context.ChangeNotifications = &m_Notifications;
    BuildInspectorWithContext(context);

    AssetField* clipField = FirstRowClipField();
    ASSERT_NE(clipField, nullptr);

    const ECS::ComponentTypeId emitterTypeId = ECS::GetComponentTypeId<Components::AudioEmitter>();

    clipField->PerformDrop(MakeAssetDropRequest(firstPath));
    EXPECT_EQ(m_World.GetComponent<Components::AudioEmitter>(entity)->clipGuid.ToGuid(), firstGuid);
    EXPECT_EQ(m_Undo.GetUndoCount(), 1u);
    ASSERT_EQ(m_Events.size(), 1u);
    EXPECT_EQ(m_Events.back().entity, entity);
    EXPECT_EQ(m_Events.back().componentType, emitterTypeId);
    EXPECT_EQ(m_Events.back().kind, Editor::EditorChangeNotifications::ChangeKind::Commit);

    clipField->PerformDrop(MakeAssetDropRequest(secondPath));
    EXPECT_EQ(m_World.GetComponent<Components::AudioEmitter>(entity)->clipGuid.ToGuid(), secondGuid);
    EXPECT_EQ(m_Undo.GetUndoCount(), 2u);
    EXPECT_EQ(m_Events.size(), 2u);

    clipField->Clear();
    EXPECT_TRUE(m_World.GetComponent<Components::AudioEmitter>(entity)->clipGuid.IsNull());
    EXPECT_EQ(m_Undo.GetUndoCount(), 3u);
    EXPECT_EQ(m_Events.size(), 3u);

    ASSERT_TRUE(m_Undo.CanUndo());
    m_Undo.Undo();
    EXPECT_EQ(m_World.GetComponent<Components::AudioEmitter>(entity)->clipGuid.ToGuid(), secondGuid);
    EXPECT_EQ(m_Events.back().kind, Editor::EditorChangeNotifications::ChangeKind::UndoRedo);

    ASSERT_TRUE(m_Undo.CanUndo());
    m_Undo.Undo();
    EXPECT_EQ(m_World.GetComponent<Components::AudioEmitter>(entity)->clipGuid.ToGuid(), firstGuid);

    ASSERT_TRUE(m_Undo.CanUndo());
    m_Undo.Undo();
    EXPECT_TRUE(m_World.GetComponent<Components::AudioEmitter>(entity)->clipGuid.IsNull());

    ASSERT_TRUE(m_Undo.CanRedo());
    m_Undo.Redo();
    EXPECT_EQ(m_World.GetComponent<Components::AudioEmitter>(entity)->clipGuid.ToGuid(), firstGuid);
    EXPECT_EQ(m_Events.back().kind, Editor::EditorChangeNotifications::ChangeKind::UndoRedo);

    ASSERT_TRUE(m_Undo.CanRedo());
    m_Undo.Redo();
    EXPECT_EQ(m_World.GetComponent<Components::AudioEmitter>(entity)->clipGuid.ToGuid(), secondGuid);

    ASSERT_TRUE(m_Undo.CanRedo());
    m_Undo.Redo();
    EXPECT_TRUE(m_World.GetComponent<Components::AudioEmitter>(entity)->clipGuid.IsNull());
}

TEST_F(AudioEmitterInspectorTest, MultiSelectionUpdatesAllAudioEmittersAsOneUndoStep)
{
    const GUID initialFirst = RegisterTempAsset("InitialA.wav", AssetType::Audio);
    const GUID initialSecond = RegisterTempAsset("InitialB.wav", AssetType::Audio);
    const GUID chosenGuid = RegisterTempAsset("SharedClip.wav", AssetType::Audio);
    const std::filesystem::path chosenPath = m_TempDir->Path() / "SharedClip.wav";

    Components::AudioEmitter emitterFirst{};
    emitterFirst.clipGuid.Set(initialFirst);
    Components::AudioEmitter emitterSecond{};
    emitterSecond.clipGuid.Set(initialSecond);

    const ECS::EntityHandle firstEntity = m_World.Create(emitterFirst).GetHandle();
    const ECS::EntityHandle secondEntity = m_World.Create(emitterSecond).GetHandle();
    const ECS::EntityHandle entityWithoutEmitter = m_World.CreateEntity();

    InspectorContext context{};
    context.Parent = m_Parent;
    context.World = &m_World;
    context.Entity = firstEntity;
    context.Entities = {firstEntity, secondEntity, entityWithoutEmitter};
    context.Undo = &m_Undo;
    context.ChangeNotifications = &m_Notifications;
    BuildInspectorWithContext(context);

    AssetField* clipField = FirstRowClipField();
    ASSERT_NE(clipField, nullptr);

    clipField->PerformDrop(MakeAssetDropRequest(chosenPath));
    EXPECT_EQ(m_World.GetComponent<Components::AudioEmitter>(firstEntity)->clipGuid.ToGuid(), chosenGuid);
    EXPECT_EQ(m_World.GetComponent<Components::AudioEmitter>(secondEntity)->clipGuid.ToGuid(), chosenGuid);
    EXPECT_FALSE(m_World.HasComponent<Components::AudioEmitter>(entityWithoutEmitter));
    EXPECT_EQ(m_Undo.GetUndoCount(), 1u) << "multi-selection clip change must record one undo step";
    EXPECT_EQ(m_Events.size(), 2u);

    ASSERT_TRUE(m_Undo.CanUndo());
    m_Undo.Undo();
    EXPECT_EQ(m_World.GetComponent<Components::AudioEmitter>(firstEntity)->clipGuid.ToGuid(), initialFirst);
    EXPECT_EQ(m_World.GetComponent<Components::AudioEmitter>(secondEntity)->clipGuid.ToGuid(), initialSecond);

    ASSERT_TRUE(m_Undo.CanRedo());
    m_Undo.Redo();
    EXPECT_EQ(m_World.GetComponent<Components::AudioEmitter>(firstEntity)->clipGuid.ToGuid(), chosenGuid);
    EXPECT_EQ(m_World.GetComponent<Components::AudioEmitter>(secondEntity)->clipGuid.ToGuid(), chosenGuid);

    clipField->Clear();
    EXPECT_TRUE(m_World.GetComponent<Components::AudioEmitter>(firstEntity)->clipGuid.IsNull());
    EXPECT_TRUE(m_World.GetComponent<Components::AudioEmitter>(secondEntity)->clipGuid.IsNull());
    EXPECT_EQ(m_Undo.GetUndoCount(), 2u);

    ASSERT_TRUE(m_Undo.CanUndo());
    m_Undo.Undo();
    EXPECT_EQ(m_World.GetComponent<Components::AudioEmitter>(firstEntity)->clipGuid.ToGuid(), chosenGuid);
    EXPECT_EQ(m_World.GetComponent<Components::AudioEmitter>(secondEntity)->clipGuid.ToGuid(), chosenGuid);
}

TEST_F(AudioEmitterInspectorTest, StaleWorldCallbackLeavesComponentUnchanged)
{
    const GUID initialGuid = RegisterTempAsset("KeepClip.wav", AssetType::Audio);
    const GUID replacementGuid = RegisterTempAsset("ReplacementClip.wav", AssetType::Audio);
    Components::AudioEmitter emitter{};
    emitter.clipGuid.Set(initialGuid);
    const ECS::EntityHandle entity = m_World.Create(emitter).GetHandle();

    ECS::World replacementWorld{nullptr};
    Components::AudioEmitter replacementEmitter{};
    replacementEmitter.clipGuid.Set(replacementGuid);
    const ECS::EntityHandle replacementEntity = replacementWorld.Create(replacementEmitter).GetHandle();
    ASSERT_EQ(replacementEntity, entity);

    ECS::World* activeWorld = &m_World;
    InspectorContext context{};
    context.Parent = m_Parent;
    context.World = &m_World;
    context.GetWorld = [&activeWorld]() { return activeWorld; };
    context.Entity = entity;
    context.Undo = &m_Undo;
    context.ChangeNotifications = &m_Notifications;
    BuildInspectorWithContext(context);

    AssetField* clipField = FirstRowClipField();
    ASSERT_NE(clipField, nullptr);

    // Scene switch: active world is a different live world holding an entity at the same handle.
    activeWorld = &replacementWorld;
    clipField->Clear();

    EXPECT_EQ(m_World.GetComponent<Components::AudioEmitter>(entity)->clipGuid.ToGuid(), initialGuid);
    EXPECT_EQ(replacementWorld.GetComponent<Components::AudioEmitter>(replacementEntity)->clipGuid.ToGuid(),
              replacementGuid);
    EXPECT_EQ(m_Undo.GetUndoCount(), 0u);
    EXPECT_TRUE(m_Events.empty());

    // Closed world: GetWorld returns null.
    clipField->SetValue(initialGuid);
    activeWorld = nullptr;
    clipField->Clear();

    EXPECT_EQ(m_World.GetComponent<Components::AudioEmitter>(entity)->clipGuid.ToGuid(), initialGuid);
    EXPECT_EQ(m_Undo.GetUndoCount(), 0u);
    EXPECT_TRUE(m_Events.empty());
}

TEST_F(AudioEmitterInspectorTest, DestroyedEntityClipCallbackLeavesHistoryAndNotificationsEmpty)
{
    const GUID initialGuid = RegisterTempAsset("DestroyedClip.wav", AssetType::Audio);
    const GUID peerClipGuid = RegisterTempAsset("LivePeerClip.wav", AssetType::Audio);
    Components::AudioEmitter emitter{};
    emitter.clipGuid.Set(initialGuid);
    const ECS::EntityHandle entity = m_World.Create(emitter).GetHandle();

    Components::AudioEmitter peerEmitter{};
    peerEmitter.clipGuid.Set(peerClipGuid);
    const ECS::EntityHandle peerEntity = m_World.Create(peerEmitter).GetHandle();

    ECS::World* activeWorld = &m_World;
    InspectorContext context{};
    context.Parent = m_Parent;
    context.World = &m_World;
    context.GetWorld = [&activeWorld]() { return activeWorld; };
    context.Entity = entity;
    context.Entities = {entity, peerEntity};
    context.Undo = &m_Undo;
    context.ChangeNotifications = &m_Notifications;
    BuildInspectorWithContext(context);

    AssetField* clipField = FirstRowClipField();
    ASSERT_NE(clipField, nullptr);

    m_World.DestroyEntityImmediate(entity);
    ASSERT_FALSE(m_World.IsValid(entity));
    ASSERT_TRUE(m_World.IsValid(peerEntity));

    clipField->Clear();

    const auto* livePeer = m_World.GetComponent<Components::AudioEmitter>(peerEntity);
    ASSERT_NE(livePeer, nullptr);
    EXPECT_EQ(livePeer->clipGuid.ToGuid(), peerClipGuid);
    EXPECT_EQ(m_Undo.GetUndoCount(), 0u);
    EXPECT_TRUE(m_Events.empty());
}

TEST_F(AudioEmitterInspectorTest, ChannelAndLoopRowsIgnoreSceneSwitchAndCommitOnLiveWorld)
{
    Components::AudioEmitter initialEmitter{};
    initialEmitter.bus = 2;
    initialEmitter.loop = false;
    const ECS::EntityHandle entity = m_World.Create(initialEmitter).GetHandle();

    ECS::World replacementWorld{nullptr};
    Components::AudioEmitter replacementEmitter{};
    replacementEmitter.bus = 2;
    replacementEmitter.loop = false;
    const ECS::EntityHandle replacementEntity = replacementWorld.Create(replacementEmitter).GetHandle();
    ASSERT_EQ(replacementEntity, entity);

    ECS::World* activeWorld = &m_World;
    InspectorContext context{};
    context.Parent = m_Parent;
    context.World = &m_World;
    context.GetWorld = [&activeWorld]() { return activeWorld; };
    context.Entity = entity;
    context.Undo = &m_Undo;
    context.ChangeNotifications = &m_Notifications;
    BuildInspectorWithContext(context);

    UIElement* channelRow = FindRowByLabel(*m_Parent, "Channel");
    ASSERT_NE(channelRow, nullptr);
    auto* channelDropdown = FindFirst<Dropdown>(*channelRow);
    ASSERT_NE(channelDropdown, nullptr);

    UIElement* loopRow = FindRowByLabel(*m_Parent, "Loop");
    ASSERT_NE(loopRow, nullptr);
    auto* loopToggle = FindFirst<Toggle>(*loopRow);
    ASSERT_NE(loopToggle, nullptr);

    activeWorld = &replacementWorld;
    channelDropdown->SetSelectedIndex(1);
    loopToggle->SetValue(true);

    EXPECT_EQ(m_World.GetComponent<Components::AudioEmitter>(entity)->bus, 2u);
    EXPECT_FALSE(m_World.GetComponent<Components::AudioEmitter>(entity)->loop);
    EXPECT_EQ(replacementWorld.GetComponent<Components::AudioEmitter>(replacementEntity)->bus, 2u);
    EXPECT_FALSE(replacementWorld.GetComponent<Components::AudioEmitter>(replacementEntity)->loop);
    EXPECT_EQ(m_Undo.GetUndoCount(), 0u);
    EXPECT_TRUE(m_Events.empty());

    activeWorld = &m_World;
    channelDropdown->SetSelectedIndex(4);
    EXPECT_EQ(m_World.GetComponent<Components::AudioEmitter>(entity)->bus, 4u);
    EXPECT_EQ(m_Undo.GetUndoCount(), 1u);
    EXPECT_EQ(m_Events.size(), 1u);

    loopToggle->SetValueWithoutNotify(false);
    loopToggle->SetValue(true);
    EXPECT_TRUE(m_World.GetComponent<Components::AudioEmitter>(entity)->loop);
    EXPECT_EQ(m_Undo.GetUndoCount(), 2u);
    EXPECT_EQ(m_Events.size(), 2u);

    ASSERT_TRUE(m_Undo.CanUndo());
    m_Undo.Undo();
    EXPECT_FALSE(m_World.GetComponent<Components::AudioEmitter>(entity)->loop);
    ASSERT_TRUE(m_Undo.CanUndo());
    m_Undo.Undo();
    EXPECT_EQ(m_World.GetComponent<Components::AudioEmitter>(entity)->bus, 2u);
}

TEST_F(AudioEmitterInspectorTest, ClearedWorldReusingEntityHandleLeavesNewSceneEmitterUnchanged)
{
    const GUID initialClipGuid = RegisterTempAsset("OldSceneClip.wav", AssetType::Audio);
    const GUID newClipGuid = RegisterTempAsset("NewSceneClip.wav", AssetType::Audio);
    Components::AudioEmitter initialEmitter{};
    initialEmitter.clipGuid.Set(initialClipGuid);
    initialEmitter.loop = false;
    const ECS::EntityHandle entity = m_World.Create(initialEmitter).GetHandle();

    InspectorContext context{};
    context.Parent = m_Parent;
    context.World = &m_World;
    context.GetWorld = [this]() { return &m_World; };
    context.Entity = entity;
    context.Undo = &m_Undo;
    context.ChangeNotifications = &m_Notifications;
    BuildInspectorWithContext(context);

    AssetField* clipField = FirstRowClipField();
    ASSERT_NE(clipField, nullptr);
    UIElement* loopRow = FindRowByLabel(*m_Parent, "Loop");
    ASSERT_NE(loopRow, nullptr);
    auto* loopToggle = FindFirst<Toggle>(*loopRow);
    ASSERT_NE(loopToggle, nullptr);

    // New scene clears the same World object and reuses handles from the first slot.
    m_World.Clear();
    Components::AudioEmitter newSceneEmitter{};
    newSceneEmitter.clipGuid.Set(newClipGuid);
    newSceneEmitter.loop = false;
    const ECS::EntityHandle reusedEntity = m_World.Create(newSceneEmitter).GetHandle();
    ASSERT_EQ(reusedEntity, entity);

    clipField->Clear();
    loopToggle->SetValue(true);

    const auto* liveEmitter = m_World.GetComponent<Components::AudioEmitter>(reusedEntity);
    ASSERT_NE(liveEmitter, nullptr);
    EXPECT_EQ(liveEmitter->clipGuid.ToGuid(), newClipGuid);
    EXPECT_FALSE(liveEmitter->loop);
    EXPECT_EQ(m_Undo.GetUndoCount(), 0u);
    EXPECT_TRUE(m_Events.empty());
}

} // namespace

// The BoneSocket inspector: the Bone field lists the humanoid slots of the character's rig, then its bones; the
// notice states the socket's state with its fix; the Preview Pose holds the character in a clip or in its bind pose.
#include <gtest/gtest.h>

#include "Animation/Humanoid/HumanoidRig.h"
#include "Assets/AnimationClip.h"
#include "Assets/AssetManager.h"
#include "Assets/ModelAsset.h"
#include "Components/Animation/Animator.h"
#include "Components/Animation/AnimatorRef.h"
#include "Components/Animation/BoneSocket.h"
#include "Components/Animation/SkeletonRef.h"
#include "Components/Hierarchy.h"
#include "Components/Name.h"
#include "Components/Transform.h"
#include "Core/Application.h"
#include "Core/Engine.h"
#include "ECS/ECSTemplates.h"
#include "ECS/World.h"
#include "ECSModules/Rendering/ClipStore.h"
#include "ECSModules/Rendering/SkeletonStore.h"
#include "ECSModules/Rendering/Systems/BoneSocketResolveSystem.h"
#include "Editor/Entities/EditorComponentTraits.h"
#include "EditorChangeNotifications.h"
#include "Engine/Rendering/Playback/Playback.h"
#include "Engine/Rendering/Systems/BoneSocketResolutions.h"
#include "InspectorLayoutFixture.h"
#include "InspectorRegistry.h"
#include "Inspectors/AnimationPreviewManager.h"
#include "Inspectors/BoneSocket/BoneSocketAuthoringPose.h"
#include "Inspectors/BoneSocket/BoneSocketBoneChoices.h"
#include "Inspectors/BoneSocket/BoneSocketBoneSearchProvider.h"
#include "Inspectors/BoneSocket/BoneSocketInspector.h"
#include "Inspectors/BoneSocket/BoneSocketPosePreview.h"
#include "Inspectors/InspectorUIHelpers.h"
#include "Inspectors/TransformInspector.h"
#include "EditorContext.h"
#include "PlayMode/PlayModeManager.h"
#include "UI/Controls/Button.h"
#include "UI/Controls/Dropdown.h"
#include "UI/Controls/InspectorNotice.h"
#include "UI/Controls/Label.h"
#include "UI/Controls/TextField.h"
#include "UI/Controls/Toggle.h"
#include "UI/Controls/Vector3Field.h"
#include "UI/UIElement.h"
#include "UI/UIEvents.h"
#include "UndoRedo/UndoRedoService.h"
#include "UndoStepAt.h"
#include "UIElementSearch.h"
#include "Input/KeyCodes.h"
#include "RowContextMenuGesture.h"
#include "UI/InspectorSection.h"

#include <algorithm>
#include <any>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

using namespace GameEngine;
using Components::BoneSocket;
using Components::BoneSocketState;
using Components::BoneSocketStatus;
using Editor::BoneSocketBoneChoices;
using Engine::Renderer::BoneSocketResolutions;
using Engine::Renderer::BoneSocketResolveSystem;
using Engine::Renderer::SkeletonStore;
using InspectorLayoutTesting::FindByClass;

namespace
{

// A model whose load request is in flight: the asset manager holds it in the Loading state.
class ModelInFlight final : public ModelAsset
{
  public:
    using ModelAsset::ModelAsset;
    void StartLoad() { SetState(AssetState::Loading); }
};

// A character "Knight" with the bones Root, Spine, Hand_R and Hand_L, each a skin joint, and a humanoid rig that maps
// Spine, LeftHand and RightHand.
struct Knight
{
    ECS::EntityHandle Entity;
    uint32 RuntimeId = 0;
};

uint32 MakeKnightSkeleton()
{
    auto& store = SkeletonStore::Instance();
    const uint32 skeletonId = store.CreateSkeleton(4);
    auto* skeleton = store.Get(skeletonId);
    skeleton->Parent = {-1, 0, 1, 1};
    skeleton->InverseBind.assign(4u * 16u, 0.0f);
    for (uint32 bone = 0; bone < 4; ++bone)
    {
        for (uint32 diagonal = 0; diagonal < 4; ++diagonal)
            skeleton->InverseBind[bone * 16u + diagonal * 5u] = 1.0f;
    }
    skeleton->BoneNames = {"Root", "Spine", "Hand_R", "Hand_L"};
    skeleton->BuildBoneNameLookup();
    return skeletonId;
}

void PublishKnightRig(const GUID& modelGuid)
{
    const GUID rigGuid = ModelAsset::DeriveHumanoidRigGuid(modelGuid);
    auto rig = MakeShared<Animation::HumanoidRig>(rigGuid, std::filesystem::path("Synthetic://KnightRig"));
    const std::pair<Animation::HumanBone, const char*> mappings[] = {{Animation::HumanBone::RightHand, "Hand_R"},
                                                                     {Animation::HumanBone::Spine, "Spine"},
                                                                     {Animation::HumanBone::LeftHand, "Hand_L"}};
    for (const auto& [slot, boneName] : mappings)
    {
        Animation::HumanoidBoneMapping mapping{};
        mapping.Canonical = slot;
        mapping.SourceBoneName = boneName;
        rig->BoneMapMutable().push_back(mapping);
    }
    EngineCore::GetInstance().GetAssetManager().RegisterLoadedAsset(rigGuid, rig);
}

std::vector<std::string> LabelsOf(const std::vector<SearchResultItem>& rows)
{
    std::vector<std::string> labels;
    for (const SearchResultItem& row : rows)
        labels.push_back(row.Label);
    return labels;
}

std::vector<SearchResultItem> Search(const BoneSocketBoneChoices& choices, const std::string& query)
{
    Editor::BoneSocketBoneSearchProvider provider(choices);
    std::vector<SearchResultItem> rows;
    provider.BeginSearch(query, [&rows](std::vector<SearchResultItem> batch, bool) {
        rows.insert(rows.end(), batch.begin(), batch.end());
    });
    return rows;
}

template <typename T>
T* FindTyped(UIElement& root, std::string_view id)
{
    return dynamic_cast<T*>(root.FindById(HashStringId(id)));
}

std::string NoticeText(UIElement& notice)
{
    std::function<std::string(const UIElement&)> find = [&find](const UIElement& element) -> std::string {
        if (const auto* label = dynamic_cast<const Label*>(&element); label && label->HasClass("inspector-notice-text"))
            return label->GetText();
        for (const auto& child : element.GetChildren())
            if (std::string text = find(*child); !text.empty())
                return text;
        return {};
    };
    return find(notice);
}

std::string NoticeTitle(UIElement& notice)
{
    const auto* title = dynamic_cast<const Label*>(FindByClass(&notice, "inspector-notice-title"));
    return title ? title->GetText() : std::string();
}

Button* NoticeAction(UIElement& notice)
{
    std::function<Button*(UIElement&)> find = [&find](UIElement& element) -> Button* {
        if (auto* button = dynamic_cast<Button*>(&element); button && button->HasClass("inspector-notice-action"))
            return button;
        for (const auto& child : element.GetChildren())
            if (Button* found = find(*child))
                return found;
        return nullptr;
    };
    return find(notice);
}

// The three-axis rows of a Transform section, in the order it shows them.
std::vector<const UIElement*> TrsRowsOf(const UIElement& root)
{
    std::vector<const UIElement*> rows;
    std::function<void(const UIElement&)> collect = [&rows, &collect](const UIElement& element) {
        if (element.HasClass("inspector-transform-trs-row"))
            rows.push_back(&element);
        for (const auto& child : element.GetChildren())
            collect(*child);
    };
    collect(root);
    return rows;
}

// The name of a reference field: its child with the class asset-field-name (ReferenceField.uxml).
const Label* NameLabelOf(const UIElement& field)
{
    for (const auto& child : field.GetChildren())
        if (child->HasClass("asset-field-name"))
            return dynamic_cast<const Label*>(child.get());
    return nullptr;
}

// Sends the focus event that the UI manager sends, so the test does not name the field's type.
void SetFocus(UIElement& field, bool focused)
{
    UIEvent event{};
    event.Id = focused ? kEventFocusIn : kEventFocusOut;
    field.DispatchEvent(event);
}

// Clears the axis field `axisId` under `root`, types `text` and moves the focus away, which commits.
void TypeIntoAxis(UIElement& root, std::string_view axisId, const std::string& text)
{
    UIElement* field = root.FindById(HashStringId(axisId));
    ASSERT_NE(field, nullptr) << axisId;
    TextInput* editor = EditorTesting::FindFirst<TextInput>(*field);
    ASSERT_NE(editor, nullptr) << axisId;
    SetFocus(*field, true);
    editor->OnKey(Input::kKeyCode_End, 0, nullptr);
    while (!editor->GetValue().empty())
        editor->OnKey(Input::kKeyCode_Backspace, 0, nullptr);
    for (const char c : text)
        editor->OnChar(static_cast<unsigned int>(c));
    SetFocus(*field, false);
}

// True when a label under `root` holds `text`.
bool AnyLabelHolds(const UIElement& root, std::string_view text)
{
    if (const auto* label = dynamic_cast<const Label*>(&root); label && label->GetText().find(text) != std::string::npos)
        return true;
    for (const auto& child : root.GetChildren())
        if (AnyLabelHolds(*child, text))
            return true;
    return false;
}

void Click(Button& button)
{
    UIEvent event{};
    event.Id = kEventButtonClick;
    event.Target = &button;
    event.CurrentTarget = &button;
    button.DispatchEvent(event);
}

BoneSocket SocketOnBoneNamed(std::string_view boneName)
{
    BoneSocket socket{};
    socket.SetBoneName(boneName);
    return socket;
}

// The menu that a right-click on the header of `section` opens, as InterceptableContextMenu captures it.
std::optional<InterceptableContextMenu::Capture> OpenSectionHeaderMenu(InspectorSection& section)
{
    constexpr float kHeaderWidth = 400.0f;
    constexpr float kHeaderHeight = 24.0f;
    UIElement* header = nullptr;
    for (const auto& child : section.GetChildren())
        if (child->HasClass("inspector-section-header-row"))
            header = child.get();
    if (!header)
        return std::nullopt;
    std::optional<InterceptableContextMenu::Capture> captured;
    InterceptableContextMenu::SetInterceptor([&captured](InterceptableContextMenu::Capture&& capture) {
        captured = std::move(capture);
        return true;
    });
    {
        UI::UiDispatcher dispatcher;
        UI::UiContextScope scope{&dispatcher, nullptr};
        UILayoutAccess::SetLastLayoutRect(*header, 0.0f, 0.0f, kHeaderWidth, kHeaderHeight);
        EditorTesting::SendRowPointerEvent(section, kEventMouseDown, EditorTesting::kRightMouseButton);
        EditorTesting::SendRowPointerEvent(section, kEventMouseUp, EditorTesting::kRightMouseButton);
        dispatcher.Drain();
    }
    InterceptableContextMenu::SetInterceptor(nullptr);
    return captured;
}

const InterceptableContextMenu::CapturedItem* CapturedItemAt(const InterceptableContextMenu::Capture& menu,
                                                             const std::string& path)
{
    for (const auto& item : menu.Items)
        if (!item.IsSeparator && item.Path == path)
            return &item;
    return nullptr;
}

// Expects the whole text of each shown row label under `root` to fit its label, and appends the text to `texts`. A row
// that does not show (the Clip Time row without a held clip) has no width.
void ExpectRowLabelsWhole(UIManager& ui, UIElement& root, std::vector<std::string>& texts)
{
    constexpr float kLayoutTolerance = 0.5f;
    const auto* label = dynamic_cast<const Label*>(&root);
    if (label && label->HasClass("inspector-label") && label->GetLayoutWidth() > 0.0f)
    {
        texts.push_back(label->GetText());
        const float textWidth = ui.MeasureTextWidth(*label, label->GetText());
        EXPECT_LE(textWidth, label->GetLayoutWidth() + kLayoutTolerance)
            << "'" << label->GetText() << "' is cut: " << textWidth << " px of text in " << label->GetLayoutWidth()
            << " px";
    }
    for (const auto& child : root.GetChildren())
        ExpectRowLabelsWhole(ui, *child, texts);
}

class BoneSocketInspectorTest : public ::testing::Test
{
  protected:
    // The rig lookup and the preview read the engine's asset manager.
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
    }

    void SetUp() override { Editor::BoneSocketInspector::Register(); }

    void TearDown() override
    {
        Editor::AnimationPreviewManager::DisableAllPreviews(World);
        Engine::Renderer::ClipStore::Instance().ClearForTest();
    }

    Knight AddKnight(const GUID& modelGuid)
    {
        Knight knight;
        const uint32 skeletonId = MakeKnightSkeleton();
        knight.RuntimeId = SkeletonStore::Instance().CreateRuntime(skeletonId);
        knight.Entity = World.CreateEntity();
        World.AddComponentImmediate(knight.Entity, Components::MakeName("Knight"));
        Components::SkeletonRef skeletonRef{};
        skeletonRef.skeletonId = skeletonId;
        skeletonRef.runtimeId = knight.RuntimeId;
        skeletonRef.sourceModelGuid.Set(modelGuid);
        World.AddComponentImmediate(knight.Entity, skeletonRef);
        return knight;
    }

    ECS::EntityHandle AddSocket(ECS::EntityHandle parent, const BoneSocket& socket)
    {
        const ECS::EntityHandle entity = World.CreateEntity();
        World.AddComponentImmediate(entity, Components::MakeName("RightHand"));
        if (parent.IsValid())
            World.AddComponentImmediate(entity, Components::Parent{parent});
        World.AddComponentImmediate(entity, socket);
        return entity;
    }

    // The Transform section of `entity` under `parent`, for the selection `selection` (empty: `entity` alone), inside
    // `section` when one is given. The window is a stand-in that the intercepted menus never read.
    void BuildTransform(ECS::EntityHandle entity, UIElement& parent, std::vector<ECS::EntityHandle> selection = {},
                        InspectorSection* section = nullptr)
    {
        InspectorFn* inspector = InspectorRegistry::Get().TryGetComponentInspector<Components::Transform>();
        ASSERT_NE(inspector, nullptr);
        InspectorContext context;
        context.Parent = &parent;
        context.World = &World;
        context.Entity = entity;
        context.Entities = std::move(selection);
        context.Section = section;
        context.Window = reinterpret_cast<Platform::Window*>(std::uintptr_t{1});
        context.Undo = &Undo;
        context.ChangeNotifications = &Notifications;
        (*inspector)(context);
    }

    void Resolve()
    {
        // The first update resolves; the second is quiet. The inspector reads the state the pass wrote.
        Resolver.Update(World, 0.0f);
        Resolver.Update(World, 0.0f);
    }

    // The inspector of `socket` under `parent` (null: Parent). `editor` and `requestRebuild`, when given, are the
    // editor's context and the inspector's rebuild request.
    void Build(ECS::EntityHandle socket, const EditorContext* editor = nullptr, std::function<void()> requestRebuild = {},
               UIElement* parent = nullptr)
    {
        InspectorFn* inspector = InspectorRegistry::Get().TryGetComponentInspector<BoneSocket>();
        ASSERT_NE(inspector, nullptr);
        InspectorContext context;
        context.Parent = parent ? parent : &Parent;
        context.World = &World;
        context.Entity = socket;
        context.Undo = &Undo;
        context.ChangeNotifications = &Notifications;
        context.SimulationRefreshCallbacks = &Refreshes;
        context.EditorCtx = editor;
        context.RequestInspectorRefresh = std::move(requestRebuild);
        (*inspector)(context);
    }

    // Lays the inspector of `socket` out in a section of an Inspector panel `panelWidth` px wide, with the panel's
    // classes and its scroll bar. Returns the panel, or null with the fixture's diagnostic.
    UIElement* LayOutInspector(InspectorLayoutTesting::InspectorLayoutFixture& fixture, ECS::EntityHandle socket,
                               uint32_t panelWidth)
    {
        // The width that the Inspector's scroll bar takes from its content (Vector3FieldLayoutTests).
        constexpr uint32_t kScrollBarWidth = 18;
        auto panel = std::make_unique<UIElement>();
        panel->AddClass("inspector-panel");
        auto content = std::make_unique<UIElement>();
        content->AddClass("inspector-scroll-content");
        auto section = std::make_unique<InspectorSection>("Bone Socket");
        Build(socket, nullptr, {}, section->GetContentRoot());
        content->AddChild(std::move(section));
        panel->AddChild(std::move(content));
        UIElement* raw = panel.get();
        fixture.ViewportW = panelWidth - kScrollBarWidth;
        return fixture.Build(std::move(panel)) ? raw : nullptr;
    }

    ECS::World World;
    BoneSocketResolveSystem Resolver{std::make_shared<BoneSocketResolutions>()};
    UIElement Parent;
    std::vector<std::function<void()>> Refreshes;
    Editor::UndoRedoService Undo;
    Editor::EditorChangeNotifications Notifications;
};

} // namespace

// A user who looks for the hand finds the humanoid slots first, each with its bone, and then the skeleton's bones.
TEST_F(BoneSocketInspectorTest, TheBoneFieldListsTheHumanoidSlotsThenTheBoneNames)
{
    const GUID modelGuid = GUID::Generate();
    PublishKnightRig(modelGuid);
    const Knight knight = AddKnight(modelGuid);
    const ECS::EntityHandle socket = AddSocket(knight.Entity, BoneSocket{});

    const BoneSocketBoneChoices choices = BoneSocketBoneChoices::Read(World, socket);
    EXPECT_EQ(LabelsOf(Search(choices, "")), (std::vector<std::string>{"Spine", "Left Hand", "Right Hand", "Root", "Spine",
                                                                       "Hand_R", "Hand_L"}));
    const std::vector<SearchResultItem> hands = Search(choices, "hand");
    ASSERT_EQ(LabelsOf(hands), (std::vector<std::string>{"Left Hand", "Right Hand", "Hand_R", "Hand_L"}));
    EXPECT_EQ(hands[1].Detail, "Humanoid slot, bone 'Hand_R'");
    EXPECT_EQ(hands[2].Detail, "Bone");
    EXPECT_EQ(LabelsOf(Search(choices, "hand_r")), (std::vector<std::string>{"Right Hand", "Hand_R"}))
        << "a slot is found by the name of its bone";

    // A slot pick sets the slot and clears the name; a bone pick sets the name and clears the slot.
    BoneSocket picked{};
    picked.SetBoneName("Hand_L");
    BoneSocketBoneChoices::Apply(std::any_cast<BoneSocketBoneChoices::Choice>(hands[1].UserData), picked);
    EXPECT_EQ(picked.HumanBone, Animation::HumanBone::RightHand);
    EXPECT_TRUE(picked.BoneNameView().empty());
    BoneSocketBoneChoices::Apply(std::any_cast<BoneSocketBoneChoices::Choice>(hands[2].UserData), picked);
    EXPECT_EQ(picked.HumanBone, Animation::HumanBone::None);
    EXPECT_EQ(picked.BoneNameView(), "Hand_R");
}

// The field shows the slot by its name; the inspector shows the offset rows, and the status has no section of its own.
TEST_F(BoneSocketInspectorTest, TheInspectorShowsTheBoneFieldAndTheOffsetsAndHidesTheStatus)
{
    const GUID modelGuid = GUID::Generate();
    PublishKnightRig(modelGuid);
    const Knight knight = AddKnight(modelGuid);
    BoneSocket slot{};
    slot.HumanBone = Animation::HumanBone::RightHand;
    const ECS::EntityHandle socket = AddSocket(knight.Entity, slot);
    Resolve();
    Build(socket);

    const UIElement* field = Parent.FindById(HashStringId("bone-socket-bone"));
    ASSERT_NE(field, nullptr);
    const Label* name = NameLabelOf(*field);
    ASSERT_NE(name, nullptr);
    EXPECT_EQ(name->GetText(), "Right Hand");
    EXPECT_NE(name->GetTooltip().find("'Hand_R'"), std::string::npos);

    Editor::EditorComponentTraits traits;
    ASSERT_TRUE(Editor::EditorComponentTraitsRegistry::Get().TryGet(ECS::GetComponentTypeId<BoneSocketStatus>(), traits));
    EXPECT_TRUE(traits.HideInInspector);
    ASSERT_TRUE(Editor::EditorComponentTraitsRegistry::Get().TryGet(ECS::GetComponentTypeId<BoneSocket>(), traits));
    EXPECT_EQ(traits.DisplayName, "Bone Socket");
}

// The notice states what the socket follows; an unknown name states the fix and offers the closest bone, as one undo
// step; a socket with no character says where to drag it.
TEST_F(BoneSocketInspectorTest, TheNoticeShowsTheStateOfTheSocketWithItsFix)
{
    const Knight knight = AddKnight(GUID{});
    const ECS::EntityHandle misnamed = AddSocket(knight.Entity, [] {
        BoneSocket socket{};
        socket.SetBoneName("hand_r");
        return socket;
    }());
    Resolve();
    ASSERT_EQ(World.GetComponent<BoneSocketStatus>(misnamed)->State, BoneSocketState::NoBone);
    Build(misnamed);

    auto* notice = FindTyped<EditorUI::InspectorNotice>(Parent, "bone-socket-status");
    ASSERT_NE(notice, nullptr);
    EXPECT_TRUE(notice->HasClass("inspector-notice-warning"));
    EXPECT_EQ(NoticeTitle(*notice), "No bone");
    EXPECT_EQ(NoticeText(*notice), "'Knight' has no bone 'hand_r'. Pick a bone in the Bone field. The closest bone is "
                                   "'Hand_R'.");
    Button* useClosest = NoticeAction(*notice);
    ASSERT_NE(useClosest, nullptr);
    EXPECT_EQ(useClosest->GetText(), "Use 'Hand_R'");
    Click(*useClosest);
    EXPECT_EQ(World.GetComponent<BoneSocket>(misnamed)->BoneNameView(), "Hand_R");
    ASSERT_TRUE(Undo.CanUndo());
    Undo.Undo();
    EXPECT_EQ(World.GetComponent<BoneSocket>(misnamed)->BoneNameView(), "hand_r") << "the fix is not one undo step";

    World.GetComponentForWrite<BoneSocket>(misnamed)->SetBoneName("Hand_R");
    Resolve();
    Parent.RemoveAllChildren();
    Build(misnamed);
    notice = FindTyped<EditorUI::InspectorNotice>(Parent, "bone-socket-status");
    ASSERT_NE(notice, nullptr);
    EXPECT_TRUE(notice->HasClass("inspector-notice-information"));
    EXPECT_EQ(NoticeText(*notice), "Bone socket 'RightHand' follows the bone 'Hand_R' of 'Knight'.");
    // The notice draws its glyph in its heading only, and a notice with no title hides its heading.
    const UIElement* heading = FindByClass(notice, "inspector-notice-heading");
    ASSERT_NE(heading, nullptr);
    EXPECT_FALSE(heading->HasClass("hidden")) << "the check of an attached socket does not show";
    EXPECT_EQ(NoticeTitle(*notice), "Attached");
    const UIElement* glyph = FindByClass(notice, "inspector-notice-glyph");
    ASSERT_NE(glyph, nullptr);
    EXPECT_TRUE(glyph->HasClass("inspector-notice-glyph-check"));

    const ECS::EntityHandle orphan = AddSocket(ECS::EntityHandle{}, BoneSocket{});
    Resolve();
    Parent.RemoveAllChildren();
    Build(orphan);
    notice = FindTyped<EditorUI::InspectorNotice>(Parent, "bone-socket-status");
    ASSERT_NE(notice, nullptr);
    EXPECT_TRUE(notice->HasClass("inspector-notice-warning"));
    EXPECT_NE(NoticeText(*notice).find("Drag this entity onto the character in the Hierarchy."), std::string::npos);
    EXPECT_EQ(Parent.FindById(HashStringId("bone-socket-pose")), nullptr) << "a socket with no character has no pose";
}

// A right-hand key in the wrong letter case offers the right hand, though the left hand comes first and is as near by
// edit distance. The button's undo step has the name of a pick in the Bone field.
TEST_F(BoneSocketInspectorTest, TheNoticeOffersTheBoneOfTheSameSideAndNamesItsStepAsAPick)
{
    const Knight knight = AddKnight(GUID{});
    auto* skeleton = SkeletonStore::Instance().Get(World.GetComponent<Components::SkeletonRef>(knight.Entity)->skeletonId);
    skeleton->BoneNames = {"Root", "Spine", "hand_l", "hand_r"};
    skeleton->BuildBoneNameLookup();
    const ECS::EntityHandle misnamed = AddSocket(knight.Entity, SocketOnBoneNamed("hand_R"));
    Resolve();
    ASSERT_EQ(World.GetComponent<BoneSocketStatus>(misnamed)->State, BoneSocketState::NoBone);
    Build(misnamed);

    auto* notice = FindTyped<EditorUI::InspectorNotice>(Parent, "bone-socket-status");
    ASSERT_NE(notice, nullptr);
    Button* useClosest = NoticeAction(*notice);
    ASSERT_NE(useClosest, nullptr);
    EXPECT_EQ(useClosest->GetText(), "Use 'hand_r'");
    Click(*useClosest);
    EXPECT_EQ(World.GetComponent<BoneSocket>(misnamed)->BoneNameView(), "hand_r");
    ASSERT_EQ(Undo.GetUndoCount(), 1u);
    EXPECT_STREQ(UndoStepAt(Undo, 0).GetName(), "Change Bone Socket Bone") << "the name of a pick in the Bone field";
    EXPECT_EQ(Undo.GetNextUndoStep().Title, "RightHand: Bone Name");

    // A key as near to both hands offers neither: the notice names both, and the Bone field picks one.
    World.GetComponentForWrite<BoneSocket>(misnamed)->SetBoneName("hand");
    Resolve();
    Parent.RemoveAllChildren();
    Build(misnamed);
    notice = FindTyped<EditorUI::InspectorNotice>(Parent, "bone-socket-status");
    ASSERT_NE(notice, nullptr);
    const Button* noKey = NoticeAction(*notice);
    ASSERT_NE(noKey, nullptr);
    EXPECT_TRUE(noKey->HasClass("hidden")) << "a tie offers a key";
    EXPECT_NE(NoticeText(*notice).find("The closest bones are 'hand_l' and 'hand_r'."), std::string::npos);
}

// The one-click fix waits for the resolve pass to see the new bone. Until then the notice keeps its place and its
// text, titled as checking, with its button inactive: no row moves under the pointer and a second click does nothing.
// A rebuild in that time names no bone as missing that the skeleton has; after the pass and one refresh, the notice
// reads attached, with no button.
TEST_F(BoneSocketInspectorTest, TheOneClickFixHoldsACheckingNoticeInPlaceUntilTheSocketAttaches)
{
    struct Case
    {
        const char* Key;
        const char* Fixed;
    };
    // A fix of the letter case only, and a fix away from the other side.
    for (const Case& fix : {Case{"hand_R", "hand_r"}, Case{"hand_r", "hand_r_1"}})
    {
        const Knight knight = AddKnight(GUID{});
        auto* skeleton =
            SkeletonStore::Instance().Get(World.GetComponent<Components::SkeletonRef>(knight.Entity)->skeletonId);
        skeleton->BoneNames = {"Root", "hand_l", "hand_r_1", "Spine"};
        if (std::string_view(fix.Fixed) == "hand_r")
            skeleton->BoneNames = {"Root", "Spine", "hand_l", "hand_r"};
        skeleton->BuildBoneNameLookup();
        const ECS::EntityHandle socket = AddSocket(knight.Entity, SocketOnBoneNamed(fix.Key));
        Resolve();
        int rebuilds = 0;
        Parent.RemoveAllChildren();
        Refreshes.clear();
        Build(socket, nullptr, [&rebuilds]() { ++rebuilds; });
        auto* notice = FindTyped<EditorUI::InspectorNotice>(Parent, "bone-socket-status");
        ASSERT_NE(notice, nullptr) << fix.Key;
        const std::string textBefore = NoticeText(*notice);
        Button* useClosest = NoticeAction(*notice);
        ASSERT_NE(useClosest, nullptr) << fix.Key;
        const size_t stepsBefore = Undo.GetUndoCount();
        Click(*useClosest);
        ASSERT_EQ(World.GetComponent<BoneSocket>(socket)->BoneNameView(), fix.Fixed);

        // The notice that was clicked stays, in its place, as a wait.
        EXPECT_EQ(rebuilds, 0) << fix.Key << ": the fix rebuilds the rows before the resolve pass";
        ASSERT_EQ(FindTyped<EditorUI::InspectorNotice>(Parent, "bone-socket-status"), notice) << fix.Key;
        EXPECT_EQ(NoticeTitle(*notice), "Checking") << fix.Key;
        EXPECT_EQ(NoticeText(*notice), textBefore) << fix.Key << ": the notice changes its height";
        EXPECT_FALSE(useClosest->HasClass("hidden")) << fix.Key << ": the button gives up its place";
        EXPECT_FALSE(useClosest->IsEnabled()) << fix.Key << ": the button takes a second click";
        Click(*useClosest);
        EXPECT_EQ(Undo.GetUndoCount(), stepsBefore + 1) << fix.Key << ": a second click made a step";
        for (const std::function<void()>& refresh : Refreshes)
            refresh();
        EXPECT_EQ(rebuilds, 0) << fix.Key << ": the wait ends before the resolve pass";

        // A rebuild for another reason, before the resolve pass runs.
        Parent.RemoveAllChildren();
        Refreshes.clear();
        Build(socket, nullptr, [&rebuilds]() { ++rebuilds; });
        notice = FindTyped<EditorUI::InspectorNotice>(Parent, "bone-socket-status");
        const std::string missing = std::string("has no bone '") + fix.Fixed + "'";
        EXPECT_TRUE(!notice || NoticeText(*notice).find(missing) == std::string::npos)
            << fix.Key << ": the notice names the fixed bone as missing: " << NoticeText(*notice);

        Resolve();
        for (const std::function<void()>& refresh : Refreshes)
            refresh();
        ASSERT_EQ(rebuilds, 1) << fix.Key << ": the refresh does not ask for a rebuild when the socket attaches";
        Parent.RemoveAllChildren();
        Refreshes.clear();
        Build(socket);
        notice = FindTyped<EditorUI::InspectorNotice>(Parent, "bone-socket-status");
        ASSERT_NE(notice, nullptr);
        EXPECT_EQ(NoticeTitle(*notice), "Attached") << fix.Key;
        const Button* button = NoticeAction(*notice);
        EXPECT_TRUE(!button || button->HasClass("hidden")) << fix.Key << ": an attached socket offers a fix";
        Parent.RemoveAllChildren();
        Refreshes.clear();
    }
}

// The Preview Pose holds the character in a clip at a time, and its bind pose returns the body to the bind pose.
TEST_F(BoneSocketInspectorTest, ThePreviewPoseDrivesThePreviewOfTheCharacter)
{
    const GUID clipGuid = GUID::Generate();
    auto clip = MakeShared<AnimationClip>(clipGuid, std::filesystem::path("Synthetic://Swing.anim"));
    clip->SetChannelsAndDurationForTest({}, 2.0f);
    Engine::Renderer::ClipStore::Instance().RegisterRuntimeClip(clipGuid, clip);
    const Knight knight = AddKnight(GUID{});
    Components::Animator animator{};
    animator.clipGuid.Set(clipGuid);
    World.AddComponentImmediate(knight.Entity, animator);
    World.AddComponentImmediate(knight.Entity, Components::AnimatorRef{});
    const ECS::EntityHandle socket = AddSocket(knight.Entity, [] {
        BoneSocket onHand{};
        onHand.SetBoneName("Hand_R");
        return onHand;
    }());
    Resolve();
    Build(socket);

    auto* pose = FindTyped<Editor::BoneSocketAuthoringPose>(Parent, "bone-socket-pose");
    ASSERT_NE(pose, nullptr);
    auto* dropdown = FindTyped<Dropdown>(*pose, "bone-socket-pose-dropdown");
    ASSERT_NE(dropdown, nullptr);
    EXPECT_EQ(dropdown->GetSelectedLabel(), "Bind pose");

    dropdown->SetSelectedIndex(1);
    EXPECT_FALSE(Undo.CanUndo()) << "holding a clip made an undo step";
    ASSERT_TRUE(Editor::AnimationPreviewManager::IsPreviewActive(knight.Entity)) << "the clip pick starts no preview";
    const auto* held = World.GetComponent<Components::AnimatorRef>(knight.Entity);
    EXPECT_NE(held->ClipIndex, 0u);
    EXPECT_TRUE(held->IsPaused()) << "the pose plays instead of holding";
    const Editor::BoneSocketPosePreview preview = Editor::BoneSocketPosePreview::ForSocket(World, socket);
    EXPECT_EQ(preview.Root(), knight.Entity);
    preview.SetTime(World, 1.5f);
    EXPECT_FLOAT_EQ(Engine::Renderer::Playback::ClipTimeOf(World, knight.Entity), 1.5f);

    // The clip posed the body; the bind pose puts it back.
    std::vector<float>& palette = SkeletonStore::Instance().GetRuntime(knight.RuntimeId)->CompactSkinMatrices.Write();
    std::fill(palette.begin(), palette.end(), 2.0f);
    dropdown->SetSelectedIndex(0);
    EXPECT_FALSE(Undo.CanUndo()) << "the bind pose made an undo step";
    EXPECT_FALSE(Editor::AnimationPreviewManager::IsPreviewActive(knight.Entity));
    EXPECT_EQ(World.GetComponent<Components::AnimatorRef>(knight.Entity)->ClipIndex, 0u);
    EXPECT_EQ(palette[0], 1.0f) << "the body keeps the clip's pose";
    EXPECT_EQ(palette[1], 0.0f) << "the body keeps the clip's pose";
}

// The start of play can leave the inspector as it was built in edit mode: its refresh asks for a rebuild when the play
// state differs from the one the rows were built for, so the Preview Pose rows turn inactive.
TEST_F(BoneSocketInspectorTest, ThePreviewPoseRowsAskForARebuildWhenPlayStarts)
{
    const Knight knight = AddKnight(GUID{});
    const ECS::EntityHandle socket = AddSocket(knight.Entity, SocketOnBoneNamed("Hand_R"));
    Resolve();
    Editor::PlayModeManager playMode;
    playMode.SetWorld(&World);
    EditorContext editor;
    editor.PlayMode = &playMode;
    int rebuilds = 0;
    Build(socket, &editor, [&rebuilds]() { ++rebuilds; });
    ASSERT_NE(FindTyped<Editor::BoneSocketAuthoringPose>(Parent, "bone-socket-pose"), nullptr);
    for (const std::function<void()>& refresh : Refreshes)
        refresh();
    ASSERT_EQ(rebuilds, 0) << "premise: the rows match edit mode";

    playMode.EnterPlayMode();
    ASSERT_TRUE(playMode.IsPlayingOrPaused());
    for (const std::function<void()>& refresh : Refreshes)
        refresh();
    EXPECT_EQ(rebuilds, 1) << "the Preview Pose rows stay as they were built when play starts";
    playMode.ExitPlayMode();
}

// A socket whose character's model still loads shows a wait, and the notice changes when the load fails: the state
// stays NoPose, so the end of the wait rebuilds the inspector.
TEST_F(BoneSocketInspectorTest, TheLoadingNoticeChangesWhenTheModelFailsToLoad)
{
    const GUID modelGuid = GUID::Generate();
    auto model = MakeShared<ModelInFlight>(modelGuid, std::filesystem::path("missing-knight.glb"));
    model->StartLoad();
    EngineCore::GetInstance().GetAssetManager().RegisterLoadedAsset(modelGuid, model);
    const ECS::EntityHandle knight = World.CreateEntity();
    World.AddComponentImmediate(knight, Components::MakeName("Knight"));
    Components::SkeletonRef noSkeletonYet{};
    noSkeletonYet.sourceModelGuid.Set(modelGuid);
    World.AddComponentImmediate(knight, noSkeletonYet);
    const ECS::EntityHandle socket = AddSocket(knight, SocketOnBoneNamed("Hand_R"));
    Resolve();
    ASSERT_EQ(World.GetComponent<BoneSocketStatus>(socket)->State, BoneSocketState::NoPose);
    int rebuilds = 0;
    Build(socket, nullptr, [&rebuilds]() { ++rebuilds; });
    auto* notice = FindTyped<EditorUI::InspectorNotice>(Parent, "bone-socket-status");
    ASSERT_NE(notice, nullptr);
    EXPECT_EQ(NoticeTitle(*notice), "Loading");
    EXPECT_EQ(NoticeText(*notice), "The model of its character is still loading.");
    for (const std::function<void()>& refresh : Refreshes)
        refresh();
    ASSERT_EQ(rebuilds, 0) << "premise: the model still loads";

    ASSERT_FALSE(model->Load());
    for (const std::function<void()>& refresh : Refreshes)
        refresh();
    EXPECT_EQ(rebuilds, 1) << "the notice still says that the model loads";
    Parent.RemoveAllChildren();
    Build(socket);
    notice = FindTyped<EditorUI::InspectorNotice>(Parent, "bone-socket-status");
    ASSERT_NE(notice, nullptr);
    EXPECT_EQ(NoticeTitle(*notice), "Model failed to load");
    EXPECT_EQ(NoticeText(*notice), "The model 'missing-knight.glb' of 'Knight' failed to load. The Console has the "
                                   "reason.");

    // A model that the project does not have reads as that, in its title too.
    World.GetComponentForWrite<Components::SkeletonRef>(knight)->sourceModelGuid.Set(GUID::Generate());
    Resolve();
    Parent.RemoveAllChildren();
    Build(socket);
    notice = FindTyped<EditorUI::InspectorNotice>(Parent, "bone-socket-status");
    ASSERT_NE(notice, nullptr);
    EXPECT_EQ(NoticeTitle(*notice), "Model not in project");
    EXPECT_EQ(NoticeText(*notice), "The model of 'Knight' is not in the project. Pick a model for 'Knight' that is "
                                   "in the project.");
}

// A socket that follows its bone writes its entity's Transform: the Transform section names the offsets to edit
// instead, over read-only rows. The character's own Transform stays editable, and so does a socket that does not
// follow a bone.
TEST_F(BoneSocketInspectorTest, ASocketEntityShowsItsTransformAsDriven)
{
    RegisterTransformInspector();
    const Knight knight = AddKnight(GUID{});
    World.AddComponentImmediate(knight.Entity, Components::Transform{});
    const ECS::EntityHandle socket = AddSocket(knight.Entity, SocketOnBoneNamed("Hand_R"));
    World.AddComponentImmediate(socket, Components::Transform{});
    const ECS::EntityHandle misnamed = AddSocket(knight.Entity, SocketOnBoneNamed("hand_r"));
    World.AddComponentImmediate(misnamed, Components::Transform{});
    Resolve();
    ASSERT_EQ(World.GetComponent<BoneSocketStatus>(socket)->State, BoneSocketState::Attached);
    ASSERT_EQ(World.GetComponent<BoneSocketStatus>(misnamed)->State, BoneSocketState::NoBone);

    UIElement socketSection;
    BuildTransform(socket, socketSection);
    auto* notice = FindTyped<EditorUI::InspectorNotice>(socketSection, "transform-driven");
    ASSERT_NE(notice, nullptr) << "the socket's Transform does not say that the socket writes it";
    EXPECT_NE(NoticeText(*notice).find("edit Position Offset and Rotation Offset in the Bone Socket section"),
              std::string::npos);
    const std::vector<const UIElement*> socketRows = TrsRowsOf(socketSection);
    ASSERT_EQ(socketRows.size(), 4u);
    for (const UIElement* row : socketRows)
        EXPECT_FALSE(row->IsEnabled()) << "a row of the socket's Transform takes edits";

    UIElement characterSection;
    BuildTransform(knight.Entity, characterSection);
    EXPECT_EQ(characterSection.FindById(HashStringId("transform-driven")), nullptr);
    for (const UIElement* row : TrsRowsOf(characterSection))
        EXPECT_TRUE(row->IsEnabled());

    // A socket that follows no bone writes no Transform: its rows take edits.
    UIElement misnamedSection;
    BuildTransform(misnamed, misnamedSection);
    EXPECT_EQ(misnamedSection.FindById(HashStringId("transform-driven")), nullptr)
        << "a socket that follows no bone says that it writes its Transform";
    for (const UIElement* row : TrsRowsOf(misnamedSection))
        EXPECT_TRUE(row->IsEnabled());
}

// An edit of a selection writes every selected entity: a socket among them makes the rows read-only, and the notice
// names it.
TEST_F(BoneSocketInspectorTest, ASelectionThatHoldsADrivenSocketShowsItsTransformAsDriven)
{
    RegisterTransformInspector();
    const Knight knight = AddKnight(GUID{});
    World.AddComponentImmediate(knight.Entity, Components::Transform{});
    const ECS::EntityHandle socket = AddSocket(knight.Entity, SocketOnBoneNamed("Hand_R"));
    World.AddComponentImmediate(socket, Components::Transform{});
    Resolve();

    UIElement section;
    BuildTransform(knight.Entity, section, {knight.Entity, socket});
    auto* notice = FindTyped<EditorUI::InspectorNotice>(section, "transform-driven");
    ASSERT_NE(notice, nullptr) << "a selection with a driven socket shows editable rows";
    EXPECT_EQ(NoticeText(*notice).rfind("Selected entity 'RightHand': The bone socket places this entity", 0), 0u);
    for (const UIElement* row : TrsRowsOf(section))
        EXPECT_FALSE(row->IsEnabled());
}

// The section menu's Paste All and Reset All are inactive on a driven Transform, and a Reset All reaches no edit.
TEST_F(BoneSocketInspectorTest, ADrivenTransformTakesNoPasteOrResetFromItsSectionMenu)
{
    RegisterTransformInspector();
    const Knight knight = AddKnight(GUID{});
    const ECS::EntityHandle socket = AddSocket(knight.Entity, SocketOnBoneNamed("Hand_R"));
    World.AddComponentImmediate(socket, Components::Transform::FromTRS(Mathematics::WorldPosition{0.0, 2.0, 0.0},
                                                                       Mathematics::Quaternion{}, {1.0f, 1.0f, 1.0f}));
    Resolve();

    InspectorSection section("Transform");
    BuildTransform(socket, section, {}, &section);
    const std::optional<InterceptableContextMenu::Capture> menu = OpenSectionHeaderMenu(section);
    ASSERT_TRUE(menu.has_value()) << "the section header opened no menu";
    const InterceptableContextMenu::CapturedItem* paste = CapturedItemAt(*menu, "Paste All Transform Values");
    const InterceptableContextMenu::CapturedItem* reset = CapturedItemAt(*menu, "Reset All Transform Values");
    ASSERT_NE(paste, nullptr);
    ASSERT_NE(reset, nullptr);
    EXPECT_FALSE(paste->Enabled) << "Paste All takes values for a driven Transform";
    EXPECT_FALSE(reset->Enabled) << "Reset All resets a driven Transform";

    ASSERT_TRUE(static_cast<bool>(menu->Invoke));
    menu->Invoke(reset->CommandId);
    EXPECT_FALSE(Undo.CanUndo()) << "a Reset All of a driven Transform made an undo step";
    const Mathematics::Vector3 position =
        World.GetComponent<Components::Transform>(socket)->GetPosition() - Mathematics::WorldPosition{};
    EXPECT_FLOAT_EQ(position.y, 2.0f) << "Reset All moved a driven Transform";
}

// Every bone is one row by its key: two bones of one name read apart, and a bone with no name is listed by its key.
TEST_F(BoneSocketInspectorTest, TheBoneFieldListsEveryBoneByItsKey)
{
    const Knight knight = AddKnight(GUID{});
    Engine::Renderer::SkeletonData& skeleton =
        *SkeletonStore::Instance().Get(SkeletonStore::Instance().GetRuntimeSkeletonId(knight.RuntimeId));
    skeleton.BoneNames[3] = "Hand_R";
    skeleton.BoneNames[0] = "";
    skeleton.BuildBoneNameLookup();
    const ECS::EntityHandle socket = AddSocket(knight.Entity, BoneSocket{});

    const BoneSocketBoneChoices choices = BoneSocketBoneChoices::Read(World, socket);
    const std::vector<SearchResultItem> rows = Search(choices, "");
    ASSERT_EQ(LabelsOf(rows), (std::vector<std::string>{"Node#0", "Spine", "Hand_R", "Hand_R#2"}));
    EXPECT_EQ(rows[0].Detail, "Bone with no name in the file");
    EXPECT_EQ(rows[2].Detail, "Bone");
    EXPECT_EQ(rows[3].Detail, "Bone named 'Hand_R' in the file");

    // A pick of the second row selects the second bone of the name.
    BoneSocket picked{};
    BoneSocketBoneChoices::Apply(std::any_cast<BoneSocketBoneChoices::Choice>(rows[3].UserData), picked);
    EXPECT_EQ(picked.BoneNameView(), "Hand_R#2");
    EXPECT_EQ(skeleton.FindBoneByKey(picked.BoneNameView()), 3u);

    // A name too long for a key is found by any part of it, also by the part that its key leaves out.
    skeleton.BoneNames[1] = std::string(60, 'a') + "LongTail";
    skeleton.BuildBoneNameLookup();
    const std::vector<SearchResultItem> longRows = Search(BoneSocketBoneChoices::Read(World, socket), "longtail");
    ASSERT_EQ(longRows.size(), 1u) << "a bone is not found by the end of its name in the file";
    EXPECT_EQ(longRows[0].Label, skeleton.BoneKeys[1]);
}

// Position Offset and Rotation Offset are one three-axis row each, as the Transform's rows. Rotation Offset takes the
// Transform's unit: 90 typed in Y stores a quarter turn about Y, and one Undo puts the socket back.
TEST_F(BoneSocketInspectorTest, TheOffsetsAreOneThreeAxisRowEachAndTheRotationTakesDegrees)
{
    const GUID modelGuid = GUID::Generate();
    PublishKnightRig(modelGuid);
    const Knight knight = AddKnight(modelGuid);
    BoneSocket slot{};
    slot.HumanBone = Animation::HumanBone::RightHand;
    const ECS::EntityHandle socket = AddSocket(knight.Entity, slot);
    Resolve();
    Build(socket);

    ASSERT_NE(FindTyped<Vector3Field>(Parent, "bone-socket-position-offset"), nullptr);
    ASSERT_NE(FindTyped<Vector3Field>(Parent, "bone-socket-rotation-offset"), nullptr);
    EXPECT_FALSE(AnyLabelHolds(Parent, "Offset.")) << "an offset still shows one row per axis";

    ASSERT_NO_FATAL_FAILURE(TypeIntoAxis(Parent, "bone-socket-rotation-offset.Y", "90"));
    // A quarter turn about Y: the quaternion's y and w parts are both the square root of one half, and x and z are 0.
    // The parts are read, not Euler angles: Y at 90 degrees is the Euler form's gimbal lock, where its read-back loses
    // precision.
    const glm::quat stored = World.GetComponent<BoneSocket>(socket)->RotationOffset.GetGLM();
    EXPECT_NEAR(stored.y, 0.70710678f, 1e-5f);
    EXPECT_NEAR(stored.w, 0.70710678f, 1e-5f);
    EXPECT_NEAR(stored.x, 0.0f, 1e-5f);
    EXPECT_NEAR(stored.z, 0.0f, 1e-5f);

    ASSERT_NO_FATAL_FAILURE(TypeIntoAxis(Parent, "bone-socket-position-offset.Z", "0.05"));
    EXPECT_NEAR(World.GetComponent<BoneSocket>(socket)->PositionOffset.z, 0.05f, 1e-6f);
    ASSERT_TRUE(Undo.CanUndo());
    Undo.Undo();
    EXPECT_NEAR(World.GetComponent<BoneSocket>(socket)->PositionOffset.z, 0.0f, 1e-6f) << "an offset edit is not one step";
}

// At the Inspector's default width, and in a panel about 360 px wide, every row label of the section shows its whole
// text, with no ellipsis.
TEST_F(BoneSocketInspectorTest, EveryRowLabelIsWholeAtTheInspectorsDefaultWidth)
{
    // The Inspector panel's width as the Editor opens it in a window 1600 px wide, and the row width there.
    constexpr uint32_t kDefaultInspectorWidth = 319;
    constexpr float kDefaultRowWidth = 249.0f;
    constexpr uint32_t kWideInspectorWidth = 360;
    const GUID clipGuid = GUID::Generate();
    auto clip = MakeShared<AnimationClip>(clipGuid, std::filesystem::path("Synthetic://Swing.anim"));
    clip->SetChannelsAndDurationForTest({}, 2.0f);
    Engine::Renderer::ClipStore::Instance().RegisterRuntimeClip(clipGuid, clip);
    const GUID modelGuid = GUID::Generate();
    PublishKnightRig(modelGuid);
    const Knight knight = AddKnight(modelGuid);
    Components::Animator animator{};
    animator.clipGuid.Set(clipGuid);
    World.AddComponentImmediate(knight.Entity, animator);
    World.AddComponentImmediate(knight.Entity, Components::AnimatorRef{});
    BoneSocket slot{};
    slot.HumanBone = Animation::HumanBone::RightHand;
    const ECS::EntityHandle socket = AddSocket(knight.Entity, slot);
    Resolve();

    const std::vector<std::string> shown{"Bone", "Position Offset", "Rotation Offset", "Inherit Scale", "Preview Pose"};
    for (const uint32_t panelWidth : {kDefaultInspectorWidth, kWideInspectorWidth})
    {
        SCOPED_TRACE(panelWidth);
        InspectorLayoutTesting::InspectorLayoutFixture fixture;
        UIElement* panel = LayOutInspector(fixture, socket, panelWidth);
        if (!panel)
            GTEST_SKIP() << fixture.Diagnostic;
        const UIElement* row = FindByClass(panel, "inspector-row");
        ASSERT_NE(row, nullptr);
        if (panelWidth == kDefaultInspectorWidth)
            ASSERT_NEAR(row->GetLayoutWidth(), kDefaultRowWidth, 1.0f) << "the rows are not as wide as in the Editor";
        std::vector<std::string> texts;
        ExpectRowLabelsWhole(*fixture.Ui, *panel, texts);
        EXPECT_EQ(texts, shown);
    }
}

// Inherit Scale sets the socket's InheritBoneScale, and one Undo puts it back.
TEST_F(BoneSocketInspectorTest, InheritScaleSetsTheSocketsFieldAsOneUndoStep)
{
    const Knight knight = AddKnight(GUID{});
    const ECS::EntityHandle socket = AddSocket(knight.Entity, BoneSocket{});
    Resolve();
    Build(socket);

    auto* toggle = FindTyped<Toggle>(Parent, "bone-socket-inherit-scale");
    ASSERT_NE(toggle, nullptr);
    const UIElement* label = InspectorUI::RowLabel(InspectorUI::RowOfControl(toggle));
    ASSERT_NE(label, nullptr);
    EXPECT_NE(label->GetTooltip().find("bone's scale"), std::string::npos);
    toggle->SetValue(true);
    EXPECT_TRUE(World.GetComponent<BoneSocket>(socket)->InheritBoneScale);
    ASSERT_TRUE(Undo.CanUndo());
    Undo.Undo();
    EXPECT_FALSE(World.GetComponent<BoneSocket>(socket)->InheritBoneScale);
}

// The bones that move the body come before the rig's helper bones that the skin does not bind, and a helper bone says
// what it is: a search for the hand lists the deforming hand bone before the helper.
TEST_F(BoneSocketInspectorTest, TheBoneListPutsTheBonesThatMoveTheBodyBeforeTheRigsHelperBones)
{
    const GUID modelGuid = GUID::Generate();
    PublishKnightRig(modelGuid);
    const Knight knight = AddKnight(modelGuid);
    Engine::Renderer::SkeletonData& skeleton =
        *SkeletonStore::Instance().Get(SkeletonStore::Instance().GetRuntimeSkeletonId(knight.RuntimeId));
    // The skin binds Spine and Hand_L; Root and Hand_R are helper bones.
    skeleton.JointNodes = {1, 3};
    skeleton.SkinJointCount = 2;
    const ECS::EntityHandle socket = AddSocket(knight.Entity, BoneSocket{});

    const std::vector<SearchResultItem> hands = Search(BoneSocketBoneChoices::Read(World, socket), "hand");
    ASSERT_EQ(LabelsOf(hands), (std::vector<std::string>{"Left Hand", "Right Hand", "Hand_L", "Hand_R"}));
    EXPECT_EQ(hands[2].Detail, "Bone");
    EXPECT_EQ(hands[3].Detail, "Helper bone: moves no part of the body");
}

// A socket that names a humanoid slot under a skeleton with no humanoid rig has a heading of its own, and the Bone field
// shows the slot whole, marked missing, with the cause in its tooltip.
TEST_F(BoneSocketInspectorTest, ASlotSocketUnderASkeletonWithNoHumanoidRigSaysSoAndTheFieldShowsTheSlotWhole)
{
    const Knight knight = AddKnight(GUID{});
    BoneSocket slot{};
    slot.HumanBone = Animation::HumanBone::RightHand;
    const ECS::EntityHandle socket = AddSocket(knight.Entity, slot);
    Resolve();
    ASSERT_EQ(World.GetComponent<BoneSocketStatus>(socket)->State, BoneSocketState::NoBone);
    Build(socket);

    auto* notice = FindTyped<EditorUI::InspectorNotice>(Parent, "bone-socket-status");
    ASSERT_NE(notice, nullptr);
    EXPECT_EQ(NoticeTitle(*notice), "No humanoid rig");
    const UIElement* field = Parent.FindById(HashStringId("bone-socket-bone"));
    ASSERT_NE(field, nullptr);
    const Label* name = NameLabelOf(*field);
    ASSERT_NE(name, nullptr);
    EXPECT_EQ(name->GetText(), "Right Hand");
    EXPECT_TRUE(name->HasClass("missing"));
    EXPECT_NE(name->GetTooltip().find("no humanoid rig"), std::string::npos);
}

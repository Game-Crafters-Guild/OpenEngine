#include "Inspectors/HumanoidRigInspector.h"

#include "InspectorRegistry.h"
#include "Inspectors/InspectorUIHelpers.h"

#include "Animation/HumanBone.h"
#include "Animation/Humanoid/HumanoidNameMatcher.h"
#include "Animation/Humanoid/HumanoidRig.h"
#include "Animation/Humanoid/HumanoidRigEdit.h"
#include "Animation/AnimationClip.h"
#include "Animation/Skeleton/SkeletonData.h"
#include "AssetCore/Asset.h"
#include "AssetCore/AssetSave.h"
#include "Assets/AnimationClip.h"
#include "Assets/AssetManager.h"
#include "Assets/SourceAssetSaveFailure.h"
#include "Assets/ModelAsset.h"
#include "Core/Engine.h"
#include "ECSModules/Rendering/ClipStore.h"
#include "ECSModules/Rendering/SkeletonStore.h"
#include "Engine/Rendering/AnimatorScenePlayback.h"
#include "Scene/AssetManagerSceneResolver.h"
#include "UI/AssetField.h"

#include "UI/Controls/Button.h"
#include "UI/Controls/Dropdown.h"
#include "UI/Controls/FloatField.h"
#include "UI/Controls/IntField.h"
#include "UI/Controls/Label.h"
#include "UI/Controls/TextField.h"
#include "UI/StyleProperties.h"
#include "UI/UIElement.h"
#include "UndoRedo/History/HistoryAssetFile.h"
#include "UndoRedo/UndoRedoService.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <functional>
#include <future>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

namespace GameEngine
{

using InspectorUI::AddTextBlock;

namespace
{

// Color codes used by the body-diagram-style status pills. ARGB.
constexpr uint32_t kStatusColorMapped       = 0xFF40C040u;
constexpr uint32_t kStatusColorRequired     = 0xFFE04040u;
constexpr uint32_t kStatusColorOptional     = 0xFF707070u;
constexpr uint32_t kAttachmentRowAccent     = 0xFF8FBCFFu;
constexpr uint32_t kIdentityRotationLabel   = 0xFF707070u;
constexpr uint32_t kPerturbedRotationLabel  = 0xFFE0C840u;

constexpr float kRotationIdentityEpsilonW = 0.99995f;

std::string FormatGuid(const ::GameEngine::GUID& g)
{
    return g.IsNull() ? std::string("<null>") : g.ToString();
}

bool IsRotationIdentity(const Mathematics::Quaternion& q)
{
    return q.GetGLM().w >= kRotationIdentityEpsilonW;
}

Editor::UndoRedoService* s_UndoService = nullptr;
// The inspector root and the rig it shows. An undo step rebuilds the root only while it shows the step's rig.
UIElement::WeakRef<> s_ShownRoot;
Animation::HumanoidRig* s_ShownRig = nullptr;

// The choices and the result of "Bake from clip frame". They outlive a rebuild of the inspector and reset when it
// shows another rig.
struct ClipFrameBake
{
    GUID Clip;
    float TimeSeconds = 0.0f;
    std::string Result;
};
ClipFrameBake s_ClipFrameBake;

void RequestRebuild(UIElement* root, Animation::HumanoidRig* rig);

// After an undo or a redo, rebuilds the inspector so that its fields show the loaded rig. The line of the last bake
// goes: it no longer tells what the rig holds.
void ShowRigReplay(Asset& rig)
{
    if (&rig != s_ShownRig)
        return;
    s_ClipFrameBake.Result.clear();
    RequestRebuild(s_ShownRoot.Get(), s_ShownRig);
}

// Changes the rig with `change` and saves it to its file as one undo step named `label`. When `change` gives false, it
// changed nothing, and nothing is saved. False when the edit is not on disk: the user is told (TellSourceAssetSave),
// and the rig holds what its file holds. The question comes before the change, because a file that does not read now
// cannot give the values of before back.
bool EditRig(Animation::HumanoidRig& rig, const std::string& label,
             const std::function<bool(Animation::HumanoidRig&)>& change)
{
    constexpr std::string_view kKind = "Humanoid Rig";
    if (Editor::MayEditSourceAsset(kKind, rig))
    {
        if (!change(rig))
            return false;
        Editor::UndoRedoService::InteractiveEdit edit;
        if (s_UndoService)
            edit = s_UndoService->BeginInteractiveEdit(
                "Humanoid Rig " + label,
                Editor::MakeAssetFileTarget(rig, EngineCore::GetInstance().TryGetAssetManager(),
                                            {.ShowReplay = &ShowRigReplay}));
        const auto save = [&rig, kKind]
        { return Editor::TellSourceAssetSave(kKind, rig.GetPath(), rig.Save(), Editor::SourceAssetSave::Edit); };
        if (edit.CommitSave(save))
            return true;
    }
    (void)rig.Reload();
    if (&rig == s_ShownRig)
        RequestRebuild(s_ShownRoot.Get(), &rig);
    return false;
}

// Find an existing canonical mapping or append a new one. Returns a
// reference to the mapping in BoneMapMutable().
Animation::HumanoidBoneMapping&
GetOrAddMappingFor(Animation::HumanoidRig& rig, Animation::HumanBone canonical)
{
    auto& bm = rig.BoneMapMutable();
    for (auto& m : bm)
    {
        if (m.Canonical == canonical)
            return m;
    }
    Animation::HumanoidBoneMapping m;
    m.Canonical = canonical;
    bm.push_back(m);
    return bm.back();
}

// Adds a child UIElement and returns the raw pointer for further mutation.
template <typename T>
T* AddChildPtr(UIElement* parent, std::unique_ptr<T> child)
{
    T* raw = child.get();
    if (parent)
        parent->AddChild(std::move(child));
    return raw;
}

void ClearChildren(UIElement* root)
{
    if (!root)
        return;
    root->RemoveAllChildren();
}

// The set of canonical bones surfaced in the body-diagram. Mirrors plan §4
// Phase 7b: the 22 anatomical body slots (no fingers — those get a separate
// list because each hand has 15 entries).
constexpr std::array<Animation::HumanBone, 22> kBodySlotsInOrder = {
    Animation::HumanBone::Hips,
    Animation::HumanBone::Spine,
    Animation::HumanBone::Chest,
    Animation::HumanBone::UpperChest,
    Animation::HumanBone::Neck,
    Animation::HumanBone::Head,
    Animation::HumanBone::LeftShoulder,
    Animation::HumanBone::LeftUpperArm,
    Animation::HumanBone::LeftLowerArm,
    Animation::HumanBone::LeftHand,
    Animation::HumanBone::RightShoulder,
    Animation::HumanBone::RightUpperArm,
    Animation::HumanBone::RightLowerArm,
    Animation::HumanBone::RightHand,
    Animation::HumanBone::LeftUpperLeg,
    Animation::HumanBone::LeftLowerLeg,
    Animation::HumanBone::LeftFoot,
    Animation::HumanBone::LeftToes,
    Animation::HumanBone::RightUpperLeg,
    Animation::HumanBone::RightLowerLeg,
    Animation::HumanBone::RightFoot,
    Animation::HumanBone::RightToes,
};

uint32_t StatusColorForSlot(const Animation::HumanoidBoneMapping* mapping,
                            Animation::HumanBone canonical)
{
    if (mapping && !mapping->SourceBoneName.empty())
        return kStatusColorMapped;
    if (Animation::HumanoidNameMatcher::IsRequiredBone(canonical))
        return kStatusColorRequired;
    return kStatusColorOptional;
}

// Forward decls: full builder + per-section helpers can call back into the
// rebuild pipeline.
void BuildHumanoidRigInspector(UIElement* root, Animation::HumanoidRig* rig);

void RequestRebuild(UIElement* root, Animation::HumanoidRig* rig)
{
    if (!root || !rig)
        return;
    auto action = [root, rig]()
    {
        ClearChildren(root);
        BuildHumanoidRigInspector(root, rig);
    };
    root->PostAction(std::move(action));
}

// Build the dropdown of source-bone names suggested by the matcher's known
// pattern table. The dropdown defaults to the current binding when present.
// In Phase 7b we don't have access to the live source skeleton from the
// inspector — we surface the SourceBoneName as a freeform TextField for
// fallback editing alongside the dropdown.
void BuildBoneSlotRow(UIElement* host,
                      Animation::HumanoidRig* rig,
                      Animation::HumanBone canonical,
                      const Animation::HumanoidBoneMapping* mapping)
{
    auto row = std::make_unique<UIElement>();
    row->AddClass("humanoid-rig-slot-row");

    // Status pill — colored square indicating mapped/required-unmapped/
    // optional-unmapped state.
    auto pill = std::make_unique<UIElement>();
    pill->AddClass("humanoid-rig-slot-pill");
    pill->Style().Set(Style::BackgroundColor, StatusColorForSlot(mapping, canonical));
    row->AddChild(std::move(pill));

    auto label = std::make_unique<Label>();
    label->AddClass("humanoid-rig-slot-name");
    label->SetText(Animation::HumanBoneToString(canonical));
    row->AddChild(std::move(label));

    auto field = std::make_unique<TextField>();
    field->AddClass("humanoid-rig-slot-source");
    field->SetValue(mapping ? mapping->SourceBoneName : std::string());
    field->SetOnValueChanged(
        [rig, canonical](const std::string& newValue)
        {
            if (!rig)
                return;
            // The field also reports a text that was typed and taken back. That is no edit, and it adds no mapping.
            const auto& mappings = rig->BoneMap();
            const auto mapped = std::ranges::find(mappings, canonical, &Animation::HumanoidBoneMapping::Canonical);
            if (mapped == mappings.end() ? newValue.empty() : mapped->SourceBoneName == newValue)
                return;
            EditRig(*rig, "Source Bone", [canonical, &newValue](Animation::HumanoidRig& edited)
            {
                auto& m = GetOrAddMappingFor(edited, canonical);
                m.SourceBoneName = newValue;
                // A typed name addresses the first bone of that name; the
                // RetargetSession resolver repopulates the cached index on next bind.
                m.SourceBoneOccurrence = 0;
                m.CachedSourceIndex = ~0u;
                return true;
            });
        });
    row->AddChild(std::move(field));

    // A repeated name: the row shows which bone of that name it maps, and the user can pick another.
    if (rig && mapping && !mapping->SourceBoneName.empty() && Animation::SourceNameRepeats(*rig, *mapping))
    {
        auto occurrenceLabel = std::make_unique<Label>();
        occurrenceLabel->AddClass("humanoid-rig-slot-occurrence-label");
        occurrenceLabel->SetText("Bone #");
        occurrenceLabel->SetTooltip("0 is the first bone of this name");
        row->AddChild(std::move(occurrenceLabel));

        constexpr auto kMaxShownOccurrence = static_cast<uint32_t>(std::numeric_limits<int>::max());
        auto occurrence = std::make_unique<IntField>();
        occurrence->AddClass("humanoid-rig-slot-occurrence");
        occurrence->SetRange(0, std::numeric_limits<int>::max());
        occurrence->SetValue(static_cast<int>(std::min(mapping->SourceBoneOccurrence, kMaxShownOccurrence)));
        occurrence->SetTooltip("Which bone of this name the row maps: 0 is the first bone of this name in skeleton order");
        occurrence->SetOnValueChanged(
            [rig, canonical](const int& value)
            {
                EditRig(*rig, "Bone #", [canonical, value](Animation::HumanoidRig& edited)
                {
                    return Animation::SetSourceBoneOccurrence(edited, canonical,
                                                              static_cast<uint32_t>(std::max(value, 0)));
                });
            });
        row->AddChild(std::move(occurrence));
    }

    // Trash / clear binding button.
    auto clearBtn = std::make_unique<Button>();
    clearBtn->AddClass("humanoid-rig-slot-clear");
    clearBtn->SetText("X");
    clearBtn->RegisterEventHandler(kEventButtonClick, [rig, canonical, host](UIEvent&)
        {
            if (!rig)
                return;
            EditRig(*rig, "Clear Source Bone", [canonical](Animation::HumanoidRig& edited)
            {
                for (auto& m : edited.BoneMapMutable())
                {
                    if (m.Canonical == canonical && !m.SourceBoneName.empty())
                    {
                        m.SourceBoneName.clear();
                        m.CachedSourceIndex = ~0u;
                        return true;
                    }
                }
                return false;
            });
            // Walk up to the inspector root to request rebuild.
            UIElement* cur = host;
            while (cur && !cur->HasClass("humanoid-rig-inspector"))
                cur = cur->GetParent();
            if (cur)
                RequestRebuild(cur, rig);
        });
    row->AddChild(std::move(clearBtn));

    // Show retarget-pose status (identity vs perturbed) so the user sees at
    // a glance which bones have hand-edited deltas.
    if (mapping)
    {
        auto rotLabel = std::make_unique<Label>();
        rotLabel->AddClass("humanoid-rig-slot-rotation-status");
        rotLabel->SetText(IsRotationIdentity(mapping->RetargetPoseRotation)
                              ? std::string("identity")
                              : std::string("delta"));
        rotLabel->Style().Set(Style::Color,
                                  IsRotationIdentity(mapping->RetargetPoseRotation)
                                      ? kIdentityRotationLabel
                                      : kPerturbedRotationLabel);
        row->AddChild(std::move(rotLabel));
    }

    host->AddChild(std::move(row));
}

void BuildBodyDiagramSection(UIElement* root, Animation::HumanoidRig* rig)
{
    AddTextBlock(root, "Body diagram:", "inspector-section-subheader");

    auto host = std::make_unique<UIElement>();
    host->AddClass("humanoid-rig-body-diagram");

    for (auto canonical : kBodySlotsInOrder)
    {
        const Animation::HumanoidBoneMapping* mapping = nullptr;
        for (const auto& m : rig->BoneMap())
        {
            if (m.Canonical == canonical)
            {
                mapping = &m;
                break;
            }
        }
        BuildBoneSlotRow(host.get(), rig, canonical, mapping);
    }

    root->AddChild(std::move(host));
}

// The clip's source model as the bake finds it, by GUID or by path.
struct ClipModel
{
    // Whose bone indices the clip's tracks use. Null when the clip names no model or its model gives none: the bake
    // then takes the first track of each bone name.
    const Animation::SkeletonData* Skeleton = nullptr;
    // Loading: nothing is baked yet, since a bake by names could take another bone's track of the same name.
    // NotInProject, LoadFailed: the bake goes by track names, and its line says why.
    enum class State { Usable, Loading, NotInProject, LoadFailed } Is = State::Usable;
    // The named model for the line: its path, else its GUID.
    std::string Name;
};

ClipModel FindClipModel(const Animation::AnimationClip& clip)
{
    ClipModel found;
    if (!clip.NamesSourceModel())
        return found;
    AssetManager& assets = EngineCore::GetInstance().GetAssetManager();
    // A lookup through the resolver's const queries: the unknown-file mode has no effect.
    const Scene::AssetManagerSceneResolver lookup(assets, assets.GetAssetRoot(),
                                                  Scene::AssetManagerSceneResolver::UnknownFile::AssignGuid);
    const AssetReference modelRef = ResolveClipSourceModel(lookup, clip);
    found.Name = modelRef.path.empty() ? clip.GetSourceModel().guid.ToString() : modelRef.path;
    if (modelRef.guid.IsNull())
    {
        found.Is = ClipModel::State::NotInProject;
        return found;
    }
    // Never waits: a load in flight answers "loading"; a model whose load failed answers at once with no asset.
    AssetFuture future = assets.LoadAssetAsync(modelRef.guid, AssetLoadPriority::High);
    const bool ready = !future.Valid() || future.wait_for(std::chrono::milliseconds(0)) == std::future_status::ready;
    const SharedPtr<Asset> asset = ready && future.Valid() ? future.get() : nullptr;
    if (!ready || (asset && asset->IsLoading()))
        found.Is = ClipModel::State::Loading;
    else if (!asset)
        found.Is = ClipModel::State::LoadFailed;
    const auto* model = dynamic_cast<const ModelAsset*>(asset.get());
    if (model && model->GetSkeletonId() != 0)
        found.Skeleton = Engine::Renderer::SkeletonStore::Instance().Get(model->GetSkeletonId());
    return found;
}

// Bakes the rig's retarget pose from the chosen clip at the chosen time, as one undo step. Returns the text the
// user reads: how many bones changed, or why none did.
std::string BakeRetargetPoseFromChosenClip(Animation::HumanoidRig& rig)
{
    bool modelLoading = false;
    const uint32 clipIndex = Engine::Renderer::ResolvePlaybackClipIndex(
        s_ClipFrameBake.Clip, GUID{}, GUID{}, EngineCore::GetInstance().GetAssetManager(), &modelLoading);
    const SharedPtr<Animation::AnimationClip> clip =
        clipIndex != 0 ? Engine::Renderer::ClipStore::Instance().Get(clipIndex) : nullptr;
    if (!clip && modelLoading)
        return "Nothing baked yet: the model that holds the clip is loading. Bake again in a moment.";
    if (!clip)
        return "Nothing baked: the clip did not load. Choose the clip again.";

    // A time past the clip's end is its last frame; the field shows the time that was baked.
    s_ClipFrameBake.TimeSeconds = std::min(s_ClipFrameBake.TimeSeconds, clip->GetDuration());
    const ClipModel model = FindClipModel(*clip);
    if (model.Is == ClipModel::State::Loading)
        return "Nothing baked yet: the clip's model is loading. Bake again in a moment.";
    const Animation::SkeletonData noSkeleton{};
    std::optional<int> bones; // empty while the edit was refused before the bake
    const bool isSaved = EditRig(rig, "Bake Retarget Pose", [&](Animation::HumanoidRig& edited)
    {
        bones = Animation::BakeRetargetPoseFromClipFrame(
            edited, *clip, model.Skeleton ? *model.Skeleton : noSkeleton, s_ClipFrameBake.TimeSeconds);
        return *bones != 0;
    });
    if (!isSaved && bones != 0)
        return "Nothing baked: the rig file could not be saved, so the bake is not saved. The Log says why and "
               "what to do.";
    const int baked = bones.value_or(0);
    std::ostringstream text;
    if (baked == 0)
    {
        text << "Nothing baked: no rotation track of this clip has the name of a source bone of this rig. Choose a "
                "clip made for the rig's skeleton.";
    }
    else
    {
        text << "Baked " << baked << (baked == 1 ? " bone" : " bones") << " from the clip at "
             << s_ClipFrameBake.TimeSeconds << " s.";
    }
    if (model.Is == ClipModel::State::NotInProject || model.Is == ClipModel::State::LoadFailed)
    {
        const bool notInProject = model.Is == ClipModel::State::NotInProject;
        text << " The clip's model '" << model.Name
             << (notInProject ? "' is not in the project" : "' could not be loaded");
        if (baked == 0)
            text << " either.";
        else
            text << ": where the clip has two tracks of one bone name, the bake took the first."
                 << (notInProject ? " Add the model to the project and bake again." : "");
    }
    return text.str();
}

// The clip, the time in seconds and the Bake button, with the result of the last bake below them.
void BuildBakeFromClipFrameRow(UIElement* root, Animation::HumanoidRig* rig)
{
    auto row = std::make_unique<UIElement>();
    row->AddClass("humanoid-rig-retargetpose-row");

    auto bake = std::make_unique<Button>();
    Button* bakeButton = bake.get();
    bake->AddClass("humanoid-rig-retargetpose-bake");
    bake->SetText("Bake from clip frame");
    bake->SetEnabled(!s_ClipFrameBake.Clip.IsNull());
    bake->RegisterEventHandler(kEventButtonClick, [rig, root](UIEvent&)
        {
            if (!rig || s_ClipFrameBake.Clip.IsNull())
                return;
            s_ClipFrameBake.Result = BakeRetargetPoseFromChosenClip(*rig);
            RequestRebuild(root, rig);
        });

    auto clipField = std::make_unique<AssetField>();
    clipField->AddClass("humanoid-rig-retargetpose-bake-clip");
    clipField->SetAcceptedTypes({AssetType::Animation});
    clipField->SetAssetRegistry(&EngineCore::GetInstance().GetAssetManager().GetRegistry());
    clipField->SetValue(s_ClipFrameBake.Clip);
    clipField->SetTooltip("The clip to bake the retarget pose from");
    clipField->SetOnValueChanged([bakeButton](const GUID& clip)
        {
            s_ClipFrameBake.Clip = clip;
            bakeButton->SetEnabled(!clip.IsNull());
        });
    row->AddChild(std::move(clipField));

    auto time = std::make_unique<FloatField>();
    time->AddClass("humanoid-rig-retargetpose-bake-time");
    time->SetValue(s_ClipFrameBake.TimeSeconds);
    time->SetTooltip("The time in the clip to bake, in seconds");
    time->SetOnValueChanged([](const float& seconds) { s_ClipFrameBake.TimeSeconds = std::max(0.0f, seconds); });
    row->AddChild(std::move(time));

    row->AddChild(std::move(bake));
    root->AddChild(std::move(row));
    if (!s_ClipFrameBake.Result.empty())
        AddTextBlock(root, s_ClipFrameBake.Result, "inspector-text")->AddClass("humanoid-rig-retargetpose-bake-result");
}

void BuildRetargetPoseButtonsSection(UIElement* root, Animation::HumanoidRig* rig)
{
    AddTextBlock(root, "Retarget pose authoring:", "inspector-section-subheader");

    auto row = std::make_unique<UIElement>();
    row->AddClass("humanoid-rig-retargetpose-row");

    {
        auto btn = std::make_unique<Button>();
        btn->AddClass("humanoid-rig-retargetpose-capture");
        btn->SetText("Capture from preview");
        btn->RegisterEventHandler(kEventButtonClick, [rig, root](UIEvent&)
            {
                if (!rig)
                    return;
                // Phase 7b CPU seam: the editor's AnimationPreviewManager
                // owns the live preview-pose; the inspector currently
                // lacks a stable hook into per-bone local rotations until
                // Phase 7c lands the embedded viewport. As a defensive
                // fallback we leave the rig untouched but stamp identity on
                // any bone whose source name is empty (consistent with the
                // matcher's "no source" behavior). See plan §4 Phase 7b.
                EditRig(*rig, "Capture Retarget Pose", [](Animation::HumanoidRig& edited)
                {
                    for (auto& m : edited.BoneMapMutable())
                    {
                        if (m.SourceBoneName.empty())
                        {
                            m.RetargetPoseRotation = Mathematics::Quaternion::Identity();
                            m.HandTurnSource = Animation::HandTurn::AsWritten;
                        }
                    }
                    return true;
                });
                RequestRebuild(root, rig);
            });
        row->AddChild(std::move(btn));
    }
    {
        auto btn = std::make_unique<Button>();
        btn->AddClass("humanoid-rig-retargetpose-force-identity");
        btn->SetText("Force bind = retarget pose");
        btn->RegisterEventHandler(kEventButtonClick, [rig, root](UIEvent&)
            {
                if (!rig)
                    return;
                EditRig(*rig, "Set Retarget Pose to Bind Pose", [](Animation::HumanoidRig& edited)
                {
                    Animation::ForceRetargetPoseToIdentity(edited);
                    return true;
                });
                RequestRebuild(root, rig);
            });
        row->AddChild(std::move(btn));
    }

    root->AddChild(std::move(row));
    BuildBakeFromClipFrameRow(root, rig);
}

void BuildBodyProportionsSection(UIElement* root, Animation::HumanoidRig* rig)
{
    AddTextBlock(root, "Body proportions:", "inspector-section-subheader");
    auto host = std::make_unique<UIElement>();
    host->AddClass("humanoid-rig-proportions");

    auto addFloat = [&](const char* label, float Animation::BodyProportions::*value, const char* cls)
    {
        auto row = std::make_unique<UIElement>();
        row->AddClass("humanoid-rig-proportions-row");
        auto lbl = std::make_unique<Label>();
        lbl->SetText(label);
        row->AddChild(std::move(lbl));

        auto field = std::make_unique<FloatField>();
        field->AddClass(cls);
        field->SetValue(rig->ProportionsMutable().*value);
        field->SetOnValueChanged(
            [rig, value, label](const float& v)
            {
                if (!rig || rig->ProportionsMutable().*value == v)
                    return;
                EditRig(*rig, label, [value, v](Animation::HumanoidRig& edited)
                {
                    edited.ProportionsMutable().*value = v;
                    return true;
                });
            });
        row->AddChild(std::move(field));
        host->AddChild(std::move(row));
    };

    addFloat("HipHeight", &Animation::BodyProportions::HipHeight,
             "humanoid-rig-prop-hip");
    addFloat("ShoulderWidth", &Animation::BodyProportions::ShoulderWidth,
             "humanoid-rig-prop-shoulder");
    addFloat("LegLength", &Animation::BodyProportions::LegLength,
             "humanoid-rig-prop-leg");
    addFloat("ArmLength", &Animation::BodyProportions::ArmLength,
             "humanoid-rig-prop-arm");

    root->AddChild(std::move(host));
}

void BuildAttachmentsSection(UIElement* root, Animation::HumanoidRig* rig)
{
    AddTextBlock(root, "Attachments:", "inspector-section-subheader");

    auto host = std::make_unique<UIElement>();
    host->AddClass("humanoid-rig-attachments");

    if (rig->Attachments().empty())
    {
        AddTextBlock(host.get(), "(none)", "inspector-text");
    }
    else
    {
        const auto& attachments = rig->Attachments();
        for (size_t i = 0; i < attachments.size(); ++i)
        {
            const auto& a = attachments[i];
            auto row = std::make_unique<UIElement>();
            row->AddClass("humanoid-rig-attachment-row");

            auto pill = std::make_unique<UIElement>();
            pill->AddClass("humanoid-rig-attachment-pill");
            pill->Style().Set(Style::BackgroundColor, kAttachmentRowAccent);
            row->AddChild(std::move(pill));

            // Editable name field.
            auto nameField = std::make_unique<TextField>();
            nameField->AddClass("humanoid-rig-attachment-name");
            nameField->SetValue(a.Name);
            nameField->SetOnValueChanged(
                [rig, i](const std::string& newName)
                {
                    if (!rig)
                        return;
                    if (i >= rig->Attachments().size())
                        return;
                    if (rig->Attachments()[i].Name == newName)
                        return;
                    EditRig(*rig, "Attachment Name", [i, &newName](Animation::HumanoidRig& edited)
                    {
                        edited.AttachmentsMutable()[i].Name = newName;
                        return true;
                    });
                });
            row->AddChild(std::move(nameField));

            // Parent bone dropdown.
            auto dd = std::make_unique<Dropdown>();
            dd->AddClass("humanoid-rig-attachment-parent");
            std::vector<std::string> labels;
            labels.reserve(static_cast<size_t>(Animation::HumanBone::Count));
            for (uint32_t b = 0; b < static_cast<uint32_t>(Animation::HumanBone::Count); ++b)
            {
                labels.emplace_back(Animation::HumanBoneToString(static_cast<Animation::HumanBone>(b)));
            }
            int selectedIndex = static_cast<int>(a.ParentBone);
            dd->SetOptionsFromLabels(labels, selectedIndex);
            dd->SetOnValueChanged(
                [rig, i](const std::string& selectedLabel)
                {
                    if (!rig)
                        return;
                    if (i >= rig->Attachments().size())
                        return;
                    const Animation::HumanBone parsed = Animation::HumanBoneFromString(selectedLabel);
                    if (rig->Attachments()[i].ParentBone == parsed)
                        return;
                    EditRig(*rig, "Attachment Parent", [i, parsed](Animation::HumanoidRig& edited)
                    {
                        edited.AttachmentsMutable()[i].ParentBone = parsed;
                        return true;
                    });
                });
            row->AddChild(std::move(dd));

            // Mode dropdown.
            auto modeDd = std::make_unique<Dropdown>();
            modeDd->AddClass("humanoid-rig-attachment-mode");
            std::vector<std::string> modeLabels = {"CopyLocal", "Procedural", "Static"};
            int modeIndex = static_cast<int>(a.Mode);
            modeDd->SetOptionsFromLabels(modeLabels, modeIndex);
            modeDd->SetOnValueChanged(
                [rig, i](const std::string& selectedLabel)
                {
                    if (!rig)
                        return;
                    if (i >= rig->Attachments().size())
                        return;
                    const auto parsed = Animation::AttachmentPassthroughModeFromString(selectedLabel);
                    if (rig->Attachments()[i].Mode == parsed)
                        return;
                    EditRig(*rig, "Attachment Mode", [i, parsed](Animation::HumanoidRig& edited)
                    {
                        edited.AttachmentsMutable()[i].Mode = parsed;
                        return true;
                    });
                });
            row->AddChild(std::move(modeDd));

            // Remove button.
            auto removeBtn = std::make_unique<Button>();
            removeBtn->AddClass("humanoid-rig-attachment-remove");
            removeBtn->SetText("Remove");
            removeBtn->RegisterEventHandler(kEventButtonClick, [rig, i, root](UIEvent&)
                {
                    if (!rig)
                        return;
                    EditRig(*rig, "Remove Attachment", [i](Animation::HumanoidRig& edited)
                    {
                        auto& mut = edited.AttachmentsMutable();
                        if (i >= mut.size())
                            return false;
                        mut.erase(mut.begin() + static_cast<std::ptrdiff_t>(i));
                        return true;
                    });
                    RequestRebuild(root, rig);
                });
            row->AddChild(std::move(removeBtn));

            host->AddChild(std::move(row));
        }
    }

    auto addBtn = std::make_unique<Button>();
    addBtn->AddClass("humanoid-rig-attachment-add");
    addBtn->SetText("Add Attachment");
    addBtn->RegisterEventHandler(kEventButtonClick, [rig, root](UIEvent&)
        {
            if (!rig)
                return;
            EditRig(*rig, "Add Attachment", [](Animation::HumanoidRig& edited)
            {
                Animation::AttachmentBone fresh;
                fresh.Name = "NewAttachment";
                fresh.ParentBone = Animation::HumanBone::Chest;
                fresh.Mode = Animation::AttachmentPassthroughMode::CopyLocal;
                edited.AttachmentsMutable().push_back(fresh);
                return true;
            });
            RequestRebuild(root, rig);
        });
    host->AddChild(std::move(addBtn));

    root->AddChild(std::move(host));
}

void BuildChainsSection(UIElement* root, Animation::HumanoidRig* rig)
{
    AddTextBlock(root, "Chains:", "inspector-section-subheader");
    auto host = std::make_unique<UIElement>();
    host->AddClass("humanoid-rig-chains");
    if (rig->Chains().empty())
    {
        AddTextBlock(host.get(), "(none)", "inspector-text");
    }
    for (const auto& c : rig->Chains())
    {
        std::ostringstream oss;
        oss << Animation::ChainKindToString(c.Kind)
            << "  " << Animation::HumanBoneToString(c.Start)
            << " -> " << Animation::HumanBoneToString(c.End)
            << "  (" << c.IncludeBones.size() << " bones)";
        AddTextBlock(host.get(), oss.str(), "inspector-text");
    }
    root->AddChild(std::move(host));
}

void BuildHumanoidRigInspector(UIElement* root, Animation::HumanoidRig* rig)
{
    if (!root || !rig)
        return;

    root->AddClass("humanoid-rig-inspector");
    InspectorUI::AddAssetPathRow(root, rig->GetPath());
    AddTextBlock(root, "Type: HumanoidRig", "inspector-asset-type-line");

    {
        std::ostringstream oss;
        oss << "Profile GUID: " << FormatGuid(rig->ProfileRef());
        AddTextBlock(root, oss.str());
    }
    {
        std::ostringstream oss;
        oss << "Schema version: " << rig->Version();
        AddTextBlock(root, oss.str());
    }
    {
        std::ostringstream oss;
        oss << "Bone count: " << rig->BoneMap().size();
        AddTextBlock(root, oss.str(), "inspector-section-subheader");
    }

    BuildBodyDiagramSection(root, rig);
    BuildRetargetPoseButtonsSection(root, rig);
    BuildBodyProportionsSection(root, rig);
    BuildChainsSection(root, rig);
    BuildAttachmentsSection(root, rig);
}

} // namespace

void RegisterHumanoidRigInspector()
{
    InspectorRegistry::Get().RegisterAssetInspector(
        AssetType::HumanoidRig,
        [](const InspectorContext& ctx)
        {
            if (!ctx.Parent || !ctx.Object)
                return;

            auto* asset = static_cast<Asset*>(ctx.Object);
            auto* rig = dynamic_cast<Animation::HumanoidRig*>(asset);
            if (!rig)
                return;

            if (rig != s_ShownRig)
                s_ClipFrameBake = {};
            s_UndoService = ctx.Undo;
            s_ShownRoot = UIElement::MakeWeakRef(ctx.Parent);
            s_ShownRig = rig;
            BuildHumanoidRigInspector(ctx.Parent, rig);
        });
}

} // namespace GameEngine

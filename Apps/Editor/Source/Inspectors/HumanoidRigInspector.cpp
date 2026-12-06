#include "Inspectors/HumanoidRigInspector.h"

#include "InspectorRegistry.h"
#include "Inspectors/InspectorUIHelpers.h"

#include "Animation/HumanBone.h"
#include "Animation/Humanoid/HumanoidNameMatcher.h"
#include "Animation/Humanoid/HumanoidRig.h"
#include "Animation/Humanoid/HumanoidRigEdit.h"
#include "AssetCore/Asset.h"
#include "FileSystem/SharedFileRead.h"

#include "UI/Controls/Button.h"
#include "UI/Controls/Dropdown.h"
#include "UI/Controls/FloatField.h"
#include "UI/Controls/IntField.h"
#include "UI/Controls/Label.h"
#include "UI/Controls/TextField.h"
#include "UI/StyleProperties.h"
#include "UI/UIElement.h"
#include "UndoRedo/UndoRedoService.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <fstream>
#include <functional>
#include <limits>
#include <memory>
#include <span>
#include <sstream>
#include <string>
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

void RequestRebuild(UIElement* root, Animation::HumanoidRig* rig);

// The rig file's bytes: the state that an undo of an inspector edit restores.
bool CaptureRigFile(Animation::HumanoidRig* const& rig, Editor::UndoRedoService::SnapshotTarget::Snapshot& outSnapshot)
{
    String text;
    if (!rig || !ReadFileTextShared(rig->GetPath(), text))
        return false;
    outSnapshot.assign(text.begin(), text.end());
    return true;
}

// Writes the bytes to the rig file and loads the rig from them.
bool ApplyRigFile(Animation::HumanoidRig* const& rig, const Editor::UndoRedoService::SnapshotTarget::Snapshot& snapshot)
{
    if (!rig)
        return false;
    {
        std::ofstream out(rig->GetPath(), std::ios::binary | std::ios::trunc);
        if (!out.is_open())
            return false;
        out.write(reinterpret_cast<const char*>(snapshot.data()), static_cast<std::streamsize>(snapshot.size()));
    }
    return rig->LoadFromData(std::span<const uint8>(snapshot.data(), snapshot.size()));
}

// After an undo or a redo, rebuilds the inspector so that its fields show the loaded rig.
void NotifyRigFile(Animation::HumanoidRig* const& rig, Editor::UndoRedoService::SnapshotTarget::ChangeKind kind)
{
    if (kind == Editor::EditChangeKind::UndoRedo && rig && rig == s_ShownRig)
        RequestRebuild(s_ShownRoot.Get(), rig);
}

// Saves the rig to its file as one undo step named `label`. The step's start is the
// file before the save, so a caller changes the rig in memory first, then calls this.
void SaveRig(Animation::HumanoidRig& rig, const std::string& label)
{
    if (s_UndoService)
    {
        Editor::UndoRedoService::InteractiveEdit edit = s_UndoService->BeginInteractiveEdit(
            "Humanoid Rig " + label, Editor::UndoRedoService::SnapshotTarget(&rig, &CaptureRigFile, &ApplyRigFile, &NotifyRigFile));
        if (edit)
        {
            rig.SaveToPath(rig.GetPath());
            edit.Commit();
            return;
        }
    }
    rig.SaveToPath(rig.GetPath());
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
            auto& m = GetOrAddMappingFor(*rig, canonical);
            if (m.SourceBoneName == newValue)
                return;
            m.SourceBoneName = newValue;
            // A typed name addresses the first bone of that name; the
            // RetargetSession resolver repopulates the cached index on next bind.
            m.SourceBoneOccurrence = 0;
            m.CachedSourceIndex = ~0u;
            SaveRig(*rig, "Source Bone");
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
                if (Animation::SetSourceBoneOccurrence(*rig, canonical, static_cast<uint32_t>(std::max(value, 0))))
                    SaveRig(*rig, "Bone #");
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
            for (auto& m : rig->BoneMapMutable())
            {
                if (m.Canonical == canonical)
                {
                    m.SourceBoneName.clear();
                    m.CachedSourceIndex = ~0u;
                    break;
                }
            }
            SaveRig(*rig, "Clear Source Bone");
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
                auto& bm = rig->BoneMapMutable();
                for (auto& m : bm)
                {
                    if (m.SourceBoneName.empty())
                    {
                        m.RetargetPoseRotation = Mathematics::Quaternion::Identity();
                        m.HandTurnSource = Animation::HandTurn::AsWritten;
                    }
                }
                SaveRig(*rig, "Capture Retarget Pose");
                RequestRebuild(root, rig);
            });
        row->AddChild(std::move(btn));
    }
    {
        auto btn = std::make_unique<Button>();
        btn->AddClass("humanoid-rig-retargetpose-bake");
        btn->SetText("Bake from clip frame...");
        btn->RegisterEventHandler(kEventButtonClick, [rig](UIEvent&)
            {
                if (!rig)
                    return;
                // Phase 7c hook point: the actual clip + frame picker modal
                // ships alongside the embedded preview viewport. The
                // BakeRetargetPoseFromClipFrame helper is in place and
                // tested; this inspector entry just opens the modal. For
                // now, the click is a no-op so the button is visible
                // (and tested via the helper directly, not the click path).
                SaveRig(*rig, "Bake Retarget Pose");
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
                Animation::ForceRetargetPoseToIdentity(*rig);
                SaveRig(*rig, "Set Retarget Pose to Bind Pose");
                RequestRebuild(root, rig);
            });
        row->AddChild(std::move(btn));
    }

    root->AddChild(std::move(row));
}

void BuildBodyProportionsSection(UIElement* root, Animation::HumanoidRig* rig)
{
    AddTextBlock(root, "Body proportions:", "inspector-section-subheader");
    auto host = std::make_unique<UIElement>();
    host->AddClass("humanoid-rig-proportions");

    auto addFloat = [&](const char* label, float* outRef, const char* cls)
    {
        auto row = std::make_unique<UIElement>();
        row->AddClass("humanoid-rig-proportions-row");
        auto lbl = std::make_unique<Label>();
        lbl->SetText(label);
        row->AddChild(std::move(lbl));

        auto field = std::make_unique<FloatField>();
        field->AddClass(cls);
        field->SetValue(*outRef);
        field->SetOnValueChanged(
            [rig, outRef, label](const float& v)
            {
                if (!rig)
                    return;
                if (*outRef == v)
                    return;
                *outRef = v;
                SaveRig(*rig, label);
            });
        row->AddChild(std::move(field));
        host->AddChild(std::move(row));
    };

    addFloat("HipHeight", &rig->ProportionsMutable().HipHeight,
             "humanoid-rig-prop-hip");
    addFloat("ShoulderWidth", &rig->ProportionsMutable().ShoulderWidth,
             "humanoid-rig-prop-shoulder");
    addFloat("LegLength", &rig->ProportionsMutable().LegLength,
             "humanoid-rig-prop-leg");
    addFloat("ArmLength", &rig->ProportionsMutable().ArmLength,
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
                    auto& mut = rig->AttachmentsMutable();
                    if (mut[i].Name == newName)
                        return;
                    mut[i].Name = newName;
                    SaveRig(*rig, "Attachment Name");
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
                    auto& mut = rig->AttachmentsMutable();
                    Animation::HumanBone parsed = Animation::HumanBoneFromString(selectedLabel);
                    if (mut[i].ParentBone == parsed)
                        return;
                    mut[i].ParentBone = parsed;
                    SaveRig(*rig, "Attachment Parent");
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
                    auto& mut = rig->AttachmentsMutable();
                    auto parsed = Animation::AttachmentPassthroughModeFromString(selectedLabel);
                    if (mut[i].Mode == parsed)
                        return;
                    mut[i].Mode = parsed;
                    SaveRig(*rig, "Attachment Mode");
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
                    auto& mut = rig->AttachmentsMutable();
                    if (i < mut.size())
                        mut.erase(mut.begin() + static_cast<std::ptrdiff_t>(i));
                    SaveRig(*rig, "Remove Attachment");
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
            Animation::AttachmentBone fresh;
            fresh.Name = "NewAttachment";
            fresh.ParentBone = Animation::HumanBone::Chest;
            fresh.Mode = Animation::AttachmentPassthroughMode::CopyLocal;
            rig->AttachmentsMutable().push_back(fresh);
            SaveRig(*rig, "Add Attachment");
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
    AddTextBlock(root, rig->GetPath().string(), "inspector-asset-path");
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

            s_UndoService = ctx.Undo;
            s_ShownRoot = UIElement::MakeWeakRef(ctx.Parent);
            s_ShownRig = rig;
            BuildHumanoidRigInspector(ctx.Parent, rig);
        });
}

} // namespace GameEngine

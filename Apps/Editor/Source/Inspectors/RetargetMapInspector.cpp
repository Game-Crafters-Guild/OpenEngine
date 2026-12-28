#include "Inspectors/RetargetMapInspector.h"

#include "InspectorRegistry.h"
#include "Inspectors/InspectorUIHelpers.h"

#include "Animation/Humanoid/HumanoidRig.h"
#include "Animation/OpStackNode.h"
#include "Animation/RetargetMap.h"
#include "AssetCore/Asset.h"
#include "Assets/AssetManager.h"
#include "Assets/AssetPathKey.h"
#include "Assets/AssetRegistry.h"
#include "Assets/FollowedAsset.h"
#include "Assets/SourceAssetSaveFailure.h"
#include "Core/Engine.h"

#include "UI/Controls/Button.h"
#include "UI/Controls/Dropdown.h"
#include "UI/Controls/FloatField.h"
#include "UI/Controls/Label.h"
#include "UI/Controls/TextArea.h"
#include "UI/Controls/Toggle.h"
#include "UI/UIElement.h"
#include "UndoRedo/History/HistoryFileStep.h"
#include "UndoRedo/History/HistoryReplayScope.h"
#include "UndoRedo/UndoRedoService.h"

#include <algorithm>
#include <array>
#include <cstring>
#include <filesystem>
#include <format>
#include <functional>
#include <memory>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <type_traits>
#include <vector>

namespace GameEngine
{

using InspectorUI::AddTextBlock;

namespace
{

std::string FormatGuid(const ::GameEngine::GUID& g)
{
    return g.IsNull() ? std::string("not set") : g.ToString();
}

// Null before the engine has an asset manager.
AssetRegistry* Registry()
{
    AssetManager* assets = EngineCore::GetInstance().TryGetAssetManager();
    return assets ? &assets->GetRegistry() : nullptr;
}

bool IsInProject(const ::GameEngine::GUID& model)
{
    AssetMetadata record;
    const AssetRegistry* registry = Registry();
    return registry && registry->TryGetAssetMetadata(model, record);
}

void ClearChildren(UIElement* root)
{
    if (!root)
        return;
    root->RemoveAllChildren();
}

void BuildRetargetMapInspector(UIElement* root, Animation::RetargetMap* map);

void RequestRebuild(UIElement* root, Animation::RetargetMap* map)
{
    if (!root || !map)
        return;
    auto action = [root, map]()
    {
        ClearChildren(root);
        BuildRetargetMapInspector(root, map);
    };
    root->PostAction(std::move(action));
}

// Changes the map with `change` and saves it to its file. False when the edit is not on disk: the user is told
// (TellSourceAssetSave), the map holds what its file holds, and the inspector under `root` shows it. The question comes
// before the change, because a file that does not read now cannot give the values of before back.
bool EditMap(Animation::RetargetMap& map, UIElement* root, const std::function<void(Animation::RetargetMap&)>& change)
{
    constexpr std::string_view kKind = "Retarget Map";
    if (Editor::MayEditSourceAsset(kKind, map))
    {
        change(map);
        if (Editor::TellSourceAssetSave(kKind, map.GetPath(), map.Save(), Editor::SourceAssetSave::Edit))
            return true;
    }
    (void)map.Reload();
    RequestRebuild(root, &map);
    return false;
}

void BuildChainEditorSection(UIElement* root, Animation::RetargetMap* map)
{
    AddTextBlock(root, "Chain settings:", "inspector-section-subheader");
    auto host = std::make_unique<UIElement>();
    host->AddClass("retarget-map-chains");

    if (map->ChainMap().empty())
    {
        AddTextBlock(host.get(), "(none)", "inspector-text");
    }

    auto& chains = map->ChainMapMutable();
    for (size_t i = 0; i < chains.size(); ++i)
    {
        auto& cp = chains[i];
        auto row = std::make_unique<UIElement>();
        row->AddClass("retarget-map-chain-row");

        auto kindLabel = std::make_unique<Label>();
        kindLabel->AddClass("retarget-map-chain-kind");
        kindLabel->SetText(Animation::ChainKindToString(cp.Kind));
        row->AddChild(std::move(kindLabel));

        // FK rotation mode dropdown.
        auto rotMode = std::make_unique<Dropdown>();
        rotMode->AddClass("retarget-map-chain-fk-rot-mode");
        std::vector<std::string> modeLabels = {"OneToOne", "Transport", "SlerpAlongArc"};
        int rotIdx = static_cast<int>(cp.FK.RotationMode);
        rotMode->SetOptionsFromLabels(modeLabels, rotIdx);
        rotMode->SetOnValueChanged(
            [map, root, i](const std::string& sel)
            {
                if (!map || i >= map->ChainMap().size())
                    return;
                const auto parsed = Animation::FKRotationModeFromString(sel);
                if (map->ChainMap()[i].FK.RotationMode == parsed)
                    return;
                EditMap(*map, root, [i, parsed](Animation::RetargetMap& edited)
                        { edited.ChainMapMutable()[i].FK.RotationMode = parsed; });
            });
        row->AddChild(std::move(rotMode));

        // FK rotation alpha (0..1 float).
        auto rotAlpha = std::make_unique<FloatField>();
        rotAlpha->AddClass("retarget-map-chain-fk-rot-alpha");
        rotAlpha->SetValue(cp.FK.RotationAlpha);
        rotAlpha->SetOnValueChanged(
            [map, root, i](const float& v)
            {
                if (!map || i >= map->ChainMap().size())
                    return;
                const float clamped = std::max(0.0f, std::min(1.0f, v));
                if (map->ChainMap()[i].FK.RotationAlpha == clamped)
                    return;
                EditMap(*map, root, [i, clamped](Animation::RetargetMap& edited)
                        { edited.ChainMapMutable()[i].FK.RotationAlpha = clamped; });
            });
        row->AddChild(std::move(rotAlpha));

        // FK translation mode dropdown.
        auto trMode = std::make_unique<Dropdown>();
        trMode->AddClass("retarget-map-chain-fk-tr-mode");
        std::vector<std::string> trLabels = {"None", "PerBoneScale", "UniformChainScale"};
        int trIdx = static_cast<int>(cp.FK.TranslationMode);
        trMode->SetOptionsFromLabels(trLabels, trIdx);
        trMode->SetOnValueChanged(
            [map, root, i](const std::string& sel)
            {
                if (!map || i >= map->ChainMap().size())
                    return;
                const auto parsed = Animation::FKTranslationModeFromString(sel);
                if (map->ChainMap()[i].FK.TranslationMode == parsed)
                    return;
                EditMap(*map, root, [i, parsed](Animation::RetargetMap& edited)
                        { edited.ChainMapMutable()[i].FK.TranslationMode = parsed; });
            });
        row->AddChild(std::move(trMode));

        // IK enabled toggle.
        auto ikToggle = std::make_unique<Toggle>();
        ikToggle->AddClass("retarget-map-chain-ik-enabled");
        ikToggle->SetValue(cp.IK.Enabled);
        ikToggle->SetOnValueChanged(
            [map, root, i](const bool& v)
            {
                if (!map || i >= map->ChainMap().size())
                    return;
                if (map->ChainMap()[i].IK.Enabled == v)
                    return;
                EditMap(*map, root, [i, v](Animation::RetargetMap& edited)
                        { edited.ChainMapMutable()[i].IK.Enabled = v; });
            });
        row->AddChild(std::move(ikToggle));

        // IK blend-to-source.
        auto ikBlend = std::make_unique<FloatField>();
        ikBlend->AddClass("retarget-map-chain-ik-blend");
        ikBlend->SetValue(cp.IK.BlendToSource);
        ikBlend->SetOnValueChanged(
            [map, root, i](const float& v)
            {
                if (!map || i >= map->ChainMap().size())
                    return;
                const float clamped = std::max(0.0f, std::min(1.0f, v));
                if (map->ChainMap()[i].IK.BlendToSource == clamped)
                    return;
                EditMap(*map, root, [i, clamped](Animation::RetargetMap& edited)
                        { edited.ChainMapMutable()[i].IK.BlendToSource = clamped; });
            });
        row->AddChild(std::move(ikBlend));

        host->AddChild(std::move(row));
    }

    root->AddChild(std::move(host));
}

void BuildOpStackEditorSection(UIElement* root, Animation::RetargetMap* map)
{
    AddTextBlock(root, "Op stack:", "inspector-section-subheader");

    auto host = std::make_unique<UIElement>();
    host->AddClass("retarget-map-ops");

    // Find a known op that comes before the known op above it in the canonical order.
    bool outOfOrder = false;
    int lastOrder = Animation::OpStackNode::kUnknownOpOrder;
    for (const auto& op : map->OpStack())
    {
        const int o = Animation::OpStackNode::CanonicalOrderForName(op.OpName);
        if (o == Animation::OpStackNode::kUnknownOpOrder)
            continue;
        if (lastOrder != Animation::OpStackNode::kUnknownOpOrder && o < lastOrder)
        {
            outOfOrder = true;
            break;
        }
        lastOrder = o;
    }
    if (outOfOrder)
        InspectorUI::AddNotice(host.get(),
                               "The ops are not in the expected order: AttachmentPassthrough, LookAt, "
                               "BodyIntersect, FootLock. To put them in this order, use Up and Down.",
                               EditorUI::InspectorNotice::Kind::Warning);

    if (map->OpStack().empty())
    {
        AddTextBlock(host.get(), "(empty)", "inspector-text");
    }

    auto& ops = map->OpStackMutable();
    for (size_t i = 0; i < ops.size(); ++i)
    {
        auto row = std::make_unique<UIElement>();
        row->AddClass("retarget-map-op-row");

        auto idxLabel = std::make_unique<Label>();
        idxLabel->AddClass("retarget-map-op-index");
        std::ostringstream oss;
        oss << "[" << i << "] " << ops[i].OpName;
        idxLabel->SetText(oss.str());
        row->AddChild(std::move(idxLabel));

        // Move up button.
        if (i > 0)
        {
            auto upBtn = std::make_unique<Button>();
            upBtn->AddClass("retarget-map-op-move-up");
            upBtn->SetText("Up");
            upBtn->RegisterEventHandler(kEventButtonClick, [map, i, root](UIEvent&)
                {
                    if (!map)
                        return;
                    if (i == 0 || i >= map->OpStack().size())
                        return;
                    EditMap(*map, root, [i](Animation::RetargetMap& edited)
                            { std::swap(edited.OpStackMutable()[i - 1], edited.OpStackMutable()[i]); });
                    RequestRebuild(root, map);
                });
            row->AddChild(std::move(upBtn));
        }
        // Move down button.
        if (i + 1 < ops.size())
        {
            auto dnBtn = std::make_unique<Button>();
            dnBtn->AddClass("retarget-map-op-move-down");
            dnBtn->SetText("Down");
            dnBtn->RegisterEventHandler(kEventButtonClick, [map, i, root](UIEvent&)
                {
                    if (!map)
                        return;
                    if (i + 1 >= map->OpStack().size())
                        return;
                    EditMap(*map, root, [i](Animation::RetargetMap& edited)
                            { std::swap(edited.OpStackMutable()[i], edited.OpStackMutable()[i + 1]); });
                    RequestRebuild(root, map);
                });
            row->AddChild(std::move(dnBtn));
        }

        // Remove button.
        auto removeBtn = std::make_unique<Button>();
        removeBtn->AddClass("retarget-map-op-remove");
        removeBtn->SetText("Remove");
        removeBtn->RegisterEventHandler(kEventButtonClick, [map, i, root](UIEvent&)
            {
                if (!map || i >= map->OpStack().size())
                    return;
                EditMap(*map, root, [i](Animation::RetargetMap& edited)
                {
                    auto& mut = edited.OpStackMutable();
                    mut.erase(mut.begin() + static_cast<std::ptrdiff_t>(i));
                });
                RequestRebuild(root, map);
            });
        row->AddChild(std::move(removeBtn));

        UIElement* rowElement = row.get();
        host->AddChild(std::move(row));

        // The op's params as editable JSON text. An op with no params (no "params" key in the file) shows no text.
        if (ops[i].Params.is_null())
            continue;
        auto paramsArea = std::make_unique<TextArea>();
        paramsArea->AddClass("retarget-map-op-params");
        paramsArea->SetReadOnly(false);
        paramsArea->SetValue(ops[i].Params.dump(2));
        paramsArea->SetOnValueChanged(
            [map, root, i](const std::string& v)
            {
                if (!map || i >= map->OpStack().size())
                    return;
                try
                {
                    nlohmann::json parsed = nlohmann::json::parse(v);
                    if (map->OpStack()[i].Params == parsed)
                        return;
                    EditMap(*map, root, [i, &parsed](Animation::RetargetMap& edited)
                            { edited.OpStackMutable()[i].Params = std::move(parsed); });
                }
                catch (...)
                {
                    // Malformed JSON; silently ignore until the user fixes
                    // it. The TextArea retains the buffer so the user can
                    // edit further.
                }
            });
        rowElement->AddChild(std::move(paramsArea));
    }

    // Add Op dropdown (canonical order list).
    auto addRow = std::make_unique<UIElement>();
    addRow->AddClass("retarget-map-op-add-row");

    Animation::EnsureOpStackRegistrations();
    auto addLabel = std::make_unique<Label>();
    addLabel->SetText("Add op:");
    addRow->AddChild(std::move(addLabel));

    auto dd = std::make_unique<Dropdown>();
    dd->AddClass("retarget-map-op-add-dd");
    std::vector<std::string> labels = Animation::CanonicalOpOrder();
    if (labels.empty())
        labels.push_back("AttachmentPassthroughOp");
    dd->SetOptionsFromLabels(labels, 0);
    addRow->AddChild(std::move(dd));

    auto addBtn = std::make_unique<Button>();
    addBtn->AddClass("retarget-map-op-add-btn");
    addBtn->SetText("Add");
    Dropdown* ddRaw = nullptr;
    {
        // Recover the raw dropdown pointer by walking the just-added
        // children — addRow added it in slot index 1.
        const auto& kids = addRow->GetChildren();
        if (kids.size() > 1)
            ddRaw = dynamic_cast<Dropdown*>(kids[1].get());
    }
    addBtn->RegisterEventHandler(kEventButtonClick, [map, root, ddRaw](UIEvent&)
        {
            if (!map || !ddRaw)
                return;
            const std::string opName = ddRaw->GetSelectedValue();
            if (opName.empty())
                return;
            EditMap(*map, root, [&opName](Animation::RetargetMap& edited)
            {
                Animation::OpStackEntry entry;
                entry.OpName = opName;
                entry.Params = nlohmann::json::object();
                edited.OpStackMutable().push_back(std::move(entry));
            });
            RequestRebuild(root, map);
        });
    addRow->AddChild(std::move(addBtn));

    host->AddChild(std::move(addRow));

    root->AddChild(std::move(host));
}

using ModelSnapshot = Editor::UndoRedoService::SnapshotTarget::Snapshot;
// The source and the target model of a map: all that an undo step of a model field restores.
using ModelPair = std::array<::GameEngine::GUID, 2>;
static_assert(std::is_trivially_copyable_v<ModelPair>);

Editor::UndoRedoService* s_Undo = nullptr;
// The inspector root and the map it shows. An undo step rebuilds the root only while it shows the step's map.
UIElement::WeakRef<> s_ShownRoot;
::GameEngine::GUID s_ShownMap;

// The map that is loaded from the file of the step now, or a new one with what the file has. Null when the file is gone
// or does not load.
std::shared_ptr<Animation::RetargetMap> MapOf(const Editor::FollowedAsset& edited)
{
    if (auto loaded = std::dynamic_pointer_cast<Animation::RetargetMap>(edited.Loaded()))
        return loaded;
    auto stored = std::make_shared<Animation::RetargetMap>(::GameEngine::GUID::Generate(), edited.File().Get());
    return stored->Load() ? stored : nullptr;
}

ModelSnapshot ModelsOf(const Animation::RetargetMap& map)
{
    const ModelPair models{map.SourceModelRef(), map.TargetModelRef()};
    ModelSnapshot bytes(sizeof(models));
    std::memcpy(bytes.data(), models.data(), sizeof(models));
    return bytes;
}

bool CaptureModels(const Editor::FollowedAsset& edited, ModelSnapshot& out)
{
    const auto map = MapOf(edited);
    if (map)
        out = ModelsOf(*map);
    return map != nullptr;
}

std::string_view BytesOf(const ModelSnapshot& models)
{
    return {reinterpret_cast<const char*>(models.data()), models.size()};
}

// Undo and redo set only the two models, in the map that the file has now, so another change of the map stays. Models
// that changed since the step, and a file that is gone, stop them (HistoryReplayScope::Ask). The cancel of an edit does
// nothing: the edit saved nothing, and EditMap read the file again.
Editor::ReplayResult ReplaceModels(const Editor::FollowedAsset& edited, const void* step, ModelSnapshot& left,
                                   const ModelSnapshot& entered, std::string& skipReason)
{
    ModelPair models;
    if (!step || entered.size() != sizeof(models) || Editor::IsFileOutOfReach(edited.File(), skipReason))
        return Editor::ReplayResult::PassedOver;
    const std::filesystem::path file = edited.File().Get();
    const std::string name = OnDiskFileName(file);
    const bool isGone = ReadAssetFileContent(file) == kMissingAssetFile;
    const auto map = MapOf(edited);
    if (!map && isGone)
    {
        skipReason = std::format("in {}: the file is gone, and the step has only the two models of it", name);
        return Editor::ReplayResult::PassedOver;
    }
    if (!map)
    {
        Editor::HistoryReplayScope::ExplainRefusal(
            std::format("'{}' does not load now. Repair the file, then try again.", name));
        return Editor::ReplayResult::Refused;
    }
    ModelSnapshot now = ModelsOf(*map);
    const Editor::TextReplayAnswer answer =
        Editor::HistoryReplayScope::Ask({.Step = step,
                                         .File = file,
                                         .Current = isGone ? std::nullopt : std::optional(BytesOf(now)),
                                         .Expected = BytesOf(left),
                                         .Shown = BytesOf(entered)});
    if (answer != Editor::TextReplayAnswer::Write)
        return answer == Editor::TextReplayAnswer::Nothing ? Editor::ReplayResult::Written
                                                           : Editor::ReplayResult::Refused;
    std::memcpy(models.data(), entered.data(), sizeof(models));
    const ModelPair held{map->SourceModelRef(), map->TargetModelRef()};
    map->SetSourceModelRef(models[0]);
    map->SetTargetModelRef(models[1]);
    if (!Editor::TellStepSave(edited.File(), map->Save()))
    {
        map->SetSourceModelRef(held[0]);
        map->SetTargetModelRef(held[1]);
        return Editor::ReplayResult::Refused;
    }
    left = std::move(now);
    return Editor::ReplayResult::Written;
}

void ShowReplayedModels(const Editor::FollowedAsset& edited, Editor::EditChangeKind kind)
{
    const auto map = std::dynamic_pointer_cast<Animation::RetargetMap>(edited.Loaded());
    if (map && kind == Editor::EditChangeKind::UndoRedo && map->GetGUID() == s_ShownMap)
        RequestRebuild(s_ShownRoot.Get(), map.get());
}

// A field that sets one of the two models of the map and saves the map as one undo step.
void AddModelField(UIElement* root, Animation::RetargetMap* map, const char* label, const ::GameEngine::GUID& model,
                   void (Animation::RetargetMap::*setModel)(const ::GameEngine::GUID&), const char* tooltip)
{
    InspectorUI::AddAssetFieldRow(
        root, label, model, {AssetType::Model}, Registry(),
        [root, map, label, setModel](const ::GameEngine::GUID& picked)
        {
            Editor::UndoRedoService::InteractiveEdit edit;
            if (s_Undo)
                edit = s_Undo->BeginInteractiveEdit(
                    std::string("Retarget Map ") + label,
                    Editor::UndoRedoService::SnapshotTarget(
                        Editor::FollowedAsset(*map, EngineCore::GetInstance().TryGetAssetManager()), &CaptureModels,
                        &ReplaceModels, &ShowReplayedModels));
            (void)edit.CommitSave([root, map, setModel, &picked]
            {
                return EditMap(*map, root, [setModel, &picked](Animation::RetargetMap& edited)
                               { (edited.*setModel)(picked); });
            });
            RequestRebuild(root, map);
        },
        nullptr, tooltip);
}

void BuildRetargetMapInspector(UIElement* root, Animation::RetargetMap* map)
{
    if (!root || !map)
        return;

    root->AddClass("retarget-map-inspector");
    InspectorUI::AddAssetPathRow(root, map->GetPath());
    AddTextBlock(root, "Type: RetargetMap", "inspector-asset-type-line");

    if (map->IsBroken())
        InspectorUI::AddNotice(root, "A source or target model is not set, so no character uses this map.",
                               EditorUI::InspectorNotice::Kind::Error);
    else if (map->SourceModelRef() == map->TargetModelRef())
        InspectorUI::AddNotice(root, "The source and the target are one model, so no character uses this map.",
                               EditorUI::InspectorNotice::Kind::Error);
    for (const auto& [role, model] : {std::pair{"source", map->SourceModelRef()}, std::pair{"target", map->TargetModelRef()}})
        if (!model.IsNull() && !IsInProject(model))
            InspectorUI::AddNotice(root, std::format("The {} model {} is not in the project, so no character uses this map.",
                                                     role, FormatGuid(model)), EditorUI::InspectorNotice::Kind::Error);

    AddModelField(root, map, "Source model", map->SourceModelRef(), &Animation::RetargetMap::SetSourceModelRef,
                  "The model that the clips were made on. A clip of this model on the target model uses this map.");
    AddModelField(root, map, "Target model", map->TargetModelRef(), &Animation::RetargetMap::SetTargetModelRef,
                  "The model that plays the clips.");
    AddTextBlock(root, std::format("Schema version: {}", map->Version()));

    BuildChainEditorSection(root, map);
    BuildOpStackEditorSection(root, map);
}

} // namespace

void RegisterRetargetMapInspector()
{
    InspectorRegistry::Get().RegisterAssetInspector(
        AssetType::RetargetMap,
        [](const InspectorContext& ctx)
        {
            if (!ctx.Parent || !ctx.Object)
                return;

            auto* asset = static_cast<Asset*>(ctx.Object);
            auto* map = dynamic_cast<Animation::RetargetMap*>(asset);
            if (!map)
                return;

            s_Undo = ctx.Undo;
            s_ShownRoot = UIElement::MakeWeakRef(ctx.Parent);
            s_ShownMap = map->GetGUID();
            BuildRetargetMapInspector(ctx.Parent, map);
        });
}

} // namespace GameEngine

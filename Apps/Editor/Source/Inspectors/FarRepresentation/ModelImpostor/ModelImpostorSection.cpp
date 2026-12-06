#include "Inspectors/FarRepresentation/FarRepresentationInspectors.h"

#include "AssetCore/GUID.h"
#include "Assets/AssetManager.h"
#include "Assets/AssetRegistry.h"
#include "Assets/LodAssetSettings.h"
#include "Components/Rendering/FarRepresentation.h"
#include "Core/Engine.h"
#include "ECS/ECSTemplates.h"
#include "Editor/Entities/EditorComponentTraits.h"
#include "Engine/Rendering/FarRepresentation/FarPlacementResults.h"
#include "Engine/Rendering/FarRepresentation/FarRepresentationPlacement.h"
#include "Engine/Rendering/RenderServices.h"
#include "FarRepresentation/FarRepresentationBakeService.h"
#include "FarRepresentation/FarRepresentationEditorService.h"
#include "InspectorRegistry.h"
#include "Inspectors/FarRepresentation/FarForm/FarFormList.h"
#include "Inspectors/FarRepresentation/FarForm/FarFormStatusView.h"
#include "Inspectors/FarRepresentation/ModelImpostor/ModelImpostorList.h"
#include "Inspectors/InspectorDragHelpers.h"
#include "Inspectors/InspectorUIHelpers.h"
#include "Types/FlatMap.h"
#include "Types/Fnv1a.h"

#include <algorithm>
#include <functional>
#include <memory>
#include <optional>
#include <utility>

namespace GameEngine::Editor
{

namespace
{

constexpr const char* kImpostorTooltip =
    "Draw this model as a baked impostor when it is far away. The editor bakes one impostor for each set of "
    "materials that a placement uses.";
constexpr const char* kBakeNowLabel = "Bake now";
constexpr const char* kBakeNowTooltip = "Bake this impostor now, before the impostors that wait for a view.";

// The impostor each model inspector shows, by model, for the session.
FlatMap<GUID, uint64>& SelectedFarForms()
{
    static FlatMap<GUID, uint64> s_Selected;
    return s_Selected;
}

// Moves whenever an impostor, a placement or the impostor match that the renderer applies changes; 0 with no
// editor service.
uint64 ViewVersion()
{
    const FarRepresentationEditorService* service = FarRepresentationEditorService::Find();
    if (!service)
        return 0u;
    const Engine::Renderer::FarPlacementResults* results = service->Results();
    const Engine::Renderer::RenderServices* services = EngineCore::GetInstance().GetRenderServices();
    const uint64 preset = services ? static_cast<uint64>(services->GetViewLodPolicy().GetFarMatchPreset()) : 0u;
    return Hashing::Fnv1a64Value(
        Hashing::HashCombine(service->Bake().GetVersion(), results ? results->GetVersion() : 0u), preset);
}

// The model's impostors, in a stable order a user can predict: by their material names.
Vector<FarFormSummary> SortedFarFormsOf(const GUID& model)
{
    const FarRepresentationEditorService* service = FarRepresentationEditorService::Find();
    Vector<FarFormSummary> farForms = service ? service->Bake().SummariesOf(model) : Vector<FarFormSummary>{};
    std::stable_sort(farForms.begin(), farForms.end(), [](const FarFormSummary& first, const FarFormSummary& second)
                     { return ImpostorMaterialNames(first.Combination) < ImpostorMaterialNames(second.Combination); });
    return farForms;
}

// The Bake now action: the impostor of `model` with `combination` bakes before the impostors that wait for a view.
void BakeFarFormNow(const GUID& model, const FarCombination& combination)
{
    if (FarRepresentationEditorService* service = FarRepresentationEditorService::Find())
        service->Bake().BakeNow(ComputeFarIdentityHash(model, combination));
}

// The selected impostor under the list: the list's notice for it, with Bake now while it waits to be seen far, and its
// atlas under the list's caption.
std::unique_ptr<FarFormStatusView> ViewOf(const FarFormSummary& farForm, const ModelImpostorList& list)
{
    auto view = std::make_unique<FarFormStatusView>();
    EditorUI::InspectorNotice* notice =
        list.SelectedNotice.empty() ? nullptr : view->SetNotice(list.SelectedNotice, list.SelectedNoticeKind);
    if (notice && list.SelectedBakesOnRequest)
        notice->SetAction(kBakeNowLabel, kBakeNowTooltip, [model = farForm.Model, combination = farForm.Combination]
                          { BakeFarFormNow(model, combination); });
    view->SetPreview(farForm.Preview.Name, list.SelectedCaption);
    return view;
}

// A click on a row: the impostor the model inspector shows from now on.
void SelectFarForm(const GUID& model, uint64 identity, const std::function<void()>& refresh)
{
    SelectedFarForms().InsertOrAssign(model, identity);
    if (refresh)
        refresh();
}

// A line's button: selects the first placement that the line counts.
void SelectNoticeTarget(ECS::EntityHandle target, const std::function<void(ECS::EntityHandle)>& select)
{
    if (select && target.IsValid())
        select(target);
}

// Saves the switch of the model at `modelPath`; the placements follow it on the next frame.
void SaveImpostor(const std::filesystem::path& modelPath, bool on, const std::function<void()>& refresh)
{
    AssetRegistry& registry = EngineCore::GetInstance().GetAssetManager().GetRegistry();
    LodAssetSettings settings = LodAssetSettings::Load(registry, modelPath);
    settings.Impostor = on;
    settings.Save(registry, modelPath);
    if (refresh)
        refresh();
}

} // namespace

void RegisterFarRepresentationMark()
{
    EditorComponentTraits traits;
    traits.HideInInspector = true;
    EditorComponentTraitsRegistry::Get().Register(ECS::GetComponentTypeId<Components::FarRepresentation>(),
                                                  std::move(traits));
}

void AddModelImpostorSwitch(UIElement* root, const std::filesystem::path& modelPath, const InspectorContext& context)
{
    if (!root)
        return;
    const AssetRegistry& registry = EngineCore::GetInstance().GetAssetManager().GetRegistry();
    InspectorDrag::AddToggleRow(root, "Impostor", LodAssetSettings::Load(registry, modelPath).Impostor,
                                [modelPath, refresh = context.RequestInspectorRefresh](bool on)
                                { SaveImpostor(modelPath, on, refresh); },
                                kImpostorTooltip);
}

void AddModelFarFormsSection(UIElement* root, const GUID& model, const InspectorContext& context)
{
    if (!root)
        return;
    InspectorUI::AddTextBlock(root, "Impostors", "inspector-section-subheader");
    FarRepresentationEditorService* service = FarRepresentationEditorService::Find();
    const bool impostorOn =
        Engine::Renderer::IsImpostorOn(EngineCore::GetInstance().GetAssetManager().GetRegistry(), model);
    const Vector<FarFormSummary> farForms = impostorOn ? SortedFarFormsOf(model) : Vector<FarFormSummary>{};
    const uint64* chosen = SelectedFarForms().Find(model);
    const ModelImpostorList list =
        BuildModelImpostorList(model, impostorOn, farForms, service ? service->Results() : nullptr,
                               chosen ? std::optional<uint64>(*chosen) : std::nullopt);
    Vector<uint64> identities;
    for (const FarFormSummary& farForm : farForms)
        identities.push_back(ComputeFarIdentityHash(model, farForm.Combination));
    // The preview is made on demand: only the impostor that the view shows asks for one.
    if (service && !farForms.empty())
        service->Bake().AskPreview(model, farForms[list.Content.Selected].Combination);
    InspectorUI::AddControl(
        root, std::make_unique<FarFormList>(
                  list.Content,
                  [model, identities, refresh = context.RequestInspectorRefresh](std::size_t index)
                  { SelectFarForm(model, identities[index], refresh); },
                  [targets = list.NoticeTargets, select = context.SelectEntity](std::size_t index)
                  { SelectNoticeTarget(targets[index], select); },
                  farForms.empty() ? nullptr : ViewOf(farForms[list.Content.Selected], list)));

    // Bakes finish over later frames, the switch changes the placements, and the impostor match changes the rows'
    // sizes: rebuild once any of them has changed.
    if (context.FrameRefreshCallbacks && context.RequestInspectorRefresh)
        context.FrameRefreshCallbacks->push_back([shown = ViewVersion(), refresh = context.RequestInspectorRefresh]
                                                 {
                                                     if (ViewVersion() != shown)
                                                         refresh();
                                                 });
}

} // namespace GameEngine::Editor

#include "Inspectors/ModelInspector.h"
#include "Inspectors/ModelInspectorTabs.h"

#include "Assets/AuthoredLodImport.h"
#include "Assets/AssetManager.h"
#include "Assets/AssetRegistry.h"
#include "Assets/ModelAsset.h"
#include "Assets/LodAssetSettings.h"
#include "Assets/FbxLoaderOptions.h"
#include "Assets/ModelAssetSettings.h"
#include "Assets/MeshLODGenerator.h"
#include "Assets/MeshLODGeometry.h"
#include "AssetCore/AssetEvents.h"
#include "Core/Engine.h"
#include "Editor/Settings/FbxImportSettings.h"
#include "Engine/Rendering/MeshGPURegistry.h"
#include "Engine/Rendering/MeshLODThresholds.h"
#include "Engine/Rendering/RenderServices.h"
#include "Engine/Rendering/ViewLodPolicy.h"
#include "Rendering/Core/GPUScene.h"
#include "InspectorRegistry.h"
#include "Inspectors/InspectorComponent/InspectorComponentRowHelpers.h"
#include "Inspectors/InspectorDragHelpers.h"
#include "Inspectors/FarRepresentation/FarRepresentationInspectors.h"
#include "Inspectors/InspectorUIHelpers.h"
#include "Assets/AssetCreation.h"
#include "Inspectors/Model/ModelRigButtons.h"
#include "Inspectors/Model/ModelRigFile.h"
#include "Types/PathUtils.h"
#include "Inspectors/ModelSettingsReload.h"
#include "UndoRedo/SetAssetMetaValueCommand.h"
#include "UndoRedo/UndoRedoService.h"
#include "Inspectors/SubmeshLodProvenance.h"
#include "Mathematics/Interpolation.h"
#include "Thumbnails/IThumbnailProvider.h"
#include "Thumbnails/ModelThumbnail/ModelThumbnailHandler.h"
#include "UI/ControlLayoutLoader.h"
#include "UI/Controls/Button.h"
#include "UI/Controls/CollapsibleInfoCard.h"
#include "UI/InfoCard.h"
#include "UI/Controls/Dropdown.h"
#include "UI/Controls/EnumField.h"
#include "UI/Controls/FloatField.h"
#include "UI/Controls/Foldout.h"
#include "UI/Controls/Label.h"
#include "UI/Controls/Toggle.h"
#include "UI/Layout/ElementOverrideHelpers.h"
#include "UI/StyleProperties.h"
#include "Animation/Humanoid/HumanoidImport.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <format>
#include <functional>
#include <limits>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace GameEngine
{
namespace
{

void ReloadModel(const std::filesystem::path& path);

void SaveAndReload(const std::filesystem::path& path, const Editor::FbxPerAssetImportSettings& settings)
{
    Editor::FbxPerAssetImportSettings toSave = settings;
    if (toSave.UseGlobalSettings)
        toSave.Settings = Editor::FbxImportSettings::Load(EngineCore::GetInstance().GetWorkspaceRoot());
    toSave.Save(path);
    ReloadModel(path);
}

Button* AddButton(UIElement* root, const std::string& text, std::function<void()> onClick, const char* tooltip = nullptr)
{
    if (!root)
        return nullptr;
    auto button = std::make_unique<Button>();
    button->SetText(text);
    if (tooltip)
        button->SetTooltip(tooltip);
    button->AddClass("inspector-button");
    button->RegisterEventHandler(kEventButtonClick, [onClick = std::move(onClick)](UIEvent&) {
        if (onClick)
            onClick();
    });
    Button* added = button.get();
    root->AddChild(std::move(button));
    return added;
}

// In-memory generation provenance: FNV-1a of the RESOLVED config last used to
// Generate an asset. Kept OUT of the authoritative .assetdb kv (store-contract
// A5) — the kv holds artist intent only; provenance is derived and would churn
// the git-tracked store on every Generate.
std::unordered_map<GUID, uint64_t>& GeneratedLodHashStore()
{
    static std::unordered_map<GUID, uint64_t> store;
    return store;
}

uint64_t HashResolvedLodConfig(const ResolvedLodSettings& r)
{
    uint64_t h = 1469598103934665603ull; // FNV-1a offset basis
    auto mix = [&h](uint64_t v) { h = (h ^ v) * 1099511628211ull; };
    auto mixFloat = [&mix](float f) {
        uint32_t bits = 0;
        std::memcpy(&bits, &f, sizeof(bits));
        mix(bits);
    };
    mix(r.Generate ? 1u : 0u);
    mix(r.Config.LodCount);
    for (int i = 0; i < 4; ++i)
    {
        mixFloat(r.Config.TargetRatios[i]);
        mixFloat(r.Config.TargetError[i]);
    }
    mix(static_cast<uint64_t>(r.Config.BorderRule));
    return h;
}

std::string FormatLodFloat(float value, int decimals = 3)
{
    char buffer[32];
    std::snprintf(buffer, sizeof(buffer), "%.*f", decimals, value);
    return std::string(buffer);
}

// The level selection that the panel reports switch sizes for: the live project settings, in the reference view that
// an impostor bake uses too (a Game View kLodSseFallbackViewportH rows high). With no RenderServices the constructed
// defaults stand, which is what a fresh renderer would hold.
struct LiveLodConfig
{
    Rendering::LodSelectionMode Mode = Rendering::LodSelectionMode::Sse;
    float ErrorBudgetPx = Rendering::kDefaultLodErrorBudgetPx;
    float SkinnedBudgetScale = Rendering::kDefaultLodSkinnedBudgetScale;
    Engine::Renderer::ViewLodPolicy Policy;

    // The size in pixels under which the renderer's level scan picks `level` of `row`; 0 when it never does.
    float LevelStartPx(const Rendering::GPUMesh& row, uint32 level) const
    {
        constexpr uint32 kViewportHeightPx = Rendering::kLodSseFallbackViewportH;
        return Policy.LevelStartDiameterPx(
            row, level, kViewportHeightPx,
            Policy.SseScales(Mode, kViewportHeightPx, ErrorBudgetPx, SkinnedBudgetScale));
    }
};

LiveLodConfig ReadLiveLodConfig()
{
    LiveLodConfig cfg;
    if (auto* rs = EngineCore::GetInstance().GetRenderServices())
    {
        cfg.Mode = rs->GetMeshGPURegistry().GetLodSelectionMode();
        cfg.ErrorBudgetPx = Rendering::ResolveLodBudgetPx(
            rs->GetLODErrorBudgetPx(), rs->GetLODViewBudgetOverride(Rendering::ViewPurpose::Game));
        cfg.SkinnedBudgetScale = rs->GetLODSkinnedBudgetScale();
        cfg.Policy = rs->GetViewLodPolicy();
    }
    return cfg;
}

// The configuration that the switch sizes below belong to, and the view that they are sizes in.
std::string LodConfigSummary(const LiveLodConfig& cfg, bool tightClass)
{
    if (cfg.Mode == Rendering::LodSelectionMode::Off)
        return "Level selection is off: every submesh draws LOD0.";
    std::string summary = "Level selection: screen coverage.";
    if (cfg.Mode == Rendering::LodSelectionMode::Sse)
    {
        summary = "Level selection: screen-space error, budget " + FormatLodFloat(cfg.ErrorBudgetPx, 1) + " px";
        if (tightClass)
            summary += " x " + FormatLodFloat(cfg.SkinnedBudgetScale, 2) + " (skinned)";
        summary += ".";
    }
    return summary + " A level starts when the mesh is smaller than the size in its row, in a Game View " +
           std::to_string(Rendering::kLodSseFallbackViewportH) + " px high.";
}

// Any submesh with joints/weights => the model has skinned geometry.
bool ModelHasSkinnedMesh(const ModelAsset* model)
{
    const uint32 count = model->GetMeshCount();
    for (uint32 i = 0; i < count; ++i)
        if (model->GetMesh(i).IsSkinned())
            return true;
    return false;
}

using Editor::ClassifySubmeshLod;
using Editor::SubmeshLodProvenance;

bool AnyLodSlotConfigured(const AssetRegistry& registry, const std::filesystem::path& assetPath)
{
    for (uint32 slot = 1u; slot <= kMaxLodSlots; ++slot)
        if (!LoadLodSlotRef(registry, assetPath, slot).IsNull())
            return true;
    return false;
}

// Apply a provenance badge to a submesh foldout header. `hasSlots` reflects model-level explicit
// LOD slot configuration, so an authored chain on a slotted model is labeled "authored (slot)".
void ApplySubmeshProvenanceBadge(Foldout& foldout, SubmeshLodProvenance provenance, bool hasSlots)
{
    const char* text = "";
    Foldout::BadgeKind kind = Foldout::BadgeKind::Neutral;
    const char* tip = "";
    switch (provenance)
    {
    case SubmeshLodProvenance::Lod0Only:
        text = "LOD0 only";
        kind = Foldout::BadgeKind::Neutral;
        tip = "No simplified levels: this submesh renders at full resolution at every distance.";
        break;
    case SubmeshLodProvenance::Generated:
        text = "generated";
        kind = Foldout::BadgeKind::Info;
        tip = "LODs simplified from LOD0 by meshoptimizer (index-only mid levels; "
              "the sloppy far level owns an attribute-honest vertex block).";
        break;
    case SubmeshLodProvenance::Authored:
        text = hasSlots ? "authored (slot)" : "authored";
        kind = Foldout::BadgeKind::Success;
        tip = hasSlots
                  ? "Artist-authored LOD chain. This model has explicit LOD slots configured, so "
                    "the chain may draw from slot sources and/or in-file _LOD / MSFT_lod levels."
                  : "Artist-authored LOD chain from the source file (_LOD suffix or MSFT_lod).";
        break;
    case SubmeshLodProvenance::AuthoredDropped:
        text = "authored: LOD0 only";
        kind = Foldout::BadgeKind::Warning;
        tip = "This submesh has authored LOD geometry the GPU upload refuses, so it renders LOD0 "
              "at every distance. Three causes, each with its own fix. Per-level vertex blocks "
              "cannot yet be combined with morph targets — remove the blend shapes, or let this "
              "submesh use index-only levels, which are always admitted. A level whose positions "
              "are not finite or whose indices point past its own vertices drops the whole chain "
              "back to LOD0 — re-export that level. A level carrying no indices ends the chain "
              "there, so any level below it is dropped too — fill or remove the empty level. The "
              "list below shows the authored CPU chain, which is what the importer read, not what "
              "the renderer draws.";
        break;
    }

    foldout.SetHeaderBadge(text, tip, kind);
}

// The tooltip of a submesh's level counts and of each continuation level row.
constexpr const char* kContinuationLevelTooltip =
    "A continuation level continues a generated chain below its LOD Count for small, far instances. Only its error "
    "selects it, never the Triangle Density Limit. Its error measures shape only; the error of a generated level also "
    "counts normals and UVs, so the two do not compare.";

// The share of `baseTriangles` in whole percent; "<1%" for a level that rounds to 0.
std::string FormatTriangleShare(size_t triangles, size_t baseTriangles)
{
    if (baseTriangles == 0u)
        return "100%";
    const long percent =
        std::lround(100.0 * static_cast<double>(triangles) / static_cast<double>(baseTriangles));
    return percent == 0 && triangles > 0u ? "<1%" : std::to_string(percent) + "%";
}

// The part of a level row that says when the renderer draws the level.
std::string FormatLevelStart(const LiveLodConfig& lodConfig, const Rendering::GPUMesh& row, uint32 level)
{
    // The upload can cut a chain that the importer read.
    if (level >= row.lodCount)
        return "not drawn";
    const float startPx = lodConfig.LevelStartPx(row, level);
    if (startPx <= 0.0f)
        return "never starts";
    constexpr float kWholePixelsFrom = 10.0f;
    return "starts below " + FormatLodFloat(startPx, startPx < kWholePixelsFrom ? 1 : 0) + " px";
}

// What made a level of `mesh` (1 or more) and the measure it carries: its achieved error or its authored coverage.
std::string FormatLevelSource(const Mesh& mesh, uint32 level)
{
    const size_t slot = level - 1u;
    if (mesh.HasAuthoredLODs())
        return slot < mesh.ExtraLODCoverage.size()
                   ? "authored, screen coverage " + FormatLodFloat(mesh.ExtraLODCoverage[slot])
                   : "authored";
    const std::string error = FormatLodFloat(slot < mesh.ExtraLODErrors.size() ? mesh.ExtraLODErrors[slot] : 0.0f);
    if (slot < mesh.ExtraLODSloppy.size() && mesh.ExtraLODSloppy[slot] != 0u)
        return "sloppy, error " + error;
    if (level >= mesh.ConfiguredLODCount())
        return "continuation, shape error " + error;
    return "generated, error " + error;
}

// Read-only per-LOD detail for one submesh (triangles, source, error or coverage, start size): the artist's
// clean-simplification window and closest proxy for spotting bad collapses. Built lazily on foldout expand.
void BuildSubmeshLodDetail(UIElement* content, const Mesh& mesh)
{
    const uint32 lodCount = std::min<uint32>(mesh.LODCount(), Rendering::MeshGPUEntry::kMaxEntryLODs);
    const LiveLodConfig lodConfig = ReadLiveLodConfig();
    const Rendering::GPUMesh row = Rendering::MeshGPURegistry::BuildSelectionRow(mesh, lodConfig.Mode);
    const bool tightClass = (row.lodFlags & Rendering::kGPUMeshLodTightClassBit) != 0u;
    InspectorUI::AddTextBlock(content, LodConfigSummary(lodConfig, tightClass), "inspector-text");

    const size_t baseTriangles = mesh.Indices.size() / 3;
    for (uint32 level = 0; level < lodCount; ++level)
    {
        const size_t triangles = mesh.LODIndices(level).size() / 3;
        std::string line = std::format("LOD{}: {} triangles", level, triangles);
        if (level > 0)
        {
            line = std::format("{} ({}), {}", line, FormatTriangleShare(triangles, baseTriangles),
                               FormatLevelSource(mesh, level));
            if (lodConfig.Mode != Rendering::LodSelectionMode::Off)
                line = std::format("{}, {}", line, FormatLevelStart(lodConfig, row, level));
        }
        Label* label = InspectorUI::AddTextBlock(content, line, "inspector-text");
        if (label && level >= mesh.ConfiguredLODCount())
            label->SetTooltip(kContinuationLevelTooltip);
    }
}

// A per-submesh header indicator the Preview-LOD slider updates live so each row
// reflects the clamped level the model-wide preview shows for that submesh.
struct SubmeshPreviewTarget
{
    uint32 LodCount = 1;      // this submesh's LOD count (clamp ceiling)
    Label* ActiveLabel = nullptr;
};

// Compact per-submesh summary text for a foldout header ("N LODs, A to B triangles", or
// "N LODs + M continuation, A to B triangles" for a chain that continues below its LOD Count).
std::string FormatSubmeshCounts(const Mesh& mesh)
{
    const uint32 lodCount = std::min<uint32>(mesh.LODCount(), Rendering::MeshGPUEntry::kMaxEntryLODs);
    const size_t lod0Tris = mesh.Indices.size() / 3;
    if (lodCount <= 1u)
        return "1 LOD, " + std::to_string(lod0Tris) + " triangles";
    const size_t coarseTris = mesh.LODIndices(lodCount - 1u).size() / 3;
    const uint32 configuredCount = std::min(mesh.ConfiguredLODCount(), lodCount);
    std::string levels = std::to_string(configuredCount) + " LODs";
    if (configuredCount < lodCount)
        levels += " + " + std::to_string(lodCount - configuredCount) + " continuation";
    return levels + ", " + std::to_string(lod0Tris) + " to " + std::to_string(coarseTris) + " triangles";
}

constexpr const char* kSubmeshLodSummaryLayoutPath = "UI/inspectors/ModelInspector/SubmeshLodSummary.uxml";
constexpr std::string_view kSubmeshLodCountsId = "lod-submesh-counts";
constexpr std::string_view kSubmeshLodActiveId = "lod-submesh-active";
constexpr std::array<std::string_view, 2> kSubmeshLodSummaryRequiredIds = {
    kSubmeshLodCountsId,
    kSubmeshLodActiveId,
};

// One collapsible foldout per submesh. Line 1 holds the submesh name and provenance badge; line 2
// holds the count summary and live preview-level indicator. Multi-submesh rows start collapsed.
void BuildLodResultsPerSubmesh(UIElement* root, const ModelAsset* model, bool hasSlots,
                               std::shared_ptr<std::vector<SubmeshPreviewTarget>> previewTargets)
{
    const uint32 meshCount = model->GetMeshCount();
    uint32 maxLods = 1u;
    for (uint32 meshIndex = 0; meshIndex < meshCount; ++meshIndex)
        maxLods = std::max(maxLods, model->GetMesh(meshIndex).LODCount());
    if (maxLods <= 1u)
        return; // No submesh has LODs; the preview slider owns the "No LODs" message.

    InspectorUI::AddTextBlock(root, "LODs per submesh", "inspector-section-subheader");

    for (uint32 meshIndex = 0; meshIndex < meshCount; ++meshIndex)
    {
        const Mesh& mesh = model->GetMesh(meshIndex);
        const SubmeshLodProvenance provenance = ClassifySubmeshLod(mesh);

        auto foldoutOwned = std::make_unique<Foldout>();
        Foldout* foldout = foldoutOwned.get();
        foldout->AddClass("lod-submesh-foldout");
        const std::string submeshTitle =
            mesh.Name.empty() ? ("Submesh " + std::to_string(meshIndex)) : std::string(mesh.Name);
        foldout->SetTitle(submeshTitle);
        foldout->SetTitleTooltip(submeshTitle);
        ApplySubmeshProvenanceBadge(*foldout, provenance, hasSlots);

        UIElement* header = foldout->GetHeader();
        if (header)
        {
            header->AddClass("lod-submesh-header");
            for (const auto& child : header->GetChildren())
            {
                if (child->HasClass("foldout-title"))
                {
                    child->AddClass("lod-submesh-title");
                    break;
                }
            }

            if (std::unique_ptr<UIElement> summary =
                    Editor::ControlLayoutLoader::Load(kSubmeshLodSummaryLayoutPath, kSubmeshLodSummaryRequiredIds))
            {
                if (auto* countsLabel = dynamic_cast<Label*>(summary->FindById(HashStringId(kSubmeshLodCountsId))))
                {
                    countsLabel->SetText(FormatSubmeshCounts(mesh));
                    if (mesh.ConfiguredLODCount() < mesh.LODCount())
                        countsLabel->SetTooltip(kContinuationLevelTooltip);
                }
                if (auto* activeLabel = dynamic_cast<Label*>(summary->FindById(HashStringId(kSubmeshLodActiveId))))
                    previewTargets->push_back({std::min<uint32>(mesh.LODCount(), Rendering::MeshGPUEntry::kMaxEntryLODs), activeLabel});
                header->AddChild(std::move(summary));
            }
        }

        // Re-fetch by index inside the lazy builder so vector reallocation cannot dangle a Mesh
        // reference. A lone submesh starts expanded, so build its detail eagerly.
        if (meshCount > 1u)
        {
            foldout->Collapse();
            foldout->SetLazyContentBuilder(
                [model, meshIndex](UIElement* contentContainer) {
                    BuildSubmeshLodDetail(contentContainer, model->GetMesh(meshIndex));
                });
        }
        else
        {
            BuildSubmeshLodDetail(foldout->GetContentContainer(), mesh);
        }

        root->AddChild(std::move(foldoutOwned));
    }
}

// Preview-LOD slider: forces a model-wide level on the thumbnail preview and drives
// the per-submesh live indicators (each clamped to its submesh's LOD count).
void BuildLodPreviewSlider(UIElement* root, ModelAsset* model,
                           std::shared_ptr<std::vector<SubmeshPreviewTarget>> previewTargets)
{
    const uint32 meshCount = model->GetMeshCount();
    uint32 maxLods = 1;
    for (uint32 meshIndex = 0; meshIndex < meshCount; ++meshIndex)
        maxLods = std::max(maxLods, model->GetMesh(meshIndex).LODCount());

    if (maxLods <= 1)
    {
        InspectorUI::AddTextBlock(root, "No LODs generated", "inspector-asset-type-line");
        ModelThumbnailHandler::SetPreviewForcedLOD(0xFFFFFFFFu);
        return;
    }

    std::vector<size_t> lodTris(maxLods, 0);
    for (uint32 lod = 0; lod < maxLods; ++lod)
        for (uint32 meshIndex = 0; meshIndex < meshCount; ++meshIndex)
        {
            const Mesh& mesh = model->GetMesh(meshIndex);
            if (lod < mesh.LODCount())
                lodTris[lod] += mesh.LODIndices(lod).size() / 3;
        }

    auto readout = std::make_unique<Label>();
    readout->AddClass("inspector-asset-type-line");
    Label* readoutPtr = readout.get();
    root->AddChild(std::move(readout));

    auto formatReadout = [lodTris](int lod) {
        const size_t base = lodTris.empty() ? 0 : lodTris[0];
        const size_t tris = (lod >= 0 && lod < static_cast<int>(lodTris.size())) ? lodTris[lod] : 0;
        return std::format("LOD {}: {} tris ({} of LOD0)", lod, tris, FormatTriangleShare(tris, base));
    };

    // Reflect a model-wide preview level on each submesh's header indicator, clamped
    // to the submesh's own LOD count (a submesh with fewer levels stays at its
    // coarsest). Empty at LOD0 so 26-submesh headers are not cluttered.
    auto updatePreviewTargets = [previewTargets](int lod) {
        if (!previewTargets)
            return;
        for (SubmeshPreviewTarget& target : *previewTargets)
        {
            if (!target.ActiveLabel)
                continue;
            if (lod <= 0)
            {
                target.ActiveLabel->SetText("");
                target.ActiveLabel->AddClass("hidden");
                target.ActiveLabel->RemoveClass("clamped");
                continue;
            }
            const int clamped = std::min<int>(lod, static_cast<int>(target.LodCount) - 1);
            target.ActiveLabel->SetText("shows LOD" + std::to_string(clamped));
            target.ActiveLabel->RemoveClass("hidden");
            if (clamped < lod)
                target.ActiveLabel->AddClass("clamped");
            else
                target.ActiveLabel->RemoveClass("clamped");
        }
    };

    ModelThumbnailHandler::SetPreviewForcedLOD(0u);
    readoutPtr->SetText(formatReadout(0));

    const int maxLod = static_cast<int>(maxLods) - 1;
    auto sliderRow = InspectorDrag::AddSliderWithIntValueRow(
        root, "Preview LOD", 0, 0, maxLod,
        "Switch the model preview between LOD levels; per-submesh rows show the clamped level.");
    Slider* slider = sliderRow.Slider;
    IntField* valueField = sliderRow.ValueField;
    if (slider && valueField)
    {
        slider->SetStep(1.0f);
        slider->SetShowValueBubble(false);
        auto apply = [readoutPtr, formatReadout, updatePreviewTargets, slider, valueField, maxLod](float raw) {
            const int lod = std::clamp(static_cast<int>(std::lround(raw)), 0, maxLod);
            slider->SetValueWithoutNotify(static_cast<float>(lod));
            valueField->SetValueWithoutNotify(lod);
            ModelThumbnailHandler::SetPreviewForcedLOD(static_cast<uint32_t>(lod));
            if (readoutPtr)
                readoutPtr->SetText(formatReadout(lod));
            updatePreviewTargets(lod);
        };
        slider->SetOnValueChanging([apply](const float& value) mutable { apply(value); });
        slider->SetOnValueChanged([apply](const float& value) mutable { apply(value); });
        valueField->SetOnValueChanging([apply](const int& value) mutable { apply(static_cast<float>(value)); });
        valueField->SetOnValueChanged([apply](const int& value) mutable { apply(static_cast<float>(value)); });
    }
}

// Per-model LOD section: config foldout, explicit Generate (resolved config),
// staleness hint, results table, then the kept Preview-LOD slider.
// Phase C2a explicit LOD slots: slot1..3 each name another model whose LOD0
// geometry becomes this model's LOD 1..3. Persisted as an AssetRef kv; a change
// reloads the asset so ModelAsset::PostLoad re-resolves the authored chain. Full
// per-submesh provenance UI is C3 — this is the minimal read/write surface.
void BuildExplicitLodSlotSection(UIElement* root, const std::filesystem::path& assetPath,
                                 std::function<void()> requestInspectorRefresh)
{
    auto& assets = EngineCore::GetInstance().GetAssetManager();
    InspectorUI::AddTextBlock(root, "Explicit LOD slots", "inspector-section-subheader");

    for (uint32 slot = 1u; slot <= kMaxLodSlots; ++slot)
    {
        const GUID current = LoadLodSlotRef(assets.GetRegistry(), assetPath, slot);
        InspectorUI::AddAssetFieldRow(
            root, "LOD" + std::to_string(slot) + " source", current,
            {AssetType::Model}, &assets.GetRegistry(),
            [assetPath, slot, requestInspectorRefresh](const GUID& picked) {
                auto& am = EngineCore::GetInstance().GetAssetManager();
                // Persist a project-relative path hint alongside the GUID so the kv
                // reads meaningfully in a git diff (the GUID stays authoritative on load).
                std::string pathHint;
                if (!picked.IsNull())
                {
                    AssetMetadata meta;
                    if (am.GetRegistry().TryGetAssetMetadata(picked, meta))
                        AssetRegistry::TryComputeCanonicalRelativePath(am.GetAssetRoot(), meta.Path, pathHint);
                }
                SaveLodSlotRef(am.GetRegistry(), assetPath, slot, picked, pathHint);
                ReloadModel(assetPath);
                if (requestInspectorRefresh)
                    requestInspectorRefresh();
            },
            nullptr,
            "Another model asset whose LOD0 geometry becomes this model's LOD at this "
            "slot (per-submesh, matched by name). Slots layer under in-file _LOD chains.");
    }
}

// Saves one edit of the model's LOD settings and refreshes the page. The edit waits for Generate LODs, unless it
// changes whether the model generates levels: then the model loads again, with generated levels or without them.
void SaveLodSettings(const std::filesystem::path& assetPath, const GUID& guid,
                     const std::function<void(LodAssetSettings&)>& edit,
                     const std::function<void()>& requestInspectorRefresh)
{
    auto& assets = EngineCore::GetInstance().GetAssetManager();
    const bool generated = ResolveLodSettings(&assets, assetPath).Generate;
    LodAssetSettings settings = LodAssetSettings::Load(assets.GetRegistry(), assetPath);
    edit(settings);
    settings.Save(assets.GetRegistry(), assetPath);

    const ResolvedLodSettings resolved = ResolveLodSettings(&assets, assetPath);
    if (resolved.Generate != generated)
    {
        // The load applies the settings of now, so the page asks for no press of Generate LODs.
        GeneratedLodHashStore()[guid] = HashResolvedLodConfig(resolved);
        ReloadModel(assetPath);
    }
    if (requestInspectorRefresh)
        requestInspectorRefresh();
}

void BuildLodSection(UIElement* root, ModelAsset* model, std::function<void()> requestInspectorRefresh)
{
    const std::filesystem::path assetPath = model->GetPath();
    auto& assets = EngineCore::GetInstance().GetAssetManager();
    const GUID guid = assets.ResolveAssetGuid(assetPath);

    InspectorUI::AddTextBlock(root, "Generation", "inspector-section-subheader");

    const LodAssetSettings settings = LodAssetSettings::Load(assets.GetRegistry(), assetPath);
    const ResolvedLodSettings resolved = ResolveLodSettings(&assets, assetPath);

    auto persist = [assetPath, guid, requestInspectorRefresh](const std::function<void(LodAssetSettings&)>& edit) {
        SaveLodSettings(assetPath, guid, edit, requestInspectorRefresh);
    };

    InspectorDrag::AddToggleRow(root, "Use project defaults", settings.UseGlobal,
        [persist](bool v) { persist([v](LodAssetSettings& s) { s.UseGlobal = v; }); },
        "Inherit LOD generation settings from the project defaults");

    if (settings.UseGlobal)
    {
        InspectorUI::AddTextBlock(root,
            std::string("Auto-generate: ") + (resolved.Generate ? "on" : "off") + " (project default)",
            "inspector-asset-type-line");
    }
    else
    {
        InspectorDrag::AddToggleRow(root, "Auto-generate LODs", settings.Generate,
            [persist](bool v) { persist([v](LodAssetSettings& s) { s.Generate = v; }); },
            "Generate simplified LODs when this model loads. A change loads the model again.");

        InspectorDrag::AddIntRowWithDrag(root, "LOD Count", static_cast<int>(settings.LodCount),
            [](int) {},
            [persist](int v) { persist([v](LodAssetSettings& s) { s.LodCount = static_cast<uint32>(std::clamp(v, 1, 4)); }); },
            4, "Number of levels including LOD0 (1-4)");

        for (uint32 lod = 1; lod < std::clamp<uint32>(settings.LodCount, 1u, 4u); ++lod)
        {
            InspectorDrag::AddFloatRowWithDrag(root, "LOD" + std::to_string(lod) + " target %",
                settings.TargetRatios[lod], [](float) {},
                [persist, lod](float v) { persist([v, lod](LodAssetSettings& s) { s.TargetRatios[lod] = Math::Clamp01(v); }); },
                settings.TargetRatios[lod], "Target fraction of LOD0 triangles", 0.0f, 1.0f);
            InspectorDrag::AddFloatRowWithDrag(root, "LOD" + std::to_string(lod) + " max error",
                settings.TargetError[lod], [](float) {},
                [persist, lod](float v) { persist([v, lod](LodAssetSettings& s) { s.TargetError[lod] = std::max(v, 0.0f); }); },
                settings.TargetError[lod], "Maximum relative geometric error", 0.0f, 1.0f);
        }

        {
            static const std::vector<Dropdown::Option> kBorderOptions = {
                {"0", "Seam planes"},
                {"1", "Lock all"},
                {"2", "Free"},
            };
            Dropdown* borderDropdown = InspectorUI::AddDropdownRow(
                root, "Border rule", kBorderOptions,
                static_cast<int>(settings.BorderRule),
                "Open-border handling during simplification: Seam planes locks kit "
                "tiling seams (borders on the bounding-box faces) and the rims of parts "
                "that close an opening in another part (a lid in its rim), Lock all pins "
                "every open border, Free lets all borders drift within the error budget");
            borderDropdown->SetOnValueChanged([persist](const std::string& value) {
                const uint32 rule = value == "1" ? 1u : (value == "2" ? 2u : 0u);
                persist([rule](LodAssetSettings& s) {
                    s.BorderRule = static_cast<MeshLODBorderRule>(rule);
                });
            });
        }
    }

    // Staleness hint: RESOLVED config changed since the last Generate. Silent
    // when provenance is unknown (never generated this session) and while
    // generation is off, because the button is then off too.
    const uint64_t currentHash = HashResolvedLodConfig(resolved);
    if (auto it = GeneratedLodHashStore().find(guid);
        resolved.Generate && it != GeneratedLodHashStore().end() && it->second != currentHash)
    {
        InspectorUI::AddTextBlock(root, "Settings changed - press Generate to apply",
                                  "inspector-asset-type-line");
    }

    if (!IsMeshLODGenerationAvailable())
    {
        InspectorUI::AddTextBlock(root, "(meshoptimizer not available)", "inspector-asset-type-line");
    }
    else
    {
        const char* generateTooltip =
            "Generate LODs now using the resolved settings; fires a reload so the preview updates.";
        if (!resolved.Generate)
            generateTooltip = settings.UseGlobal
                                  ? "LOD generation is off in the project settings, so the next load and the export make "
                                    "no levels. Turn off Use project defaults and turn on Auto-generate LODs."
                                  : "LOD generation is off for this model, so the next load and the export make no "
                                    "levels. Turn on Auto-generate LODs.";
        Button* generate = AddButton(root, "Generate LODs", [assetPath, model, guid, requestInspectorRefresh] {
            auto& assetManager = EngineCore::GetInstance().GetAssetManager();
            const ResolvedLodSettings r = ResolveLodSettings(&assetManager, assetPath);
            // Regenerate in place; the MeshGPURegistry content-hash check
            // re-uploads the changed LOD table under the same handle on reload.
            model->GenerateLODs(r.Config);
            GeneratedLodHashStore()[guid] = HashResolvedLodConfig(r);
            if (!guid.IsNull())
                assetManager.GetEventDispatcher().DispatchEvent(
                    AssetEvent(AssetEventType::AssetReloaded, guid, AssetType::Model, assetPath));
            if (requestInspectorRefresh)
                requestInspectorRefresh();
        }, generateTooltip);
        if (generate)
            generate->SetEnabled(resolved.Generate);
    }

    BuildExplicitLodSlotSection(root, assetPath, requestInspectorRefresh);

    const bool hasSlots = AnyLodSlotConfigured(assets.GetRegistry(), assetPath);
    auto previewTargets = std::make_shared<std::vector<SubmeshPreviewTarget>>();
    BuildLodResultsPerSubmesh(root, model, hasSlots, previewTargets);
    BuildLodPreviewSlider(root, model, previewTargets);
}

void ReloadModel(const std::filesystem::path& path)
{
    auto& assets = EngineCore::GetInstance().GetAssetManager();
    Editor::ReloadModelForChangedSettings(assets, assets.ResolveAssetGuid(path), path);
}

using Editor::ModelInspectorTab;
using Editor::ModelInspectorTabs;

std::string EncodeBakeCsv(const float deg[3])
{
    char buf[96];
    std::snprintf(buf, sizeof(buf), "%.4g,%.4g,%.4g",
                  static_cast<double>(deg[0]), static_cast<double>(deg[1]),
                  static_cast<double>(deg[2]));
    return buf;
}

std::string EncodeBakeAxesCsv(const bool enabled[3])
{
    char buf[8];
    std::snprintf(buf, sizeof(buf), "%d,%d,%d",
                  enabled[0] ? 1 : 0, enabled[1] ? 1 : 0, enabled[2] ? 1 : 0);
    return buf;
}

void PersistBakeAndReload(const std::filesystem::path& path,
                          const float deg[3],
                          const bool enabled[3],
                          const std::function<void()>& requestInspectorRefresh)
{
    auto& registry = EngineCore::GetInstance().GetAssetManager().GetRegistry();
    registry.SetMetaValue(path, FbxLoaderOptions::kBakeRotationKey, EncodeBakeCsv(deg));
    registry.SetMetaValue(path, FbxLoaderOptions::kBakeRotationAxesKey, EncodeBakeAxesCsv(enabled));
    ReloadModel(path);
    if (requestInspectorRefresh)
        requestInspectorRefresh();
}

void PersistMirrorAndReload(const std::filesystem::path& path,
                            const bool axes[3],
                            const std::function<void()>& requestInspectorRefresh)
{
    auto& registry = EngineCore::GetInstance().GetAssetManager().GetRegistry();
    registry.SetMetaValue(path, FbxLoaderOptions::kMirrorAxesKey, EncodeBakeAxesCsv(axes));
    ReloadModel(path);
    if (requestInspectorRefresh)
        requestInspectorRefresh();
}

void AddHintBox(UIElement* parent, const std::string& text)
{
    if (!parent)
        return;
    parent->AddChild(std::make_unique<EditorUI::CollapsibleInfoCard>(text));
}

void AddSubtabBar(UIElement* root,
                  const std::filesystem::path& assetPath,
                  ModelInspectorTab current,
                  const std::function<void()>& requestInspectorRefresh)
{
    auto bar = std::make_unique<UIElement>();
    bar->AddClass("inspector-subtab-row");
    UIElement* barRaw = bar.get();

    struct TabSpec
    {
        ModelInspectorTab Tab;
        const char* Label;
    };
    const TabSpec tabs[] = {
        {ModelInspectorTab::Model, "Model"},
        {ModelInspectorTab::Lod, "LOD"},
        {ModelInspectorTab::Rig, "Rig"},
    };
    for (const TabSpec& spec : tabs)
    {
        auto button = std::make_unique<Button>();
        button->SetText(spec.Label);
        button->SetId(std::string("model-inspector-tab-") + spec.Label);
        button->AddClass("segmented-button");
        if (spec.Tab == current)
            button->AddClass("segmented-button-selected");
        const ModelInspectorTab tab = spec.Tab;
        button->RegisterEventHandler(kEventButtonClick,
            [assetPath, tab, requestInspectorRefresh](UIEvent&) {
                ModelInspectorTabs::Of(assetPath) = tab;
                if (requestInspectorRefresh)
                    requestInspectorRefresh();
            });
        barRaw->AddChild(std::move(button));
    }
    root->AddChild(std::move(bar));
}

void BuildBakeRotationSection(UIElement* root,
                              const std::filesystem::path& assetPath,
                              const FbxLoaderOptions& fbxOpts,
                              std::function<void()> requestInspectorRefresh)
{
    InspectorUI::AddTextBlock(root, "Bake Rotation", "inspector-section-subheader");
    AddHintBox(root,
               "Applied when this model is imported. The source file is not rewritten. "
               "Toggling an axis or editing degrees reloads the model automatically; "
               "Reimport is only needed if you edited the file on disk.");

    auto bake = std::make_shared<std::array<float, 3>>();
    auto axes = std::make_shared<std::array<bool, 3>>();
    for (int i = 0; i < 3; ++i)
    {
        (*bake)[i] = fbxOpts.Axis.BakeRotationDeg[i];
        (*axes)[i] = fbxOpts.Axis.BakeRotationAxisEnabled[i];
    }

    const char* axisLabels[3] = {"X", "Y", "Z"};
    const char* axisTips[3] = {
        "Roll around engine +X (degrees). Off contributes 0 to the import bake.",
        "Yaw around engine +Y (degrees). 180 turns imported +Z around to -Z. Off contributes 0.",
        "Pitch around engine +Z (degrees). Off contributes 0 to the import bake.",
    };

    for (int axis = 0; axis < 3; ++axis)
    {
        UIElement* row = InspectorUI::AddRow(root);
        Label* label = InspectorUI::AddLabel(row, axisLabels[axis], axisTips[axis]);
        UIElement* field = InspectorUI::AddFieldContainer(row);
        field->AddClass("inspector-bake-axis-field");

        Toggle* toggle = InspectorUI::AddToggle(field, (*axes)[axis]);
        FloatField* degrees = InspectorUI::AddFloat(field, (*bake)[axis]);
        degrees->SetEnabled((*axes)[axis]);

        toggle->SetOnValueChanged(
            [assetPath, bake, axes, axis, requestInspectorRefresh](const bool& value) {
                (*axes)[axis] = value;
                PersistBakeAndReload(assetPath, bake->data(), axes->data(), requestInspectorRefresh);
            });
        degrees->SetOnValueChanging(
            [bake, axis](const float& v) { (*bake)[axis] = v; });
        degrees->SetOnValueChanged(
            [assetPath, bake, axes, axis, requestInspectorRefresh](const float& v) {
                (*bake)[axis] = v;
                PersistBakeAndReload(assetPath, bake->data(), axes->data(), requestInspectorRefresh);
            });
        InspectorDrag::SetupLabelDragFloat(
            label, degrees,
            [bake, axis, degrees]() { (*bake)[axis] = degrees->GetValue(); },
            [assetPath, bake, axes, axis, degrees, requestInspectorRefresh]() {
                (*bake)[axis] = degrees->GetValue();
                PersistBakeAndReload(assetPath, bake->data(), axes->data(), requestInspectorRefresh);
            },
            0.0f, -360.0f, 360.0f);
    }
}

void BuildMirrorSection(UIElement* root,
                        const std::filesystem::path& assetPath,
                        const FbxLoaderOptions& fbxOpts,
                        std::function<void()> requestInspectorRefresh)
{
    InspectorUI::AddTextBlock(root, "Mirror", "inspector-section-subheader");
    AddHintBox(root,
               "Engine-space axis mirrors after axis conversion, before bake rotation. "
               "X on is the FBX right-to-left-handed bake, the same as the glTF one. "
               "X is on by default.");

    auto axes = std::make_shared<std::array<bool, 3>>();
    for (int i = 0; i < 3; ++i)
        (*axes)[i] = fbxOpts.Axis.MirrorAxis[i];

    const char* axisLabels[3] = {"X", "Y", "Z"};
    const char* axisTips[3] = {
        "Mirror engine +X. On by default: FBX is right-handed, this engine is left-handed.",
        "Mirror engine +Y (up/down).",
        "Mirror engine +Z (front/back).",
    };
    for (int axis = 0; axis < 3; ++axis)
    {
        InspectorDrag::AddToggleRow(root, axisLabels[axis], (*axes)[axis],
            [assetPath, axes, axis, requestInspectorRefresh](bool value) {
                (*axes)[axis] = value;
                PersistMirrorAndReload(assetPath, axes->data(), requestInspectorRefresh);
            },
            axisTips[axis]);
    }
}

void BuildImportSettingsSection(UIElement* root,
                                const std::filesystem::path& assetPath,
                                std::function<void()> requestInspectorRefresh)
{
    InspectorUI::AddTextBlock(root, "Import", "inspector-section-subheader");

    auto settings = Editor::FbxPerAssetImportSettings::Load(assetPath);
    const auto workspaceRoot = EngineCore::GetInstance().GetWorkspaceRoot();
    const auto global = Editor::FbxImportSettings::Load(workspaceRoot);
    if (settings.UseGlobalSettings)
        settings.Settings = global;

    InspectorDrag::AddToggleRow(root, "Use project defaults", settings.UseGlobalSettings,
        [assetPath, requestInspectorRefresh](bool value) {
            auto edited = Editor::FbxPerAssetImportSettings::Load(assetPath);
            edited.UseGlobalSettings = value;
            SaveAndReload(assetPath, edited);
            if (requestInspectorRefresh)
                requestInspectorRefresh();
        },
        "Use Project Settings > Asset Import defaults. Flag edits already reload the model.");

    if (!settings.UseGlobalSettings)
    {
        auto addAssetToggle = [root, assetPath, requestInspectorRefresh](const char* label,
                                                                         bool current,
                                                                         auto assign,
                                                                         const char* tooltip)
        {
            InspectorDrag::AddToggleRow(root, label, current,
                [assetPath, assign, requestInspectorRefresh = requestInspectorRefresh](bool value) {
                    auto edited = Editor::FbxPerAssetImportSettings::Load(assetPath);
                    edited.UseGlobalSettings = false;
                    assign(edited.Settings, value);
                    SaveAndReload(assetPath, edited);
                    if (requestInspectorRefresh)
                        requestInspectorRefresh();
                },
                tooltip);
        };

        addAssetToggle("Scene extras", settings.Settings.ImportSceneExtras,
            [](Editor::FbxImportSettings& s, bool v) { s.ImportSceneExtras = v; },
            "Spawn imported cameras, lights, and helper hierarchy");
        addAssetToggle("Cameras", settings.Settings.ImportCameras,
            [](Editor::FbxImportSettings& s, bool v) { s.ImportCameras = v; },
            "Spawn imported cameras");
        addAssetToggle("Lights", settings.Settings.ImportLights,
            [](Editor::FbxImportSettings& s, bool v) { s.ImportLights = v; },
            "Spawn imported lights");
        addAssetToggle("Helper nodes", settings.Settings.ImportHelperNodes,
            [](Editor::FbxImportSettings& s, bool v) { s.ImportHelperNodes = v; },
            "Rebuild authored helper/node hierarchy");
        addAssetToggle("Generate missing tangents", settings.Settings.GenerateMissingTangents,
            [](Editor::FbxImportSettings& s, bool v) { s.GenerateMissingTangents = v; },
            "Generate tangent data for normal-mapped FBX meshes that do not provide tangents");
        addAssetToggle("Clean skin weights", settings.Settings.CleanSkinWeights,
            [](Editor::FbxImportSettings& s, bool v) { s.CleanSkinWeights = v; },
            "Ask ufbx to remove invalid, zero, and negative skin weights before import");
        addAssetToggle("Adjust pivots", settings.Settings.AdjustPivots,
            [](Editor::FbxImportSettings& s, bool v) { s.AdjustPivots = v; },
            "Apply FBX pivot handling during import");
        addAssetToggle("Preserve geometry transforms", settings.Settings.PreserveGeometryTransforms,
            [](Editor::FbxImportSettings& s, bool v) { s.PreserveGeometryTransforms = v; },
            "Preserve authored geometry transforms instead of baking them into mesh data");
        addAssetToggle("Embedded textures", settings.Settings.ImportEmbeddedTextures,
            [](Editor::FbxImportSettings& s, bool v) { s.ImportEmbeddedTextures = v; },
            "Read embedded FBX image data when available");
    }

    AddButton(root, "Reimport FBX", [assetPath, requestInspectorRefresh] {
        SaveAndReload(assetPath, Editor::FbxPerAssetImportSettings::Load(assetPath));
        if (requestInspectorRefresh)
            requestInspectorRefresh();
    }, "Force a reload from the source file. Bake and import-flag edits already reload "
       "automatically; use this after changing the FBX on disk.");
}

void ApplyModelPreviewImage(UIElement& host, const std::string& relOrEngine)
{
    constexpr const char* kEnginePrefix = "engine:";
    constexpr size_t kEnginePrefixLen = 7;
    if (relOrEngine.empty())
        return;
    if (relOrEngine.rfind(kEnginePrefix, 0) == 0)
        UI::Layout::SetBackgroundResourceName(host, relOrEngine.substr(kEnginePrefixLen));
    else
        UI::Layout::SetBackgroundPath(host, relOrEngine);
}

void BuildOrientationPreview(UIElement* root,
                             const std::filesystem::path& assetPath,
                             IThumbnailProvider* thumbs)
{
    InspectorUI::AddTextBlock(root, "Default orientation", "inspector-section-subheader");
    AddHintBox(root,
               "Identity transform. Camera looks from +X/+Y/+Z, so a +Z-facing mesh "
               "points toward the camera. Bake, import-flag, and reimport edits reload this.");

    auto host = std::make_unique<UIElement>();
    host->AddClass("inspector-model-orientation-preview");
    host->SetId("inspector-model-orientation-preview");
    UIElement* hostRaw = host.get();
    root->AddChild(std::move(host));

    if (thumbs)
    {
        // Model thumbnails return an engine: id synchronously. Do not capture
        // hostRaw into onReady — inspector rebuilds free that pointer.
        const std::string immediate = thumbs->GetOrRequest(assetPath, 256, nullptr, true);
        if (!immediate.empty())
            ApplyModelPreviewImage(*hostRaw, immediate);
    }

    auto legend = std::make_unique<UIElement>();
    legend->AddClass("inspector-model-axis-legend");
    struct AxisSpec { const char* Axis; const char* Direction; const char* Class; };
    const AxisSpec axes[] = {
        {"+X", "Right", "inspector-model-axis-x"},
        {"+Y", "Up", "inspector-model-axis-y"},
        {"+Z", "Forward", "inspector-model-axis-z"},
    };
    for (const AxisSpec& spec : axes)
    {
        auto chip = std::make_unique<UIElement>();
        chip->AddClass("inspector-model-axis-chip");

        auto axis = std::make_unique<Label>();
        axis->AddClass("inspector-model-axis-name");
        axis->AddClass(spec.Class);
        axis->SetText(spec.Axis);
        chip->AddChild(std::move(axis));

        auto direction = std::make_unique<Label>();
        direction->AddClass("inspector-model-axis-direction");
        direction->SetText(spec.Direction);
        chip->AddChild(std::move(direction));

        legend->AddChild(std::move(chip));
    }
    root->AddChild(std::move(legend));
}

void BuildModelTab(UIElement* root,
                   const std::filesystem::path& assetPath,
                   std::function<void()> requestInspectorRefresh,
                   IThumbnailProvider* thumbs)
{
    InspectorUI::AddAssetPathRow(root, assetPath);
    BuildOrientationPreview(root, assetPath, thumbs);
    const ModelFormat format = ModelAsset::FormatFromPath(assetPath);
    if (ModelAsset::UsesAxisImportOptions(format))
    {
        const FbxLoaderOptions fbxOpts = ResolveFbxLoaderOptions(assetPath);
        BuildBakeRotationSection(root, assetPath, fbxOpts, requestInspectorRefresh);
        BuildMirrorSection(root, assetPath, fbxOpts, requestInspectorRefresh);
    }
    else
    {
        AddHintBox(root, "This format has no bake or import flags. Use the LOD and Rig tabs.");
    }
    if (format == ModelFormat::FBX)
        BuildImportSettingsSection(root, assetPath, requestInspectorRefresh);
    else if (ModelAsset::UsesAxisImportOptions(format))
    {
        AddButton(root, "Reimport", [assetPath, requestInspectorRefresh] {
            ReloadModel(assetPath);
            if (requestInspectorRefresh)
                requestInspectorRefresh();
        }, "Force a reload from the source file. Bake and mirror edits already reload "
           "automatically; use this after changing the file on disk.");
    }
}

// The Rig tab's state line: whether the model has a humanoid rig, then what to do.
std::string RigStateText(const ModelAsset& model, ModelRigKind kind, Editor::ModelRigFile::State file)
{
    if (file == Editor::ModelRigFile::State::EditedFileMissing)
        return "This model has no humanoid rig because its rig file is missing. Restore the file, or click Use "
               "automatic rig.";
    if (model.GetHumanoidRig() && file == Editor::ModelRigFile::State::Edited)
        return "This model uses the rig in its rig file, so retarget maps can use it.";
    if (model.GetHumanoidRig())
        return "This model has a humanoid rig, so retarget maps can use it.";
    if (kind == ModelRigKind::NotHumanoid)
        return "This model has no humanoid rig because Kind is Not humanoid. If it is a humanoid, set Kind to Auto.";
    return "This model has no humanoid rig, so retarget maps cannot use it. If it is a humanoid, name its bones "
           "and pose it as the note below says.";
}

// A write of a rig key, and its undo and redo, load the model again and show the Inspector again.
Editor::ModelRigFile::KeyWritten ReloadAfterRigKeyWrite(std::function<void()> requestInspectorRefresh)
{
    return [requestInspectorRefresh = std::move(requestInspectorRefresh)](const std::filesystem::path& path)
    {
        ReloadModel(path);
        if (requestInspectorRefresh)
            requestInspectorRefresh();
    };
}

// Edit rig: the model's rig file, made from its rig when the model has none, opens in the Inspector.
void EditModelRig(const ModelAsset& model, const std::filesystem::path& assetPath, Editor::UndoRedoService* undo,
                  const std::function<void()>& requestInspectorRefresh,
                  const std::function<void(const std::filesystem::path&)>& openAsset)
{
    const std::filesystem::path file = Editor::ModelRigFile::StartEditing(
        undo, EngineCore::GetInstance().GetAssetManager(), assetPath, model.GetHumanoidRig().get(),
        Editor::MakeUniqueFilePath(assetPath.parent_path(), PathToUtf8(assetPath.stem()), ".humanoidrig.json"),
        ReloadAfterRigKeyWrite(requestInspectorRefresh));
    if (!file.empty() && openAsset)
        openAsset(file);
}

// Use automatic rig: the model's key is cleared, and the model works out its rig again.
void UseAutomaticModelRig(const std::filesystem::path& assetPath, Editor::UndoRedoService* undo,
                          const std::function<void()>& requestInspectorRefresh)
{
    Editor::ModelRigFile::UseAutomaticRig(undo, EngineCore::GetInstance().GetAssetManager(), assetPath,
                                          ReloadAfterRigKeyWrite(requestInspectorRefresh));
}

// Writes the Kind key and loads the model again. An empty value clears the key.
void WriteRigKind(const std::filesystem::path& path, const std::string& value)
{
    auto& registry = EngineCore::GetInstance().GetAssetManager().GetRegistry();
    if (value.empty())
        registry.RemoveMetaValue(path, ModelAssetSettings::kRigKindKey);
    else
        registry.SetMetaValue(path, ModelAssetSettings::kRigKindKey, value);
    ReloadModel(path);
}

// The Kind row's write, as one step of `undo` when it is set.
void CommitRigKind(const std::filesystem::path& assetPath, ModelRigKind kind, Editor::UndoRedoService* undo,
                   const std::function<void()>& requestInspectorRefresh)
{
    std::string value = ModelAssetSettings::RigKindToMeta(kind);
    if (!undo)
    {
        WriteRigKind(assetPath, value);
        if (requestInspectorRefresh)
            requestInspectorRefresh();
        return;
    }
    undo->Execute(std::make_unique<Editor::SetAssetMetaValueCommand>(
        assetPath, ModelAssetSettings::kRigKindKey, std::move(value), WriteRigKind, requestInspectorRefresh));
}

void BuildRigTab(UIElement* root,
                 ModelAsset* model,
                 const std::filesystem::path& assetPath,
                 Editor::UndoRedoService* undo,
                 std::function<void()> requestInspectorRefresh,
                 std::function<void(const std::filesystem::path&)> openAsset)
{
    InspectorUI::AddTextBlock(root, "Retargeting", "inspector-section-subheader");
    if (!ModelHasSkinnedMesh(model))
    {
        AddHintBox(root,
                   "This model has no skinned meshes. Rig kind is used for humanoid retargeting.");
        return;
    }

    auto& registry = EngineCore::GetInstance().GetAssetManager().GetRegistry();
    const ModelAssetSettings rigSettings = ModelAssetSettings::Load(registry, assetPath);
    const Editor::ModelRigFile::State rigFile =
        Editor::ModelRigFile::Describe(EngineCore::GetInstance().GetAssetManager(), assetPath);
    InspectorUI::AddNotice(root, RigStateText(*model, rigSettings.RigKind, rigFile),
                           rigFile == Editor::ModelRigFile::State::EditedFileMissing
                               ? EditorUI::InspectorNotice::Kind::Warning
                               : EditorUI::InspectorNotice::Kind::Information);

    AddHintBox(root,
               std::format("Auto gives the model a humanoid rig when the bone names match at least {:.0f}% of "
                           "the main humanoid bones (hips, spine, head, arms and legs) and the rest pose stands "
                           "on two legs. Humanoid runs the same import. Not humanoid gives the model no rig.",
                           Animation::kAutoImportCoverageThreshold * 100.0f));

    constexpr EnumEntry<ModelRigKind> kRigKinds[] = {
        {ModelRigKind::Auto,        "Auto"},
        {ModelRigKind::Humanoid,    "Humanoid (retarget)"},
        {ModelRigKind::NotHumanoid, "Not humanoid"},
    };
    auto* rigField = InspectorUI::AddEnumRow(
        root, "Kind", kRigKinds, rigSettings.RigKind,
        "Controls whether this skinned model is treated as a humanoid for retargeting.");
    rigField->SetOnValueChanged([assetPath, undo, requestInspectorRefresh](ModelRigKind kind)
                                { CommitRigKind(assetPath, kind, undo, requestInspectorRefresh); });

    InspectorUI::AddControl(
        root, std::make_unique<Editor::ModelRigButtons>(
                  rigFile, model->GetHumanoidRig() != nullptr,
                  [model, assetPath, undo, requestInspectorRefresh, openAsset]
                  { EditModelRig(*model, assetPath, undo, requestInspectorRefresh, openAsset); },
                  [assetPath, undo, requestInspectorRefresh]
                  { UseAutomaticModelRig(assetPath, undo, requestInspectorRefresh); }));
}

void BuildModelInspector(UIElement* root, ModelAsset* model, const InspectorContext& ctx)
{
    if (!root || !model)
        return;

    const std::function<void()>& requestInspectorRefresh = ctx.RequestInspectorRefresh;
    IThumbnailProvider* thumbs = ctx.Thumbnails;
    const std::filesystem::path assetPath = model->GetPath();
    const ModelInspectorTab tab = ModelInspectorTabs::Of(assetPath);
    AddSubtabBar(root, assetPath, tab, requestInspectorRefresh);

    switch (tab)
    {
    case ModelInspectorTab::Lod:
        Editor::AddModelImpostorSwitch(root, assetPath, ctx);
        BuildLodSection(root, model, requestInspectorRefresh);
        Editor::AddModelFarFormsSection(root, model->GetGUID(), ctx);
        break;
    case ModelInspectorTab::Rig:
        BuildRigTab(root, model, assetPath, ctx.Undo, requestInspectorRefresh, ctx.PingAsset);
        break;
    case ModelInspectorTab::Model:
    default:
        BuildModelTab(root, assetPath, requestInspectorRefresh, thumbs);
        break;
    }
}

} // namespace

void RegisterModelInspector()
{
    InspectorRegistry::Get().RegisterAssetInspector(
        AssetType::Model,
        [](const InspectorContext& ctx)
        {
            if (!ctx.Parent || !ctx.Object)
                return;
            auto* asset = static_cast<Asset*>(ctx.Object);
            auto* model = dynamic_cast<ModelAsset*>(asset);
            if (!model)
                return;
            BuildModelInspector(ctx.Parent, model, ctx);
        });
}

} // namespace GameEngine

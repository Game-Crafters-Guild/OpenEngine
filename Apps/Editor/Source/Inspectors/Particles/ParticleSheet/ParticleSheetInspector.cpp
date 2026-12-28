#include "Inspectors/Particles/ParticleSheet/ParticleSheetRegistration.h"

#include "AssetCore/AssetSave.h"
#include "Assets/AssetManager.h"
#include "Assets/AssetRegistry.h"
#include "Assets/SourceAssetSaveFailure.h"
#include "Core/Engine.h"
#include "InspectorRegistry.h"
#include "Inspectors/InspectorDragHelpers.h"
#include "Inspectors/InspectorUIHelpers.h"
#include "Inspectors/Particles/ParticleSheet/ParticleSheetReference.h"
#include "Particles/Assets/ParticleSheet/ParticleSheetAsset.h"
#include "Particles/Assets/ParticleSheet/ParticleSheetAuthoring.h"
#include "Particles/Assets/ParticleSheet/ParticleSheetDocument.h"
#include "UI/AssetField.h"
#include "UI/Controls/Dropdown.h"
#include "UI/Controls/IntField.h"
#include "UI/Controls/InspectorNotice.h"
#include "UndoRedo/History/HistoryAssetFile.h"
#include "UndoRedo/UndoRedoService.h"

#include <algorithm>
#include <array>
#include <filesystem>
#include <format>
#include <functional>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace GameEngine::ParticleInspectors
{
namespace
{
using Particles::ParticleSheetDocument;
using Particles::ParticleSheetPacking;
using SheetEdit = std::function<void(ParticleSheetDocument&)>;

// Each packing as the Light Map Channels list shows it under its name, and what each light map holds in it.
struct PackingOption
{
    ParticleSheetPacking Packing;
    const char* Channels;
    const char* LightMapA;
    const char* LightMapB;
};
constexpr std::array<PackingOption, 3> kPackingOptions = {{
    {ParticleSheetPacking::SignedAxes, "A: right, top, front. B: left, bottom, back.",
     "the light that reaches the particle from the right, the top and the front",
     "the light that reaches the particle from the left, the bottom and the back"},
    {ParticleSheetPacking::RightTopBackRgba, "A: right, top, back, opacity. B: left, bottom, front, emission.",
     "the light that reaches the particle from the right, the top and the back, and its opacity",
     "the light that reaches the particle from the left, the bottom and the front, and where it glows"},
    {ParticleSheetPacking::TopLeftRightBottomBackFront, "A: top, left, right. B: bottom, back, front.",
     "the light that reaches the particle from the top, the left and the right",
     "the light that reaches the particle from the bottom, the back and the front"},
}};

const PackingOption& OptionOf(ParticleSheetPacking packing)
{
    for (const PackingOption& option : kPackingOptions)
        if (option.Packing == packing)
            return option;
    return kPackingOptions.front();
}

// A light map's tooltip: what it holds in the sheet's layout, so that nobody reads it as a scene's baked lighting.
std::string LightMapTooltip(const char* holds)
{
    return std::format("Holds {}; the renderer reads its stored values as data", holds);
}

// The most cells a grid row takes along one side.
constexpr int kMaxGridCells = static_cast<int>(Particles::kMaxParticleSheetGridCells);

// The sheet an edit writes, found again by its GUID when an undo entry runs.
struct SheetFile
{
    AssetManager* Assets = nullptr;
    GUID Guid;
    std::filesystem::path Path;
};

std::shared_ptr<Particles::ParticleSheetAsset> LoadedSheet(const SheetFile& file)
{
    return std::dynamic_pointer_cast<Particles::ParticleSheetAsset>(file.Assets->GetAsset(file.Guid));
}

// Writes `text` as the file of `sheet`, which reads it again. A refused write tells the user, once for a run of failed
// edits.
bool SaveSheet(Particles::ParticleSheetAsset& sheet, const std::string& text)
{
    if (!Editor::TellSourceAssetSave("Particle Sheet", sheet.GetPath(), ReplaceAssetFile(sheet, sheet.GetPath(), text),
                                     Editor::SourceAssetSave::Edit))
        return false;
    sheet.Reload();
    return true;
}

// Applies `edit` to the sheet as it is loaded now and writes the result over its file as one undo step; the loaded
// sheet reads it again, and the inspector rebuilds.
void CommitSheet(const InspectorContext& context, const SheetFile& file, const std::string& label,
                 const SheetEdit& edit)
{
    const auto sheet = LoadedSheet(file);
    if (!sheet || !sheet->Document())
        return;
    const ParticleSheetDocument current = *sheet->Document();
    ParticleSheetDocument document = current;
    edit(document);
    if (document.Imported == current.Imported && document.Contrast == current.Contrast)
        return;
    const std::string text = Particles::SerializeParticleSheet(document);
    Editor::UndoRedoService::InteractiveEdit change;
    if (context.Undo)
        change = context.Undo->BeginInteractiveEdit(label, Editor::MakeAssetFileTarget(*sheet, file.Assets));
    (void)change.CommitSave([&sheet, &text] { return SaveSheet(*sheet, text); });
    if (context.RequestInspectorRefresh)
        context.RequestInspectorRefresh();
}

// A texture row: the picked texture's GUID replaces the reference. A `required` row has no clear button and ignores a
// None pick, so the file keeps both light maps.
AssetField* AddTextureRow(const InspectorContext& context, const SheetFile& file, const char* label,
                          const GUID& current, std::string Particles::ParticleSheetImported::*field, bool required,
                          const char* tooltip)
{
    AssetField* row = InspectorUI::AddAssetFieldRow(
        context.Parent, label, current, {AssetType::Texture}, &file.Assets->GetRegistry(),
        [context, file, label, field, required](const GUID& picked)
        {
            if (required && picked.IsNull())
                return;
            CommitSheet(context, file, std::string("Change ") + label,
                        [field, picked](ParticleSheetDocument& edited)
                        { edited.Imported.*field = picked.IsNull() ? std::string() : picked.ToString(); });
        },
        context.Thumbnails, tooltip);
    if (row)
        row->SetClearable(!required);
    return row;
}

// The packing whose file name is `name`, or none.
std::optional<ParticleSheetPacking> PackingNamed(std::string_view name)
{
    for (const PackingOption& option : kPackingOptions)
        if (Particles::ParticleSheetPackingName(option.Packing) == name)
            return option.Packing;
    return std::nullopt;
}

void AddChannelsRow(const InspectorContext& context, const SheetFile& file, ParticleSheetPacking current)
{
    std::vector<Dropdown::Option> options;
    int selected = -1;
    for (const PackingOption& option : kPackingOptions)
    {
        if (option.Packing == current)
            selected = static_cast<int>(options.size());
        options.push_back({.value = std::string(Particles::ParticleSheetPackingName(option.Packing)),
                           .label = std::string(Particles::ParticleSheetPackingLabel(option.Packing)),
                           .description = option.Channels});
    }
    Dropdown* dropdown =
        InspectorUI::AddDropdownRow(context.Parent, "Light Map Channels", options, selected,
                                    "Which side of the particle each channel of light maps A and B lights");
    dropdown->SetOnValueChanged(
        [context, file](const std::string& value)
        {
            const std::optional<ParticleSheetPacking> packing = PackingNamed(value);
            if (!packing)
                return;
            CommitSheet(context, file, "Change Light Map Channels",
                        [packing = *packing](ParticleSheetDocument& edited) { edited.Imported.Packing = packing; });
        });
}

// A grid row: whole cells, from `minimum` up to kMaxParticleSheetGridCells.
void AddGridRow(const InspectorContext& context, const SheetFile& file, const char* label, uint32 current,
                uint32 Particles::ParticleSheetImported::*field, int minimum, const char* tooltip)
{
    IntField* row = InspectorDrag::AddIntRowWithDrag(
        context.Parent, label, static_cast<int>(current), [](int) {},
        [context, file, label, field, minimum](int value)
        {
            const uint32 cells = static_cast<uint32>(std::clamp(value, minimum, kMaxGridCells));
            CommitSheet(context, file, std::string("Change ") + label,
                        [field, cells](ParticleSheetDocument& edited) { edited.Imported.*field = cells; });
        },
        std::numeric_limits<int>::min(), tooltip);
    if (row)
        row->SetRange(minimum, kMaxGridCells);
}

// A light map row. A missing light map shows as an empty field that names the missing texture, not as the old name with
// an empty picture.
void AddLightMapRow(const InspectorContext& context, const SheetFile& file, const char* label, const GUID& current,
                    const ParticleSheetTextureStatus& status, std::string Particles::ParticleSheetImported::*field,
                    const std::string& tooltip)
{
    const bool missing = status.State == ParticleSheetTexture::Missing;
    AssetField* row =
        AddTextureRow(context, file, label, missing ? GUID::Null() : current, field, true, tooltip.c_str());
    if (row && missing)
        row->SetEmptyText(status.Name.empty() ? std::string("Missing") : std::format("Missing: {}", status.Name));
}

// One notice for the missing light maps of a sheet, naming each one and the fix.
void AddMissingLightMapNotice(const InspectorContext& context, const ParticleSheetStatus& status)
{
    const bool missingA = status.LightMapA.State == ParticleSheetTexture::Missing;
    const bool missingB = status.LightMapB.State == ParticleSheetTexture::Missing;
    if (!missingA && !missingB)
        return;
    const std::string_view label = missingA ? "Light Map A" : "Light Map B";
    const std::string text =
        missingA && missingB
            ? std::format("{} and {} are missing. Pick both light maps.",
                          NameSheetTexture("Light Map A", status.LightMapA),
                          NameSheetTexture("Light Map B", status.LightMapB))
            : std::format("{} is missing. Pick a light map for {}.",
                          NameSheetTexture(label, missingA ? status.LightMapA : status.LightMapB), label);
    InspectorUI::AddNotice(context.Parent, text, EditorUI::InspectorNotice::Kind::Information);
}

void BuildParticleSheetInspector(const InspectorContext& context)
{
    auto* asset = static_cast<Asset*>(context.Object);
    AssetManager* assets = EngineCore::GetInstance().TryGetAssetManager();
    if (!context.Parent || !asset || asset->GetType() != AssetType::ParticleSheet || !assets)
        return;
    const auto& sheet = *static_cast<Particles::ParticleSheetAsset*>(asset);
    if (!sheet.Error().empty())
        InspectorUI::AddNotice(context.Parent, sheet.Error(), EditorUI::InspectorNotice::Kind::Error);
    const ParticleSheetDocument* document = sheet.Document();
    if (!document)
        return;
    const SheetFile file{assets, sheet.GetGUID(), sheet.GetPath()};
    const Particles::ParticleSheet resolved = sheet.Resolve(*assets);
    const ParticleSheetStatus status = ResolveParticleSheetStatus(*assets, sheet.GetGUID());
    AddMissingLightMapNotice(context, status);
    // With opacity in light map A, a sheet without a color texture takes its shape from that opacity.
    const bool opacityInLightMapA = document->Imported.Packing == ParticleSheetPacking::RightTopBackRgba;
    AssetField* color = AddTextureRow(
        context, file, "Color Texture", resolved.Color, &Particles::ParticleSheetImported::Color, false,
        opacityInLightMapA ? "Optional RGBA atlas the particles show; without it they take their shape from Light Map "
                             "A's opacity"
                           : "Optional RGBA atlas the particles show; without it they show the material's texture or "
                             "the procedural shape");
    if (color)
        color->SetEmptyText(opacityInLightMapA ? "None: Map A's opacity" : "None: material texture");
    const PackingOption& layout = OptionOf(document->Imported.Packing);
    AddLightMapRow(context, file, "Light Map A", resolved.LightMapA, status.LightMapA,
                   &Particles::ParticleSheetImported::LightMapA, LightMapTooltip(layout.LightMapA));
    AddLightMapRow(context, file, "Light Map B", resolved.LightMapB, status.LightMapB,
                   &Particles::ParticleSheetImported::LightMapB, LightMapTooltip(layout.LightMapB));
    AddChannelsRow(context, file, document->Imported.Packing);
    InspectorDrag::AddFloatRowWithDrag(
        context.Parent, "Contrast", document->Contrast, [](float) {},
        [context, file](float contrast)
        {
            CommitSheet(context, file, "Change Contrast",
                        [contrast](ParticleSheetDocument& edited) { edited.Contrast = contrast; });
        },
        1.0f, "Power on the light from each side: above 1 firms the light maps, 1 keeps them as baked", 0.0f);
    AddGridRow(context, file, "Columns", document->Imported.Columns, &Particles::ParticleSheetImported::Columns, 1,
               "Horizontal cells of the textures");
    AddGridRow(context, file, "Rows", document->Imported.Rows, &Particles::ParticleSheetImported::Rows, 1,
               "Vertical cells of the textures");
    AddGridRow(context, file, "Frame Count", document->Imported.FrameCount,
               &Particles::ParticleSheetImported::FrameCount, 0, "Cells the particles play; 0 plays every cell");
}
} // namespace

void RegisterParticleSheetInspector()
{
    InspectorRegistry::Get().RegisterAssetInspector(AssetType::ParticleSheet, BuildParticleSheetInspector);
}

} // namespace GameEngine::ParticleInspectors

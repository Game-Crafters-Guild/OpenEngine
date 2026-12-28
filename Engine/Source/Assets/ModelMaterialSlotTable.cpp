#include "Assets/ModelMaterialSlotTable.h"

#include "AssetCore/Asset.h"
#include "Assets/AssetRegistry.h"
#include "Assets/RuntimeAssetMetadata.h"
#include "Logger/Logger.h"
#include "Scene/SceneValue.h"
#include "Types/PathUtils.h"

#include <limits>

namespace GameEngine {

namespace {

// One tuple of the table: ("name", index, [path="..." guid="..."]).
bool DecodeSlotEntry(const Scene::SceneValue& entry, ModelMaterialSlotAssignment& out)
{
    if (entry.Kind != Scene::SceneValueKind::Tuple || entry.Items.size() != 3)
        return false;
    const Scene::SceneValue& name = entry.Items[0];
    const Scene::SceneValue& index = entry.Items[1];
    const Scene::SceneValue& material = entry.Items[2];
    long long slotIndex = 0;
    if (name.Kind != Scene::SceneValueKind::String || !Scene::TryReadIntValue(index, slotIndex) ||
        material.Kind != Scene::SceneValueKind::AssetRef || slotIndex < 0 ||
        slotIndex > static_cast<long long>(std::numeric_limits<uint32>::max()))
        return false;
    out.SlotName = name.StringValue;
    out.SlotIndex = static_cast<uint32>(slotIndex);
    out.Material = GUID(std::string(Scene::AssetRefGuid(material)));
    out.MaterialPath = std::string(Scene::AssetRefPath(material));
    return true;
}

// Keeps the entries that name a registered material asset; logs each other entry with its fix.
void DropEntriesThatNameNoMaterial(const AssetRegistry& registry, std::string_view modelName,
                                   std::vector<ModelMaterialSlotAssignment>& assignments)
{
    std::vector<ModelMaterialSlotAssignment> kept;
    kept.reserve(assignments.size());
    for (ModelMaterialSlotAssignment& assignment : assignments)
    {
        AssetMetadata metadata;
        if (assignment.Material.IsNull() || !registry.TryGetAssetMetadata(assignment.Material, metadata))
        {
            Logger::Log::Warning("Model '{}': slot '{}' in {} names no material asset, so the slot uses the file's "
                                 "material. Name an existing .material asset in that entry, or remove the entry; the "
                                 "key is in the project's AssetDatabase.assetdb.",
                                 modelName, assignment.SlotName, kModelMaterialSlotsMetaKey);
            continue;
        }
        if (metadata.Type != AssetType::Material)
        {
            Logger::Log::Warning("Model '{}': slot '{}' in {} names an asset that is not a material, so the slot uses "
                                 "the file's material. Name a .material asset in that entry; the key is in the "
                                 "project's AssetDatabase.assetdb.",
                                 modelName, assignment.SlotName, kModelMaterialSlotsMetaKey);
            continue;
        }
        kept.push_back(std::move(assignment));
    }
    assignments = std::move(kept);
}

// The slot an entry names: by name; among several slots of that name, the one at the stored index,
// else the first. -1 when the file has no slot of that name.
int32 FindSlot(std::string_view modelName, std::span<const std::string> slotNames,
               const ModelMaterialSlotAssignment& assignment)
{
    int32 first = -1;
    uint32 count = 0;
    for (uint32 slot = 0; slot < slotNames.size(); ++slot)
    {
        if (slotNames[slot] != assignment.SlotName)
            continue;
        if (slot == assignment.SlotIndex)
            return static_cast<int32>(slot);
        if (first < 0)
            first = static_cast<int32>(slot);
        ++count;
    }
    if (count > 1)
        Logger::Log::Warning("Model '{}' has more than one material slot named '{}'; the assignment goes to slot {}. "
                             "Rename the materials in the source file to tell them apart.",
                             modelName, assignment.SlotName, first);
    return first;
}

} // namespace

bool DecodeModelMaterialSlots(std::string_view value, std::vector<ModelMaterialSlotAssignment>& out)
{
    out.clear();
    if (value.empty())
        return true;
    Scene::SceneValue parsed;
    if (!Scene::ParseValue(value, parsed) || parsed.Kind != Scene::SceneValueKind::Array)
        return false;
    out.resize(parsed.Items.size());
    for (size_t entryIndex = 0; entryIndex < parsed.Items.size(); ++entryIndex)
    {
        if (!DecodeSlotEntry(parsed.Items[entryIndex], out[entryIndex]))
        {
            out.clear();
            return false;
        }
    }
    return true;
}

std::vector<ModelMaterialSlotAssignment> LoadModelMaterialSlots(const AssetRegistry& registry,
                                                                const std::filesystem::path& modelPath)
{
    std::vector<ModelMaterialSlotAssignment> assignments;
    std::string value;
    if (modelPath.empty() || !registry.TryGetMetaValue(modelPath, kModelMaterialSlotsMetaKey, value))
        return assignments;
    const std::string modelName = PathToNativeUtf8(modelPath.filename());
    if (!DecodeModelMaterialSlots(value, assignments))
    {
        Logger::Log::Warning("Model '{}': the value of {} cannot be read, so every slot uses the file's material. "
                             "Correct the value or remove the key; it is in the project's AssetDatabase.assetdb.",
                             modelName, kModelMaterialSlotsMetaKey);
        return assignments;
    }
    DropEntriesThatNameNoMaterial(registry, modelName, assignments);
    return assignments;
}

std::vector<GUID> ResolveModelMaterialSlots(std::string_view modelName,
                                            std::span<const std::string> slotNames,
                                            std::span<const ModelMaterialSlotAssignment> assignments)
{
    std::vector<GUID> assigned(slotNames.size());
    for (const ModelMaterialSlotAssignment& assignment : assignments)
    {
        const int32 slot = FindSlot(modelName, slotNames, assignment);
        if (slot < 0)
        {
            Logger::Log::Warning("Model '{}': slot '{}' in {} is not in the model file, so the entry does nothing. "
                                 "Move the entry to a slot the file has, or remove it; the key is in the project's "
                                 "AssetDatabase.assetdb.",
                                 modelName, assignment.SlotName, kModelMaterialSlotsMetaKey);
            continue;
        }
        if (!assigned[slot].IsNull())
        {
            Logger::Log::Warning("Model '{}': slot '{}' is assigned twice in {}; the first entry is used. Remove the "
                                 "other entry; the key is in the project's AssetDatabase.assetdb.",
                                 modelName, assignment.SlotName, kModelMaterialSlotsMetaKey);
            continue;
        }
        assigned[slot] = assignment.Material;
    }
    return assigned;
}

} // namespace GameEngine

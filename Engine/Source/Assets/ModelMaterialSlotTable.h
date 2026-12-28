#pragma once

// A model's material slot table, the import setting kModelMaterialSlotsMetaKey. Engine-internal: the
// model render setup and the export read it; no code outside the engine library writes or reads it.

#include "AssetCore/GUID.h"
#include "Types/Types.h"

#include <filesystem>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace GameEngine {

class AssetRegistry;

/// One entry of the table: the slot, by its name in the model file and its file index when the entry
/// was written, and the material asset the slot uses.
struct ModelMaterialSlotAssignment
{
    std::string SlotName;
    uint32 SlotIndex = 0;
    GUID Material;
    /// The material's path when the entry was written: a hint for a readable diff. The GUID is the reference.
    std::string MaterialPath;
};

/// Reads the table as the key stores it: `[("Bark", 0, [path="..." guid="..."]), ...]`, one tuple per
/// entry. An empty value is a table with no entry. False when the value does not parse; `out` is then empty.
bool DecodeModelMaterialSlots(std::string_view value, std::vector<ModelMaterialSlotAssignment>& out);

/// The table of the model at `modelPath`. An entry that names no material asset is dropped, and a value
/// that does not parse gives no entry; each logs a warning that states the fix.
std::vector<ModelMaterialSlotAssignment> LoadModelMaterialSlots(const AssetRegistry& registry,
                                                                const std::filesystem::path& modelPath);

/// For each slot of the model file (`slotNames`, in file order), the material asset the table assigns
/// to it, or a null GUID when the slot uses the file's material. An entry finds its slot by name; among
/// slots of that name, by its stored index, else the first. The first entry for a slot wins; an entry
/// whose name the file does not have does nothing. Each case logs a warning.
std::vector<GUID> ResolveModelMaterialSlots(std::string_view modelName,
                                            std::span<const std::string> slotNames,
                                            std::span<const ModelMaterialSlotAssignment> assignments);

} // namespace GameEngine

#pragma once

#include "AssetCore/DataAsset.h"
#include "AssetCore/GUID.h"
#include "ECS/Component/ComponentFieldRegistry.h"
#include "Types/FlatMap.h"
#include "Types/Types.h"
#include "Types/StringId.h"

#include <filesystem>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace GameEngine::ECS
{
class World;
struct EntityHandle;
}

namespace GameEngine::Components
{
struct OceanPresetOverride;
}

namespace GameEngine::Ocean
{

using OceanPresetNumberArray = std::vector<double>;
using OceanPresetValue = std::variant<bool, int64, uint64, double, std::string,
                                      OceanPresetNumberArray>;

class OceanPresetAsset
{
public:
    static constexpr uint32 kFormatVersion = 1u;

    uint64 Revision = 0u;

    void Set(std::string fieldPath, OceanPresetValue value);
    bool Remove(std::string_view fieldPath);
    // The value at `fieldPath`, or null. The pointer is valid until the next Set, Remove or ParseJson.
    const OceanPresetValue* Find(std::string_view fieldPath) const;

    bool SaveJson(const std::filesystem::path& path, std::string* error = nullptr) const;
    // Reads the values from the text of a .oceanpreset file; false with the reason when it is not valid.
    bool ParseJson(std::string_view text, std::string* error = nullptr);

    // Applies every value under `prefix` (for example "Renderer") through the component's reflected fields, with no
    // heap request. A field that one of the first kOceanPresetOverrideCapacity overrides names keeps its scene value;
    // an override names a field by HashStringId of its full preset path, prefix included.
    uint32 Apply(std::string_view prefix, ECS::ComponentTypeId typeId,
                 void* component, size_t componentBytes,
                 std::span<const Components::OceanPresetOverride> overrides) const;

private:
    // A preset value and the full path of its field. m_Values keys each entry by HashStringId of that path, the id that
    // an override names the field by, so Apply finds a field and compares overrides with no path text.
    struct Entry
    {
        Entry(std::string fieldPath, OceanPresetValue value);

        std::string FieldPath;
        OceanPresetValue Value;
        // The asset id that a text value names, read here so Apply parses no text: the null id for empty text. Absent
        // for text that is not an asset id and for every other value.
        std::optional<GUID> AssetId;
    };

    FlatMap<StringId, Entry> m_Values;
};

// The scene overrides of `entity`'s OceanPresetBinding, read in place (the binding
// holds kOceanPresetOverrideCapacity entries, too many to copy per frame); empty when
// the entity has no binding.
std::span<const Components::OceanPresetOverride> PresetOverridesOf(const ECS::World& world,
                                                                   ECS::EntityHandle entity);

} // namespace GameEngine::Ocean

template <>
struct GameEngine::DataAssetFormat<GameEngine::Ocean::OceanPresetAsset>
{
    static constexpr AssetType kType = AssetType::OceanPreset;
    static constexpr const char* kNoun = "Ocean preset";
    static bool Parse(std::span<const uint8> bytes, Ocean::OceanPresetAsset& preset, std::string& error)
    {
        return preset.ParseJson(DataAssetText(bytes), &error);
    }
};

namespace GameEngine::Ocean
{

/// An ocean preset asset (<name>.oceanpreset). The asset manager parses it in its load and reload.
using OceanPreset = DataAsset<OceanPresetAsset>;

} // namespace GameEngine::Ocean

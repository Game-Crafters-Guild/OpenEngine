#include <gtest/gtest.h>

#include "EngineLogCapture.h"

#include "Ocean/OceanPreset/OceanPresetAsset.h"
#include "Ocean/OceanPreset/OceanPresetOverrideValidator.h"
#include "AssetCore/GUID.h"
#include "Components/Rendering/Ocean.h"
#include "ECS/ECSTemplates.h"
#include "ECS/World.h"
#include "FileSystem/SharedFileRead.h"
#include "Memory/AllocationCountScope.h"
#include "Memory/Testing/EngineAllocationsCounted.h"
#include "Rendering/RenderLayerMask.h"
#include "Types/Color.h"
#include "Types/StringId.h"

#include <array>
#include <cstddef>
#include <cstring>
#include <filesystem>
#include <format>
#include <fstream>
#include <string>
#include <vector>

namespace GameEngine::Ocean
{
namespace
{
struct PresetFields
{
    float First = 1.0f;
    float Removed = 2.0f;
    float Middle = 3.0f;
    float Last = 4.0f;
};

struct RemainingPresetFields
{
    float Last = 4.0f;
    float First = 1.0f;
    float Middle = 3.0f;
};

// One field of each kind that a preset writes; Weights is the Float field of three elements. The preset path of the
// depth field is longer than a small string holds inline.
struct EveryPresetFieldKind
{
    bool Flag;
    int8 SignedByte;
    int16 SignedShort;
    int32 SignedWord;
    int64 SignedLong;
    uint8 Byte;
    uint16 Short;
    uint32 Word;
    uint64 Long;
    Rendering::RenderLayerMask Layers;
    float32 Scale;
    float32 Weights[3];
    float64 DeepWaterDepthOfTheRasterCapture;
    ColorLinear Tint;
    GUID Asset;
    GUID ClearedAsset;
    GUID KeptAsset;
    char Label[16];
};

// Registers the field table of EveryPresetFieldKind as the component type `typeId`.
void RegisterEveryPresetFieldKind(ECS::ComponentTypeId typeId)
{
    using ECS::FieldTypeId;
    using Fields = EveryPresetFieldKind;
    const std::array fields = {
        ECS::FieldInfo{"Flag", offsetof(Fields, Flag), sizeof(bool), FieldTypeId::Bool},
        ECS::FieldInfo{"SignedByte", offsetof(Fields, SignedByte), sizeof(int8), FieldTypeId::Int8},
        ECS::FieldInfo{"SignedShort", offsetof(Fields, SignedShort), sizeof(int16), FieldTypeId::Int16},
        ECS::FieldInfo{"SignedWord", offsetof(Fields, SignedWord), sizeof(int32), FieldTypeId::Int32},
        ECS::FieldInfo{"SignedLong", offsetof(Fields, SignedLong), sizeof(int64), FieldTypeId::Int64},
        ECS::FieldInfo{"Byte", offsetof(Fields, Byte), sizeof(uint8), FieldTypeId::UInt8},
        ECS::FieldInfo{"Short", offsetof(Fields, Short), sizeof(uint16), FieldTypeId::UInt16},
        ECS::FieldInfo{"Word", offsetof(Fields, Word), sizeof(uint32), FieldTypeId::UInt32},
        ECS::FieldInfo{"Long", offsetof(Fields, Long), sizeof(uint64), FieldTypeId::UInt64},
        ECS::FieldInfo{"Layers", offsetof(Fields, Layers), sizeof(Rendering::RenderLayerMask),
                       FieldTypeId::RenderLayerMask},
        ECS::FieldInfo{"Scale", offsetof(Fields, Scale), sizeof(float32), FieldTypeId::Float},
        ECS::FieldInfo{"Weights", offsetof(Fields, Weights), sizeof(Fields::Weights), FieldTypeId::Float},
        ECS::FieldInfo{"DeepWaterDepthOfTheRasterCapture", offsetof(Fields, DeepWaterDepthOfTheRasterCapture),
                       sizeof(float64), FieldTypeId::Double},
        ECS::FieldInfo{"Tint", offsetof(Fields, Tint), sizeof(ColorLinear), FieldTypeId::Color},
        ECS::FieldInfo{"Asset", offsetof(Fields, Asset), sizeof(GUID), FieldTypeId::AssetGuid},
        ECS::FieldInfo{"ClearedAsset", offsetof(Fields, ClearedAsset), sizeof(GUID), FieldTypeId::AssetGuid},
        ECS::FieldInfo{"KeptAsset", offsetof(Fields, KeptAsset), sizeof(GUID), FieldTypeId::AssetGuid},
        ECS::FieldInfo{"Label", offsetof(Fields, Label), sizeof(Fields::Label), FieldTypeId::String}
    };
    ECS::ComponentFieldRegistry::RegisterOwned(typeId, fields, "EveryPresetFieldKind");
}

// The bytes of `fields`, padding included.
std::vector<uint8> BytesOf(const EveryPresetFieldKind& fields)
{
    const auto* first = reinterpret_cast<const uint8*>(&fields);
    return {first, first + sizeof(fields)};
}

// Every byte zero, and the two asset ids that the preset clears or keeps set to `filled`.
void ResetEveryPresetFieldKind(EveryPresetFieldKind& fields, const GUID& filled)
{
    std::memset(static_cast<void*>(&fields), 0, sizeof(fields));
    fields.ClearedAsset = filled;
    fields.KeptAsset = filled;
}

class OceanPresetOverrideTests : public testing::Test
{
protected:
    static constexpr ECS::ComponentTypeId kComponentType = HashStringId("OceanPresetOverrideTests.Fields");

    void TearDown() override
    {
        ECS::ComponentFieldRegistry::UnregisterForTests(kComponentType);
    }
};

TEST_F(OceanPresetOverrideTests, RemovingAndReorderingFieldsPreservesEveryRemainingOverride)
{
    const std::array fields = {
        ECS::FieldInfo{"First", offsetof(PresetFields, First), sizeof(float), ECS::FieldTypeIdOf<float>()},
        ECS::FieldInfo{"Removed", offsetof(PresetFields, Removed), sizeof(float), ECS::FieldTypeIdOf<float>()},
        ECS::FieldInfo{"Middle", offsetof(PresetFields, Middle), sizeof(float), ECS::FieldTypeIdOf<float>()},
        ECS::FieldInfo{"Last", offsetof(PresetFields, Last), sizeof(float), ECS::FieldTypeIdOf<float>()}
    };
    ECS::ComponentFieldRegistry::RegisterOwned(kComponentType, fields, "PresetFields");
    OceanPresetAsset preset;
    preset.Set("Surface.First", 10.0);
    preset.Set("Surface.Removed", 20.0);
    preset.Set("Surface.Middle", 30.0);
    preset.Set("Surface.Last", 40.0);
    const Components::OceanPresetOverride overrides[] = {
        {HashStringId("Surface.Removed")}, {HashStringId("Surface.Middle")}, {HashStringId("Surface.Last")}
    };
    PresetFields original;
    EXPECT_EQ(preset.Apply("Surface", kComponentType, &original, sizeof(original), overrides), 1u);
    EXPECT_FLOAT_EQ(original.First, 10.0f);
    EXPECT_FLOAT_EQ(original.Removed, 2.0f);
    EXPECT_FLOAT_EQ(original.Middle, 3.0f);
    EXPECT_FLOAT_EQ(original.Last, 4.0f);

    const std::array remainingFields = {
        ECS::FieldInfo{"Last", offsetof(RemainingPresetFields, Last), sizeof(float), ECS::FieldTypeIdOf<float>()},
        ECS::FieldInfo{"First", offsetof(RemainingPresetFields, First), sizeof(float), ECS::FieldTypeIdOf<float>()},
        ECS::FieldInfo{"Middle", offsetof(RemainingPresetFields, Middle), sizeof(float), ECS::FieldTypeIdOf<float>()}
    };
    ECS::ComponentFieldRegistry::RegisterOwned(kComponentType, remainingFields, "PresetFields");
    RemainingPresetFields remaining;
    EXPECT_EQ(preset.Apply("Surface", kComponentType, &remaining, sizeof(remaining), overrides), 1u);
    EXPECT_FLOAT_EQ(remaining.First, 10.0f);
    EXPECT_FLOAT_EQ(remaining.Middle, 3.0f);
    EXPECT_FLOAT_EQ(remaining.Last, 4.0f);
}

TEST_F(OceanPresetOverrideTests, SameFieldNameInAnotherComponentIsNotOverridden)
{
    const std::array fields = {
        ECS::FieldInfo{"First", offsetof(PresetFields, First), sizeof(float), ECS::FieldTypeIdOf<float>()}
    };
    ECS::ComponentFieldRegistry::RegisterOwned(kComponentType, fields, "PresetFields");
    OceanPresetAsset preset;
    preset.Set("Surface.First", 10.0);
    preset.Set("Renderer.First", 20.0);
    Components::OceanPresetBinding binding{};
    binding.Overrides[Components::kOceanPresetOverrideCapacity - 1u].FieldIdentifier = HashStringId("Surface.First");
    PresetFields surface;
    PresetFields renderer;
    EXPECT_EQ(preset.Apply("Surface", kComponentType, &surface, sizeof(surface), binding.Overrides), 0u);
    EXPECT_FLOAT_EQ(surface.First, 1.0f);
    EXPECT_EQ(preset.Apply("Renderer", kComponentType, &renderer, sizeof(renderer), binding.Overrides), 1u);
    EXPECT_FLOAT_EQ(renderer.First, 20.0f);
}

// A preset writes each field kind at the field's width: integers wrap, an empty asset id clears the field, and text that
// is not an asset id leaves it. A preset saved and read again writes the same bytes.
TEST_F(OceanPresetOverrideTests, ApplyWritesEachFieldKindAndASavedPresetWritesTheSameBytes)
{
    RegisterEveryPresetFieldKind(kComponentType);
    OceanPresetAsset preset;
    preset.Set("Renderer.Flag", true);
    preset.Set("Renderer.SignedByte", int64{-5});
    preset.Set("Renderer.SignedShort", int64{-300});
    preset.Set("Renderer.SignedWord", int64{-70000});
    preset.Set("Renderer.SignedLong", int64{-5000000000});
    preset.Set("Renderer.Byte", uint64{300u});
    preset.Set("Renderer.Short", uint64{60000u});
    preset.Set("Renderer.Word", uint64{4000000000u});
    preset.Set("Renderer.Long", uint64{0xF000000000000001u});
    preset.Set("Renderer.Layers", uint64{0b1010u});
    preset.Set("Renderer.Scale", 0.25);
    preset.Set("Renderer.Weights", OceanPresetNumberArray{1.0, -2.0, 0.5});
    preset.Set("Renderer.DeepWaterDepthOfTheRasterCapture", 12.5);
    preset.Set("Renderer.Tint", OceanPresetNumberArray{0.25, 0.5, 0.75, 1.0});
    preset.Set("Renderer.Asset", std::string("01234567-89ab-cdef-0123-456789abcdef"));
    preset.Set("Renderer.ClearedAsset", std::string());
    preset.Set("Renderer.KeptAsset", std::string("not an asset id"));
    preset.Set("Renderer.Label", std::string("Harbor"));
    const GUID filled(String("ffeeddccbbaa99887766554433221100"));

    EveryPresetFieldKind expected;
    ResetEveryPresetFieldKind(expected, filled);
    expected.Flag = true;
    expected.SignedByte = -5;
    expected.SignedShort = -300;
    expected.SignedWord = -70000;
    expected.SignedLong = -5000000000;
    expected.Byte = 44u;
    expected.Short = 60000u;
    expected.Word = 4000000000u;
    expected.Long = 0xF000000000000001u;
    expected.Layers = Rendering::RenderLayerMask{0b1010u};
    expected.Scale = 0.25f;
    expected.Weights[0] = 1.0f;
    expected.Weights[1] = -2.0f;
    expected.Weights[2] = 0.5f;
    expected.DeepWaterDepthOfTheRasterCapture = 12.5;
    expected.Tint = ColorLinear(0.25f, 0.5f, 0.75f, 1.0f);
    expected.Asset = GUID(String("0123456789abcdef0123456789abcdef"));
    expected.ClearedAsset = GUID::Null();
    std::memcpy(expected.Label, "Harbor", 6u);
    constexpr uint32 kWrittenFields = 17u;

    EveryPresetFieldKind written;
    ResetEveryPresetFieldKind(written, filled);
    EXPECT_EQ(preset.Apply("Renderer", kComponentType, &written, sizeof(written), {}), kWrittenFields);
    EXPECT_EQ(BytesOf(written), BytesOf(expected));

    const std::filesystem::path path = std::filesystem::temp_directory_path() /
                                       ("ocean-preset-field-kinds-" + GUID::Generate().ToString() + ".oceanpreset");
    ASSERT_TRUE(preset.SaveJson(path));
    std::string text;
    const bool read = ReadFileTextShared(path, text);
    std::filesystem::remove(path);
    ASSERT_TRUE(read);
    OceanPresetAsset loaded;
    ASSERT_TRUE(loaded.ParseJson(text));
    EveryPresetFieldKind reloaded;
    ResetEveryPresetFieldKind(reloaded, filled);
    EXPECT_EQ(loaded.Apply("Renderer", kComponentType, &reloaded, sizeof(reloaded), {}), kWrittenFields);
    EXPECT_EQ(BytesOf(reloaded), BytesOf(expected));
}

// Apply asks for no heap memory, also for a preset path longer than a small string holds inline and for an asset id.
TEST_F(OceanPresetOverrideTests, ApplyAsksForNoHeapMemory)
{
    RegisterEveryPresetFieldKind(kComponentType);
    OceanPresetAsset preset;
    preset.Set("Renderer.DeepWaterDepthOfTheRasterCapture", 12.5);
    preset.Set("Renderer.Asset", std::string("01234567-89ab-cdef-0123-456789abcdef"));
    EveryPresetFieldKind fields;
    ResetEveryPresetFieldKind(fields, GUID::Null());
    constexpr uint32 kCalls = 8u;
    uint32 applied = 0u;
    uint64 heapRequests = 0u;
    {
        const Memory::AllocationCountScope scope(Memory::CountWindow::ThisThread);
        for (uint32 call = 0u; call < kCalls; ++call)
            applied += preset.Apply("Renderer", kComponentType, &fields, sizeof(fields), {});
        heapRequests = scope.Count();
    }
    EXPECT_EQ(applied, 2u * kCalls);
    EXPECT_EQ(fields.Asset, GUID(String("0123456789abcdef0123456789abcdef")));

    RecordProperty("HeapRequestsOfTheApplyCalls", static_cast<int>(heapRequests));
    if (!Memory::Testing::kEngineAllocationsCounted)
        GTEST_SKIP() << Memory::Testing::kEngineAllocationsNotCounted;
    EXPECT_EQ(heapRequests, 0u);
}

TEST(OceanPresetOverridesOfTests, ReadsTheBindingInPlace)
{
    ECS::World world;
    const ECS::EntityHandle bound = world.CreateEntity();
    Components::OceanPresetBinding binding{};
    binding.Overrides[3].FieldIdentifier = HashStringId("Renderer.LodCount");
    world.AddComponentImmediate(bound, binding);

    const std::span<const Components::OceanPresetOverride> overrides = PresetOverridesOf(world, bound);
    EXPECT_EQ(overrides.data(), world.GetComponent<Components::OceanPresetBinding>(bound)->Overrides);
    ASSERT_EQ(overrides.size(), Components::kOceanPresetOverrideCapacity);
    EXPECT_EQ(overrides[3].FieldIdentifier, HashStringId("Renderer.LodCount"));
    EXPECT_TRUE(PresetOverridesOf(world, world.CreateEntity()).empty());
}

TEST(OceanPresetOverrideValidatorTests, UnknownOverrideIsReportedOnceWhenItsBindingIsWritten)
{
    ECS::World world;
    const ECS::EntityHandle entity = world.CreateEntity();
    Components::OceanPresetBinding binding{};
    binding.Overrides[0].FieldIdentifier = HashStringId("Surface.FoamRoughness");
    binding.Overrides[7].FieldIdentifier = HashStringId("Surface.RemovedField");
    world.AddComponentImmediate(entity, binding);
    const StringId unstamped = HashStringId("Surface.AnotherRemovedField");

    std::vector<std::string> lines;
    TestLog::ScopedEngineLogCapture capture(&lines, Logger::LogLevel::Warning);
    OceanPresetOverrideValidator validator;
    validator.Validate(world);
    Logger::Log::Flush();
    ASSERT_EQ(lines.size(), 1u);
    EXPECT_NE(lines[0].find("entity " + entity.ToString() + ":"), std::string::npos) << lines[0];
    EXPECT_NE(lines[0].find(std::format("OceanPresetBinding.Overrides7.FieldIdentifier = {}",
                                        HashStringId("Surface.RemovedField"))),
              std::string::npos)
        << lines[0];

    // A write that takes no write grant leaves the column unchanged to the validator,
    // so the next run reads no binding.
    const_cast<Components::OceanPresetBinding*>(world.GetComponent<Components::OceanPresetBinding>(entity))
        ->Overrides[8]
        .FieldIdentifier = unstamped;
    validator.Validate(world);
    Logger::Log::Flush();
    EXPECT_EQ(lines.size(), 1u);

    // A granted write re-reads the binding: the new identity is reported, the one
    // already reported is not.
    world.Query<ECS::Write<Components::OceanPresetBinding>>().Each(
        [](Components::OceanPresetBinding& written)
        {
            written.Overrides[8].FieldIdentifier = unstamped;
        });
    validator.Validate(world);
    Logger::Log::Flush();
    ASSERT_EQ(lines.size(), 2u);
    EXPECT_NE(lines[1].find(std::format("OceanPresetBinding.Overrides8.FieldIdentifier = {}", unstamped)),
              std::string::npos)
        << lines[1];
}

// A preset save puts a new file in place of the old one and never writes into it, so a save that fails keeps the old
// preset whole: a hard link to the old file keeps its bytes. The file takes the LF line ends of the text assets.
TEST(OceanPresetSaveTests, ASaveReplacesTheFileAndDoesNotWriteIntoIt)
{
    const std::filesystem::path folder =
        std::filesystem::temp_directory_path() / ("ocean-preset-replace-" + GUID::Generate().ToString());
    std::filesystem::create_directories(folder);
    const std::filesystem::path path = folder / "Harbor.oceanpreset";
    std::ofstream(path, std::ios::binary) << "old preset";
    std::filesystem::create_hard_link(path, folder / "Harbor.link");

    ASSERT_TRUE(OceanPresetAsset{}.SaveJson(path));

    std::string linked;
    ASSERT_TRUE(ReadFileTextShared(folder / "Harbor.link", linked));
    EXPECT_EQ(linked, "old preset");
    std::string text;
    ASSERT_TRUE(ReadFileTextShared(path, text));
    EXPECT_EQ(text.find('\r'), std::string::npos);
    OceanPresetAsset loaded;
    EXPECT_TRUE(loaded.ParseJson(text));
    std::error_code ec;
    std::filesystem::remove_all(folder, ec);
}
} // namespace
} // namespace GameEngine::Ocean

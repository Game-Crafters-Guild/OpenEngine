// The cook usage a texture is cooked with (assets.texture.usage), whatever slot binds first. The
// entry point is DeclareTextureClassification: it widens by a slot bind's rule, needs no GPU device
// and stores the tag. A material bind records it for the session only.

#include "../Source/Assets/AssetMetaReadCounts.h"
#include "../Source/Assets/TextureAssetLoadPlan.h"
#include "Assets/AssetLoadStep.h"
#include "Assets/AssetManager.h"
#include "Assets/TextureAsset.h"
#include "Assets/TextureCook.h"
#include "Assets/TextureCookActivity.h"
#include "Core/Application.h"
#include "Core/Engine.h"
#include "Engine/Build/TexturePackageCook.h"
#include "Engine/Rendering/TextureService.h"
#include "EngineLogCapture.h"
#include "Logger/LogSink.h"
#include "TestTempDir.h"

#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <functional>
#include <gtest/gtest.h>
#include <iterator>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

using namespace GameEngine;

namespace
{
namespace fs = std::filesystem;

// Raises a flag when a line containing the needle is logged, so a test can act at a moment only
// the log marks, such as a cook that has started.
class LogLineFlagSink final : public Logger::LogSink
{
  public:
    LogLineFlagSink(std::atomic<bool>* flag, std::string needle) : m_Flag(flag), m_Needle(std::move(needle)) {}

    void Write(const Logger::LogMessage& message) override
    {
        if (std::string_view(message.Message).find(m_Needle) != std::string_view::npos)
            m_Flag->store(true);
    }
    void Flush() override {}
    bool ShouldLog(Logger::LogLevel) const override { return true; }
    std::string GetName() const override { return "LogLineFlagSink"; }

  private:
    std::atomic<bool>* m_Flag;
    std::string m_Needle;
};

class TextureCookUsageTag : public testing::Test
{
  protected:
    inline static fs::path s_Workspace;
    Engine::Renderer::TextureService m_Textures;
    TextureGpuTranscodeTarget m_PreviousTranscodeTarget = TextureAsset::GetGpuTranscodeTarget();

    void TearDown() override { TextureAsset::SetGpuTranscodeTarget(m_PreviousTranscodeTarget); }

    static void SetUpTestSuite()
    {
        // The canonical temp root: the engine resolves the workspace root, and the registry
        // stores meta values only for asset paths spelled under that resolved root.
        s_Workspace = TestUtils::MakeUniqueTempDirectory("ge-cook-usage-tag");
        fs::create_directories(s_Workspace / "Assets");
        auto& engine = EngineCore::GetInstance();
        ScriptsConfig scripts;
        scripts.disableClr = true;
        scripts.enableHotReload = false;
        scripts.enableAsyncHotReload = false;
        scripts.enableAutoProjectGeneration = false;
        engine.SetScriptsConfig(scripts);
        ApplicationConfig config;
        config.WorkspaceDirectory = s_Workspace.string();
        config.EnableEditor = false;
        ASSERT_TRUE(engine.Initialize(config));
    }

    static void TearDownTestSuite()
    {
        EngineCore::GetInstance().Shutdown();
        std::error_code error;
        fs::remove_all(s_Workspace, error);
    }

    static AssetManager& Assets() { return EngineCore::GetInstance().GetAssetManager(); }

    // A fresh square RGBA source in the project with no usage tag: R, G and B differ per texel,
    // as they do in an occlusion-roughness-metallic map.
    static fs::path WriteTexture(GUID& guid, uint32 size = 4)
    {
        std::vector<uint8> texels;
        texels.reserve(size_t(size) * size * 4);
        for (uint32 y = 0; y < size; ++y)
            for (uint32 x = 0; x < size; ++x)
                texels.insert(texels.end(), {uint8(x * 7 + y * 3), uint8(x ^ y), uint8((x * y) >> 5), uint8(255)});
        return WriteTga(guid, size, texels);
    }

    // A fresh square source in the project with no usage tag, from `size` x `size` RGBA texels.
    static fs::path WriteTga(GUID& guid, uint32 size, const std::vector<uint8>& texels)
    {
        const fs::path path = s_Workspace / "Assets" / (GUID::Generate().ToString() + ".tga");
        std::vector<uint8> bytes(18, 0);
        bytes[2] = 2;
        bytes[12] = uint8(size & 0xff);
        bytes[13] = uint8(size >> 8);
        bytes[14] = uint8(size & 0xff);
        bytes[15] = uint8(size >> 8);
        bytes[16] = 32;
        bytes[17] = 0x28;
        bytes.reserve(bytes.size() + texels.size());
        for (size_t i = 0; i + 3 < texels.size(); i += 4)
            bytes.insert(bytes.end(), {texels[i + 2], texels[i + 1], texels[i], texels[i + 3]});
        std::ofstream(path, std::ios::binary)
            .write(reinterpret_cast<const char*>(bytes.data()), std::streamsize(bytes.size()));
        const auto registered = Assets().GetRegistry().RegisterAssetByPath(path);
        guid = registered.IsOk() ? registered.Value() : GUID::Null();
        return path;
    }

    void Bind(const GUID& texture, const char* slot)
    {
        const TextureCookUsage usage = TextureCookUsageForMaterialSlot(HashStringId(slot));
        m_Textures.DeclareTextureClassification(
            texture, IsLinearTextureUsage(usage) ? TextureColorSpace::Linear : TextureColorSpace::Unknown,
            usage);
    }

    // The value of `key` that the cook and the upload apply: recorded for the session or stored.
    static std::string Applied(const fs::path& path, const char* key = kTextureUsageMetaKey)
    {
        std::string value;
        Assets().GetRegistry().TryGetSessionOrStoredMetaValue(path, key, value);
        return value;
    }

    // The value of `key` in the project's asset database.
    static std::string Stored(const fs::path& path, const char* key)
    {
        std::string value;
        Assets().GetRegistry().TryGetMetaValue(path, key, value);
        return value;
    }

    // What the import cook encodes the texture to under its stored settings, on a device and
    // build that can block-compress.
    static TextureCookOutput CookOutput(const fs::path& path)
    {
        TextureCookInputs inputs;
        std::string error;
        EXPECT_TRUE(ResolveTextureCookInputs(".tga", [&](const char* key, std::string& value) {
            return Assets().GetRegistry().TryGetSessionOrStoredMetaValue(path, key, value);
        }, inputs, error)) << error;
        return ResolveTextureCookOutput(inputs.Settings, false, true, true);
    }

    static TextureFormat ResidentFormat(const SharedPtr<Asset>& asset)
    {
        const auto* texture = dynamic_cast<const TextureAsset*>(asset.get());
        return texture ? texture->GetFormat() : TextureFormat::Unknown;
    }

    static bool PumpUntil(const std::function<bool()>& done)
    {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
        while (!done())
        {
            if (std::chrono::steady_clock::now() > deadline)
                return false;
            Assets().Update();
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        return true;
    }

    // The cook plan a load's steps (TextureAsset::NextLoadStep) hand the texture's decode, with each read they
    // name done here: the payload from the disk and every other file absent, so the steps take the source's
    // bytes and key the plan by them. Nullopt when the steps leave the plan to the decode.
    static std::optional<ResolvedTextureCookPlan> PlanTheStepsHandTheDecode(const GUID& texture)
    {
        AssetMetadata metadata;
        if (!Assets().GetRegistry().TryGetAssetMetadata(texture, metadata))
        {
            ADD_FAILURE() << "the texture is not registered";
            return std::nullopt;
        }
        AssetLoadState state;
        for (size_t batch = 0; batch <= kMaxBatchesPerLoad; ++batch)
        {
            const AssetLoadStep step = TextureAsset::NextLoadStep(metadata, state, Assets().GetRegistry());
            if (!step.NamesReads())
            {
                const auto* plan = std::any_cast<ResolvedTextureCookPlan>(&state.Plan);
                return plan ? std::optional<ResolvedTextureCookPlan>(*plan) : std::nullopt;
            }
            if (step.ReadAsset)
            {
                std::ifstream file(metadata.Path.OnDisk(), std::ios::binary);
                const std::vector<uint8> bytes{std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
                state.AssetBytes = ByteBuffer::CopyOf(bytes);
            }
            state.Files.clear();
            for (size_t i = 0; i < step.Files.size(); ++i)
                state.Files.push_back({.Status = FileSystem::FileReadStatus::Absent});
        }
        ADD_FAILURE() << "the steps named more batches than a load reads";
        return std::nullopt;
    }
};

// The game's defect: an occlusion-roughness-metallic map bound to aoMap and metallicRoughnessMap
// cooked to single-channel BC4 whenever the aoMap bind ran first.
TEST_F(TextureCookUsageTag, OneTextureOnOcclusionAndMetallicRoughnessSlotsCooksPackedInEitherOrder)
{
    const char* orders[2][2] = {{"aoMap", "metallicRoughnessMap"}, {"metallicRoughnessMap", "aoMap"}};
    for (const auto& order : orders)
    {
        SCOPED_TRACE(std::string(order[0]) + " first");
        GUID texture;
        const fs::path path = WriteTexture(texture);
        ASSERT_FALSE(texture.IsNull());
        Bind(texture, order[0]);
        Bind(texture, order[1]);
        EXPECT_EQ(Applied(path), "packed");
        EXPECT_EQ(CookOutput(path), TextureCookOutput::BC7);
    }
}

// What the export stages for a texture that no exported material binds, such as a terrain
// library or ocean texture: it reads only the stored settings.
static AssetDatabase::AssetRecord StagedForExport(const GUID& texture, const fs::path& path)
{
    AssetManifestEntry entry;
    entry.guid = texture;
    entry.type = AssetType::Texture;
    entry.sourcePath = path;
    AssetDatabase::AssetRecord record;
    StageTextureImportMetadata(EngineCore::GetInstance().GetAssetManager().GetRegistry(), entry,
                               PackagedTextureBinding{}, record);
    return record;
}

// A declaration (terrain library, ocean) is the only source of these textures' classification,
// and the export reads no declaration: the declaration stores it, and the export stages it.
TEST_F(TextureCookUsageTag, ADeclaredClassificationIsStoredAndReachesTheExport)
{
    GUID texture;
    const fs::path path = WriteTexture(texture);
    ASSERT_FALSE(texture.IsNull());
    ASSERT_EQ(Stored(path, kTextureUsageMetaKey), "");
    m_Textures.DeclareTextureClassification(texture, TextureColorSpace::Linear, TextureCookUsage::Normal);
    EXPECT_EQ(Stored(path, kTextureUsageMetaKey), "normal");
    EXPECT_EQ(Stored(path, kTextureColorSpaceMetaKey), "linear");
    const AssetDatabase::AssetRecord staged = StagedForExport(texture, path);
    EXPECT_EQ(staged.kv.contains(kTextureUsageMetaKey) ? staged.kv.at(kTextureUsageMetaKey) : "", "normal");
    EXPECT_EQ(staged.kv.contains(kTextureColorSpaceMetaKey) ? staged.kv.at(kTextureColorSpaceMetaKey) : "",
              "linear");
}

// A system can declare its textures on every frame. When the stored tags serve the declaration,
// a repeat reads only those two tags and takes no session lock, also while the session holds values.
TEST_F(TextureCookUsageTag, ARepeatedDeclarationReadsOnlyTheTwoStoredTags)
{
#if GE_DEBUG_INSTRUMENTATION
    GUID texture;
    const fs::path path = WriteTexture(texture);
    GUID boundTexture;
    WriteTexture(boundTexture);
    ASSERT_FALSE(texture.IsNull());
    ASSERT_FALSE(boundTexture.IsNull());
    auto& registry = Assets().GetRegistry();
    registry.SetSessionMetaValue(boundTexture, kTextureUsageMetaKey, "packed");
    m_Textures.DeclareTextureClassification(texture, TextureColorSpace::Linear, TextureCookUsage::Normal);
    ASSERT_EQ(Stored(path, kTextureUsageMetaKey), "normal");
    for (const int repeat : {2, 3})
    {
        SCOPED_TRACE("declaration " + std::to_string(repeat));
        AssetMetaReadCounts counts;
        SetAssetMetaReadCountsForTest(&counts);
        m_Textures.DeclareTextureClassification(texture, TextureColorSpace::Linear, TextureCookUsage::Normal);
        SetAssetMetaReadCountsForTest(nullptr);
        EXPECT_EQ(counts.StoredLookups, 2u);
        EXPECT_EQ(counts.PathLookups, 0u);
        EXPECT_EQ(counts.SessionLockTakes, 0u);
    }
#else
    GTEST_SKIP() << "The asset registry counts its meta-value reads only when GE_DEBUG_INSTRUMENTATION is 1 "
                    "(Debug, DebugFast).";
#endif
}

// A texture that a material bind and a declaration both classify. A declaration that writes stores
// the value that applies, so the bind's wider usage is not lost. A repeat that the stored tags
// serve writes nothing, and the bind's value still applies for the session.
TEST_F(TextureCookUsageTag, ADeclarationThatWritesStoresTheUsageThatApplies)
{
    for (const bool bindFirst : {true, false})
    {
        SCOPED_TRACE(bindFirst ? "bind first" : "declaration first");
        GUID texture;
        const fs::path path = WriteTexture(texture);
        ASSERT_FALSE(texture.IsNull());
        auto& registry = Assets().GetRegistry();
        if (bindFirst)
        {
            registry.SetSessionMetaValue(texture, kTextureUsageMetaKey, "packed");
            registry.SetSessionMetaValue(texture, kTextureColorSpaceMetaKey, "linear");
        }
        m_Textures.DeclareTextureClassification(texture, TextureColorSpace::Linear, TextureCookUsage::Mask);
        if (!bindFirst)
        {
            EXPECT_EQ(Stored(path, kTextureUsageMetaKey), "mask");
            registry.SetSessionMetaValue(texture, kTextureUsageMetaKey, "packed");
            m_Textures.DeclareTextureClassification(texture, TextureColorSpace::Linear, TextureCookUsage::Mask);
        }
        EXPECT_EQ(Applied(path), "packed");
        EXPECT_EQ(Stored(path, kTextureUsageMetaKey), bindFirst ? "packed" : "mask");
        EXPECT_EQ(Stored(path, kTextureColorSpaceMetaKey), "linear");
    }
}

// A person's choice stored after a bind replaces the value the bind recorded at once, and the
// next declaration starts from that choice.
TEST_F(TextureCookUsageTag, AChoiceStoredAfterABindWinsOverTheBindsValue)
{
    GUID texture;
    const fs::path path = WriteTexture(texture);
    ASSERT_FALSE(texture.IsNull());
    Assets().GetRegistry().SetSessionMetaValue(texture, kTextureUsageMetaKey, "mask");
    Assets().GetRegistry().SetSessionMetaValue(texture, kTextureColorSpaceMetaKey, "linear");
    ASSERT_EQ(Applied(path), "mask");
    ASSERT_EQ(Applied(path, kTextureColorSpaceMetaKey), "linear");
    ASSERT_EQ(Stored(path, kTextureUsageMetaKey), "");
    ASSERT_TRUE(Assets().GetRegistry().SetMetaValue(path, kTextureUsageMetaKey, "color"));
    ASSERT_TRUE(Assets().GetRegistry().SetMetaValue(path, kTextureColorSpaceMetaKey, "srgb"));
    EXPECT_EQ(Applied(path), "color");
    EXPECT_EQ(Applied(path, kTextureColorSpaceMetaKey), "srgb");
    Bind(texture, "aoMap");
    EXPECT_EQ(Applied(path), "color");
    EXPECT_EQ(Applied(path, kTextureColorSpaceMetaKey), "srgb");
}

// A load's steps resolve the cook plan without the disk, from the value the load applies: a value a bind recorded
// for the session wins over the stored one, as it does for the decode and the load's caller.
TEST_F(TextureCookUsageTag, ALoadsStepsPlanTheCookWithTheSessionValueOverTheStoredOne)
{
    GUID texture;
    const fs::path path = WriteTexture(texture, 8);
    ASSERT_FALSE(texture.IsNull());
    auto& registry = Assets().GetRegistry();
    ASSERT_TRUE(registry.SetMetaValue(path, kTextureUsageMetaKey, "mask"));
    registry.SetSessionMetaValue(texture, kTextureUsageMetaKey, "packed");
    ASSERT_EQ(Stored(path, kTextureUsageMetaKey), "mask");
    ASSERT_EQ(Applied(path), "packed");

    const std::optional<ResolvedTextureCookPlan> plan = PlanTheStepsHandTheDecode(texture);
    ASSERT_TRUE(plan.has_value()) << "the steps left the plan to the decode";
    EXPECT_EQ(plan->Plan.Inputs.Settings.Usage, TextureCookUsage::Packed)
        << "usage " << static_cast<int>(plan->Plan.Inputs.Settings.Usage);
}

// While the session holds values, a path the registry holds no GUID for may name a value only its links on the
// disk can give. A load step's lookup does not reach the disk: it reports the value unknown, and the step leaves
// the plan to the decode (FirstTextureLoadStep).
TEST_F(TextureCookUsageTag, AStepsLookupOfAPathWithNoGuidIsUnknownWhileTheSessionHoldsValues)
{
    GUID texture;
    WriteTexture(texture);
    ASSERT_FALSE(texture.IsNull());
    auto& registry = Assets().GetRegistry();
    registry.SetSessionMetaValue(texture, kTextureUsageMetaKey, "packed");
    const fs::path unregistered = s_Workspace / "Assets" / (GUID::Generate().ToString() + ".tga");
    ASSERT_TRUE(registry.GetAssetGUID(unregistered).IsNull());

    const TextureMetaLookup step{registry, /*WithoutDisk=*/true};
    std::string value;
    EXPECT_FALSE(step.Read(unregistered, kTextureUsageMetaKey, value));
    EXPECT_TRUE(step.Unknown);
}

// A widened tag changes the cook key, so the texture already loaded under the narrow tag has to
// be decoded again; the bind asks the asset manager for that reload. The reload stays in flight
// until an Update adopts it, and none runs between the bind and the check.
TEST_F(TextureCookUsageTag, WideningATagReloadsTheLoadedTexture)
{
    GUID texture;
    const fs::path path = WriteTexture(texture);
    ASSERT_FALSE(texture.IsNull());
    Bind(texture, "aoMap");
    ASSERT_EQ(Applied(path), "mask");
    const AssetLoadHandle load = Assets().LoadAsset(texture, [](Result<SharedPtr<Asset>, AssetError>) {});
    ASSERT_TRUE(PumpUntil([&] { return load.IsComplete(); }));
    const SharedPtr<Asset> loaded = load.GetResult();
    ASSERT_NE(loaded, nullptr);
    ASSERT_FALSE(Assets().IsReloadInFlight(texture));

    Bind(texture, "metallicRoughnessMap");
    EXPECT_EQ(Applied(path), "packed");
    EXPECT_TRUE(Assets().IsReloadInFlight(texture));
}

// Changing a cooked texture's type in the texture inspector writes the usage and asks for a
// recook (TextureInspector's WriteTextureCookMeta): the next load cooks under the new usage. A
// normal map gets its variance companion and a colour texture has none, in both directions.
TEST_F(TextureCookUsageTag, ChangingATexturesTypeRecooksItWithAndWithoutTheVarianceCompanion)
{
    if (!IsTextureCookEncoderAvailable())
        GTEST_SKIP() << "BC encoder unavailable";
    TextureAsset::SetGpuTranscodeTarget(TextureGpuTranscodeTarget::BC7);
    constexpr uint32 kSize = 16;
    std::vector<uint8> checker;
    for (uint32 y = 0; y < kSize; ++y)
        for (uint32 x = 0; x < kSize; ++x)
            checker.insert(checker.end(), {uint8(128), uint8(((x + y) & 1u) ? 64 : 191), uint8(238), uint8(255)});
    GUID texture;
    const fs::path path = WriteTga(texture, kSize, checker);
    ASSERT_FALSE(texture.IsNull());
    const auto setType = [this, &path, &texture](const char* usage) {
        ASSERT_TRUE(Assets().GetRegistry().SetMetaValue(path, kTextureUsageMetaKey, usage));
        m_Textures.RequestRecook(texture, AssetLoadPriority::High);
    };
    const auto companionOf = [](const SharedPtr<Asset>& asset) {
        const auto* cooked = dynamic_cast<const TextureAsset*>(asset.get());
        return cooked ? cooked->GetNormalVarianceCompanion() : nullptr;
    };
    ASSERT_TRUE(Assets().GetRegistry().SetMetaValue(path, kTextureUsageMetaKey, "color"));
    const AssetLoadHandle load = Assets().LoadAsset(texture, [](Result<SharedPtr<Asset>, AssetError>) {});
    ASSERT_TRUE(PumpUntil([&] { return load.IsComplete(); }));
    const SharedPtr<Asset> loaded = load.GetResult();
    ASSERT_NE(loaded, nullptr);
    ASSERT_EQ(companionOf(loaded), nullptr) << "a colour cook has no variance companion";

    setType("normal");
    EXPECT_TRUE(PumpUntil([&] { return ResidentFormat(loaded) == TextureFormat::BC5 && companionOf(loaded) != nullptr; }))
        << "after the change to a normal map, the cook must write the variance companion";

    setType("color");
    EXPECT_TRUE(PumpUntil([&] { return ResidentFormat(loaded) == TextureFormat::BC7 && companionOf(loaded) == nullptr; }))
        << "after the change back to colour, the companion must be gone";
}

// A second bind of the session can ask for a reload under settings that the first load already read. The cooked
// artifact is then the one that the texture holds: it keeps its payload, and nothing uploads it again.
TEST_F(TextureCookUsageTag, AReloadThatEndsAtTheArtifactTheTextureHoldsKeepsItsPayload)
{
    if (!IsTextureCookEncoderAvailable())
        GTEST_SKIP() << "BC encoder unavailable";
    TextureAsset::SetGpuTranscodeTarget(TextureGpuTranscodeTarget::BC7);
    GUID texture;
    const fs::path path = WriteTexture(texture, 16);
    ASSERT_FALSE(texture.IsNull());
    ASSERT_TRUE(Assets().GetRegistry().SetMetaValue(path, kTextureUsageMetaKey, "packed"));
    const AssetLoadHandle load = Assets().LoadAsset(texture, [](Result<SharedPtr<Asset>, AssetError>) {});
    ASSERT_TRUE(PumpUntil([&] { return load.IsComplete(); }));
    const auto loaded = std::dynamic_pointer_cast<TextureAsset>(load.GetResult());
    ASSERT_NE(loaded, nullptr);
    ASSERT_EQ(loaded->GetFormat(), TextureFormat::BC7);

    size_t reloads = 0;
    size_t unchanged = 0;
    AssetEventDispatcher& events = Assets().GetEventDispatcher();
    const auto callback = events.AddCallback(
        [&](const AssetEvent& event)
        {
            if (event.AssetGuid != texture)
                return;
            reloads += event.EventType == AssetEventType::AssetReloaded ? 1 : 0;
            unchanged += event.EventType == AssetEventType::AssetReloadUnchanged ? 1 : 0;
        });
    const void* const payload = loaded->GetPixelData();
    m_Textures.RequestRecook(texture, AssetLoadPriority::High);
    EXPECT_TRUE(PumpUntil([&] { return !Assets().IsReloadInFlight(texture); }));
    EXPECT_EQ(loaded->GetPixelData(), payload) << "the reload decoded the artifact that the texture holds";
    EXPECT_EQ(reloads, 0u);
    EXPECT_EQ(unchanged, 1u);

    ASSERT_TRUE(Assets().GetRegistry().SetMetaValue(path, kTextureUsageMetaKey, "mask"));
    m_Textures.RequestRecook(texture, AssetLoadPriority::High);
    EXPECT_TRUE(PumpUntil([&] { return !Assets().IsReloadInFlight(texture); }));
    EXPECT_EQ(loaded->GetFormat(), TextureFormat::BC4);
    EXPECT_EQ(reloads, 1u);
    events.RemoveCallback(callback);
}

// A colour texture a data slot also binds: no one cooked artefact serves both, so the tag the
// texture carries stays, whether a bind or the texture inspector wrote it, and the conflict is
// reported once however often it is bound again.
TEST_F(TextureCookUsageTag, ColourTagAndDataSlotKeepTheTagAndWarnOnce)
{
    GUID texture;
    const fs::path path = WriteTexture(texture);
    ASSERT_FALSE(texture.IsNull());
    ASSERT_TRUE(Assets().GetRegistry().SetMetaValue(path, kTextureUsageMetaKey, "color"));

    std::vector<std::string> lines;
    {
        TestLog::ScopedEngineLogCapture capture(&lines, Logger::LogLevel::Warning);
        Logger::Log::Warning("TextureCookUsageTag log-capture self test");
        Bind(texture, "metallicRoughnessMap");
        Bind(texture, "metallicRoughnessMap");
        Bind(texture, "aoMap");
        Logger::Log::Flush();
    }
    ASSERT_EQ(TestLog::CountLinesContaining(lines, "log-capture self test"), 1u);
    EXPECT_EQ(Applied(path), "color");
    EXPECT_EQ(TestLog::CountLinesContaining(lines, path.filename().string()), 1u);
    const std::string warning = TestLog::FirstLineContaining(lines, path.filename().string());
    EXPECT_NE(warning.find("'color'"), std::string::npos) << warning;
    EXPECT_NE(warning.find("'packed'"), std::string::npos) << warning;
    EXPECT_NE(warning.find("texture inspector"), std::string::npos) << warning;
}

// A texture's first load cooks under the usage the texture has when that cook starts. A bind
// that tags the texture while the cook runs (a second material binding it as a scene loads)
// re-cooks it once the load lands, instead of leaving the untagged cook resident. The source is
// large enough that its cook is still running when the bind lands; a missed window fails the
// test rather than passing it.
TEST_F(TextureCookUsageTag, ATagWrittenWhileTheFirstLoadCooksReachesTheLoadedTexture)
{
    if (!IsTextureCookEncoderAvailable())
        GTEST_SKIP() << "BC encoder unavailable";
    TextureAsset::SetGpuTranscodeTarget(TextureGpuTranscodeTarget::BC7);
    GUID texture;
    const fs::path path = WriteTexture(texture, 2048);
    ASSERT_FALSE(texture.IsNull());
    ASSERT_EQ(Applied(path), "");

    AssetLoadHandle load;
    {
        std::vector<std::string> lines;
        TestLog::ScopedEngineLogCapture capture(&lines);
        std::atomic<bool> cookStarted{false};
        Logger::Log::AddSink(
            std::make_unique<LogLineFlagSink>(&cookStarted, path.stem().string() + " -> Uncompressed started"));
        load = Assets().LoadAsset(texture, [](Result<SharedPtr<Asset>, AssetError>) {});
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
        while (!cookStarted.load() && !load.IsComplete() && std::chrono::steady_clock::now() < deadline)
        {
            Logger::Log::Flush();
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        ASSERT_TRUE(cookStarted.load()) << "the first load's cook start was never logged";
        ASSERT_FALSE(load.IsComplete()) << "the first load finished before the bind; the window was missed";
        Bind(texture, "aoMap");
        ASSERT_EQ(Applied(path), "mask");
    }
    ASSERT_TRUE(PumpUntil([&] { return load.IsComplete(); }));
    const SharedPtr<Asset> loaded = load.GetResult();
    ASSERT_NE(loaded, nullptr);
    EXPECT_TRUE(PumpUntil([&] { return ResidentFormat(loaded) == TextureFormat::BC4; }))
        << "resident format " << static_cast<int>(ResidentFormat(loaded)) << ", usage " << Applied(path);
}

// A first load's cook on a miss is reported while it runs, by texture, and not once the cooked
// payload has loaded: the editor's "Preparing N textures" status and a texture inspector waiting
// on the load read it. The 2048 source keeps the cook running long enough to be seen.
TEST_F(TextureCookUsageTag, AFirstLoadsCookIsReportedWhileItRunsAndNotAfter)
{
    if (!IsTextureCookEncoderAvailable())
        GTEST_SKIP() << "BC encoder unavailable";
    TextureAsset::SetGpuTranscodeTarget(TextureGpuTranscodeTarget::BC7);
    GUID texture;
    const fs::path path = WriteTexture(texture, 2048);
    ASSERT_FALSE(texture.IsNull());
    const TextureCookActivity& activity = Assets().GetTextureCookActivity();
    ASSERT_EQ(activity.CookingCount(), 0u);

    std::atomic<bool> cookStarted{false};
    std::vector<std::string> lines;
    TestLog::ScopedEngineLogCapture capture(&lines);
    Logger::Log::AddSink(
        std::make_unique<LogLineFlagSink>(&cookStarted, path.stem().string() + " -> Uncompressed started"));
    AssetLoadHandle load = Assets().LoadAsset(texture, [](Result<SharedPtr<Asset>, AssetError>) {});
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
    while (!cookStarted.load() && !load.IsComplete() && std::chrono::steady_clock::now() < deadline)
    {
        Logger::Log::Flush();
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    ASSERT_TRUE(cookStarted.load()) << "the first load's cook start was never logged";
    ASSERT_FALSE(load.IsComplete()) << "the load finished before it was read; the window was missed";
    EXPECT_TRUE(activity.IsCooking(texture));
    EXPECT_EQ(activity.CookingCount(), 1u);

    ASSERT_TRUE(PumpUntil([&] { return load.IsComplete(); }));
    ASSERT_NE(load.GetResult(), nullptr);
    EXPECT_FALSE(activity.IsCooking(texture));
    EXPECT_EQ(activity.CookingCount(), 0u);
}

} // namespace

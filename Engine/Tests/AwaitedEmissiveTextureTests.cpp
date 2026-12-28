// An emissive map that is assigned but not resident samples black: emission multiplies its map,
// so the white an unassigned emissive slot samples would light the whole surface before the map
// arrives, and forever when it fails (Material.h, AwaitedSlotDefault).

#include <gtest/gtest.h>

#include "Assets/AssetManager.h"
#include "Assets/ModelAsset.h"
#include "Assets/TextureCook.h"
#include "Core/Application.h"
#include "Core/Engine.h"
#include "Engine/Loading/SceneLoader.h"
#include "Engine/Rendering/DDGIMaterialMapAtlas.h"
#include "Engine/Rendering/Material.h"
#include "Engine/Rendering/MaterialRegistry.h"
#include "Engine/Rendering/MaterialSystem.h"
#include "Engine/Rendering/RenderServices.h"
#include "Engine/Rendering/TextureService.h"
#include "Jobs/HeldWorkers.h"
#include "Memory/AllocationCountScope.h"
#include "Rendering/Core/Device.h"
#include "Rendering/Materials/MaterialDocument.h"
#include "Rendering/Materials/Shader/ShaderComposer.h"
#include "SceneLoadTracker/SceneLoadTracker.h"
#include "SharedHeadlessDevice.h"
#include "TestTempDir.h"
#include "Types/Fnv1a.h"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

using namespace GameEngine;
using namespace GameEngine::Engine::Renderer;
using namespace GameEngine::Rendering;

namespace
{

// A 1x1 RGBA PNG, (200, 120, 40, 255).
constexpr uint8 kOnePixelPng[] = {
    0x89, 0x50, 0x4e, 0x47, 0x0d, 0x0a, 0x1a, 0x0a, 0x00, 0x00, 0x00, 0x0d, 0x49, 0x48, 0x44, 0x52, 0x00, 0x00,
    0x00, 0x01, 0x00, 0x00, 0x00, 0x01, 0x08, 0x06, 0x00, 0x00, 0x00, 0x1f, 0x15, 0xc4, 0x89, 0x00, 0x00, 0x00,
    0x0d, 0x49, 0x44, 0x41, 0x54, 0x78, 0x9c, 0x63, 0x38, 0x51, 0xa1, 0xf1, 0x1f, 0x00, 0x05, 0xdc, 0x02, 0x68,
    0x88, 0x92, 0x98, 0xf1, 0x00, 0x00, 0x00, 0x00, 0x49, 0x45, 0x4e, 0x44, 0xae, 0x42, 0x60, 0x82};

constexpr StringId kEmissive = HashStringId("emissiveMap");

class AwaitedEmissiveTexture : public testing::Test
{
  protected:
    void SetUp() override
    {
        m_Device = SharedHeadlessDevice();
        if (!m_Device)
            GTEST_SKIP() << "No Vulkan device available";
        m_Services = std::make_unique<RenderServices>();
        ASSERT_TRUE(m_Services->Initialize(m_Device));
    }

    // The device is shared by the executable's tests, so it stays up.
    void TearDown() override
    {
        if (m_Services)
            m_Services->Shutdown();
    }

    Material* Register(const GUID& guid, const char* emissiveRef)
    {
        MaterialDocument doc = MaterialDocument::CreateDefaultPBR("AwaitedEmissive");
        if (emissiveRef)
            doc.textures["emissiveMap"] = emissiveRef;
        return m_Services->Materials().RegisterMaterialFromDocument(guid, doc);
    }

    TextureService& Textures() { return m_Services->Textures(); }

    IDevice* m_Device = nullptr;
    std::unique_ptr<RenderServices> m_Services;
};

// The emissive layer DDGI's map atlas records for `material` after a refresh.
float AtlasEmissiveLayer(DDGIMaterialMapAtlas& atlas, const Material& material)
{
    atlas.Refresh();
    return atlas.GetRecordForMaterialSlot(material.GetGpuSceneMaterialIndex()).EmissiveLayer;
}

namespace fs = std::filesystem;

// The editor's texture assign loads through an upload job, which needs the engine's asset
// manager and job pool: a running engine over a scratch workspace, stopped before the test ends
// so the isolation tripwire reads an idle pool.
class AwaitedEmissiveTextureUploadJob : public testing::Test
{
  protected:
    void SetUp() override
    {
        m_Device = SharedHeadlessDevice();
        if (!m_Device)
            GTEST_SKIP() << "No Vulkan device available";
        m_Workspace = TestUtils::MakeUniqueTempDirectory("ge-awaited-emissive");
        fs::create_directories(m_Workspace / "Assets");
        m_PreviousDirectory = fs::current_path();
        auto& engine = EngineCore::GetInstance();
        ScriptsConfig scripts;
        scripts.disableClr = true;
        scripts.enableHotReload = false;
        scripts.enableAsyncHotReload = false;
        scripts.enableAutoProjectGeneration = false;
        engine.SetScriptsConfig(scripts);
        ApplicationConfig config;
        config.WorkspaceDirectory = m_Workspace.string();
        config.EnableEditor = false;
        ASSERT_TRUE(engine.Initialize(config));
        m_Materials.Initialize(m_Device);
        ASSERT_TRUE(m_Textures.Initialize(m_Device, m_Materials,
                                          RendererProfile::FromCapabilities(m_Device->GetCapabilities())));
    }

    // The device is shared by the executable's tests, so it stays up.
    void TearDown() override
    {
        if (!m_Device)
            return;
        m_Device->WaitForIdle();
        m_Textures.Shutdown();
        m_Materials.Shutdown();
        EngineCore::GetInstance().Shutdown();
        fs::current_path(m_PreviousDirectory);
        std::error_code error;
        fs::remove_all(m_Workspace, error);
    }

    // A 1x1 PNG, or (`corrupt`) a file that is no PNG at all, so its decode fails.
    GUID WriteTexture(bool corrupt) const
    {
        const fs::path path = m_Workspace / "Assets" / (GUID::Generate().ToString() + ".png");
        constexpr uint8 kNotAnImage[] = {'n', 'o', 't', ' ', 'a', 'n', ' ', 'i', 'm', 'a', 'g', 'e'};
        std::ofstream stream(path, std::ios::binary);
        if (corrupt)
            stream.write(reinterpret_cast<const char*>(kNotAnImage), sizeof(kNotAnImage));
        else
            stream.write(reinterpret_cast<const char*>(kOnePixelPng), sizeof(kOnePixelPng));
        stream.close();
        auto& registry = EngineCore::GetInstance().GetAssetManager().GetRegistry();
        EXPECT_TRUE(registry.SetMetaValue(path, kTextureCompressionMetaKey, "none"));
        return registry.GetAssetGUID(path);
    }

    // Pumps the upload until the material has no bind left waiting (a landed or a failed load).
    void PumpUntilSettled(const GUID& material)
    {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
        while (!m_Textures.IsMaterialTextureBindingComplete(material) && std::chrono::steady_clock::now() < deadline)
        {
            m_Textures.FlushPendingUploads();
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        m_Textures.FlushPendingUploads();
        ASSERT_TRUE(m_Textures.IsMaterialTextureBindingComplete(material)) << "the upload job never settled";
    }

    void ExpectBindLaneThenQuietWait(const GUID& material, Material& mat, bool awaited, bool fromWorker = false)
    {
        auto& pool = EngineCore::GetInstance().GetJobSystem();
        const GUID texture = WriteTexture(/*corrupt=*/false);
        {
            Tests::HeldWorkers held(pool);
            const auto before = pool.GetStatistics();
            const auto bind = [&] { m_Textures.ScheduleMaterialTextureLoad(texture, material, kEmissive); };
            if (fromWorker)
            {
                std::thread worker(bind);
                worker.join();
            }
            else
                bind();
            const auto after = pool.GetStatistics();
            EXPECT_EQ(after.Awaited.Queued - before.Awaited.Queued, awaited ? 1u : 0u);
            EXPECT_EQ(after.Background.Queued - before.Background.Queued, awaited ? 0u : 1u);

            // The same bind can wait across many frames before the texture job publishes an upload.
            m_Textures.FlushPendingUploads();
            const Memory::AllocationCountScope allocations(Memory::CountWindow::ThisThread);
            m_Textures.FlushPendingUploads();
            EXPECT_EQ(allocations.Count(), 0u);
            EXPECT_FALSE(m_Textures.IsMaterialTextureBindingComplete(material));
        }
        PumpUntilSettled(material);
        EXPECT_TRUE(mat.GetTexture(kEmissive).IsValid());
    }

    fs::path m_Workspace;
    fs::path m_PreviousDirectory;
    IDevice* m_Device = nullptr;
    MaterialRegistry m_Materials;
    TextureService m_Textures;
};

} // namespace

// An unassigned emissive slot samples white, the identity emission multiplies; an assigned one
// whose texture is evicted for a reload samples black until the reload binds it.
TEST_F(AwaitedEmissiveTexture, AnEvictedEmissiveMapAwaitsItsReloadInBlack)
{
    const GUID matGuid = GUID::Generate();
    const GUID texGuid = GUID::Generate();
    Material* mat = Register(matGuid, nullptr);
    ASSERT_NE(mat, nullptr);
    EXPECT_EQ(mat->GetBindlessTextureIndex(kEmissive), Textures().DefaultWhiteBindlessIndex());

    mat->SetBindlessTextureIndex(kEmissive, 42u);
    Textures().TrackMaterialTextureRefForTesting(matGuid, kEmissive, texGuid);
    Textures().Evict(texGuid);

    EXPECT_EQ(mat->GetBindlessTextureIndex(kEmissive), Textures().DefaultBlackBindlessIndex());
    // The slot carries no texture of its own while it waits: consumers that read the texture (the
    // Classic bind group, the DDGI map atlas) see it as awaited, not as a texture to sample.
    EXPECT_FALSE(mat->GetTexture(kEmissive).IsValid());
    EXPECT_TRUE(mat->IsTextureAwaited(static_cast<uint32_t>(TextureSlot::kEmissive)));
}

// A document reference that resolves to no asset is an assigned map that failed: black.
TEST_F(AwaitedEmissiveTexture, AnEmissiveReferenceThatResolvesToNoAssetStaysBlack)
{
    Material* mat = Register(GUID::Generate(), "Textures/missing_emission.png");
    ASSERT_NE(mat, nullptr);
    EXPECT_EQ(mat->GetBindlessTextureIndex(kEmissive), Textures().DefaultBlackBindlessIndex());
}

// A surface that declares its own texture list places emissiveMap at the ordinal it declares.
// DDGI asks whether the emissive map is awaited by that name: an awaited emissive map emits
// nothing, and an awaited texture on the standard emissive ordinal leaves emission alone.
TEST_F(AwaitedEmissiveTexture, DDGIReadsTheAwaitedEmissiveMapWhereTheSurfaceDeclaresIt)
{
    Material* mat = Register(GUID::Generate(), nullptr);
    ASSERT_NE(mat, nullptr);
    const StringId detail = HashStringId("detailMap");
    mat->SetTextureSlotMap(
        {.DeclaredSlots = {{"emissiveMap", 0}, {"detailMap", static_cast<uint8_t>(TextureSlot::kEmissive)}}});
    DDGIMaterialMapAtlas atlas(m_Device, &m_Services->Materials());

    mat->MarkTextureAwaited(detail);
    EXPECT_EQ(AtlasEmissiveLayer(atlas, *mat), DDGIMaterialMapAtlas::kNoLayer)
        << "an awaited texture on the standard emissive ordinal is not an emissive map";

    mat->SetTexture(detail, TextureHandle{});
    mat->MarkTextureAwaited(kEmissive);
    EXPECT_EQ(AtlasEmissiveLayer(atlas, *mat), DDGIMaterialMapAtlas::kAwaitedLayer)
        << "an awaited emissive map declared at another ordinal emits nothing";
}

TEST_F(AwaitedEmissiveTextureUploadJob, OnlyABindHoldingTheReadyGateStartsItsLoadInTheAwaitedLane)
{
    const GUID material = GUID::Generate();
    Material* mat = m_Materials.Register(material, MaterialDocument::CreateDefaultPBR("AwaitedBind"));
    ASSERT_NE(mat, nullptr);
    auto& loader = EngineCore::GetInstance().GetSceneLoader();
    ASSERT_FALSE(loader.IsLoading());

    loader.Load({.Scene = "Scenes/First.scene"});
    ExpectBindLaneThenQuietWait(material, *mat, /*awaited=*/false);
    SceneLoadTracker tracker;
    m_Textures.ReportLoadingWork(tracker);
    // Both binds run during the same replacement. Only the main thread can inspect the loader.
    ExpectBindLaneThenQuietWait(material, *mat, /*awaited=*/false, /*fromWorker=*/true);
    ExpectBindLaneThenQuietWait(material, *mat, /*awaited=*/true);
    loader.CancelAll();

    // The tracker stays registered through gameplay and additive streaming.
    ExpectBindLaneThenQuietWait(material, *mat, /*awaited=*/false);
    loader.Load({.Scene = "Scenes/Extra.scene", .Mode = SceneLoadMode::Additive});
    ExpectBindLaneThenQuietWait(material, *mat, /*awaited=*/false);
    loader.CancelAll();
}

// An emissive map assigned through an upload job samples black from the assign until the job
// lands, and stays black when the job fails; a job that lands binds the texture itself.
TEST_F(AwaitedEmissiveTextureUploadJob, AnAssignedEmissiveMapIsBlackUntilItsUploadJobLands)
{
    constexpr uint32_t kEmissiveOrdinal = static_cast<uint32_t>(TextureSlot::kEmissive);
    MaterialDocument doc = MaterialDocument::CreateDefaultPBR("AwaitedEmissiveUploadJob");
    const GUID matGuid = GUID::Generate();
    Material* mat = m_Materials.Register(matGuid, doc);
    ASSERT_NE(mat, nullptr);

    doc.textures["emissiveMap"] = WriteTexture(/*corrupt=*/true).ToString();
    m_Textures.UpdateMaterialTextures(matGuid, doc);
    EXPECT_EQ(mat->GetBindlessTextureIndex(kEmissive), m_Textures.DefaultBlackBindlessIndex()) << "in flight";
    EXPECT_TRUE(mat->IsTextureAwaited(kEmissiveOrdinal)) << "in flight";
    PumpUntilSettled(matGuid);
    EXPECT_EQ(mat->GetBindlessTextureIndex(kEmissive), m_Textures.DefaultBlackBindlessIndex()) << "failed";
    EXPECT_TRUE(mat->IsTextureAwaited(kEmissiveOrdinal)) << "failed";

    doc.textures["emissiveMap"] = WriteTexture(/*corrupt=*/false).ToString();
    m_Textures.UpdateMaterialTextures(matGuid, doc);
    EXPECT_EQ(mat->GetBindlessTextureIndex(kEmissive), m_Textures.DefaultBlackBindlessIndex()) << "in flight";
    PumpUntilSettled(matGuid);
    EXPECT_TRUE(mat->GetTexture(kEmissive).IsValid()) << "landed";
    EXPECT_NE(mat->GetBindlessTextureIndex(kEmissive), m_Textures.DefaultBlackBindlessIndex()) << "landed";
    EXPECT_FALSE(mat->IsTextureAwaited(kEmissiveOrdinal)) << "landed";
}

// A model's embedded emissive image that cannot become a texture leaves the slot black; once it
// is resident the slot samples the texture itself.
TEST_F(AwaitedEmissiveTextureUploadJob, AnEmbeddedEmissiveMapIsBlackWhenItFailsAndItsOwnTextureWhenResident)
{
    const GUID modelGuid = GUID::Generate();
    MaterialDocument doc = MaterialDocument::CreateDefaultPBR("EmbeddedEmissive");
    doc.textures["emissiveMap"] = std::string(kEmbeddedTexturePrefix) + "0";
    Material* mat = m_Materials.Register(GUID::Generate(), doc);
    ASSERT_NE(mat, nullptr);

    Vector<EmbeddedImage> images(1);
    images[0].MimeType = "image/png";
    m_Textures.ResolveEmbeddedTextures(mat, doc, modelGuid, images);
    EXPECT_EQ(mat->GetBindlessTextureIndex(kEmissive), m_Textures.DefaultBlackBindlessIndex())
        << "an image with no bytes never becomes a texture";

    images[0].Data = ByteBuffer::CopyOf(kOnePixelPng);
    images[0].ContentHash = Hashing::Fnv1a64(images[0].Data.Data(), images[0].Data.Size());
    m_Textures.ResolveEmbeddedTextures(mat, doc, modelGuid, images);
    PumpUntilSettled(mat->GetGuid());
    const uint32_t resident = mat->GetBindlessTextureIndex(kEmissive);
    EXPECT_NE(resident, m_Textures.DefaultBlackBindlessIndex());
    EXPECT_NE(resident, m_Textures.DefaultWhiteBindlessIndex());
    EXPECT_TRUE(mat->GetTexture(kEmissive).IsValid());
    EXPECT_FALSE(mat->IsTextureAwaited(static_cast<uint32_t>(TextureSlot::kEmissive)));
}

namespace
{

// A texture's file that goes away and comes back, as a checkout or another program's save does it.
class TextureFileComesBack : public AwaitedEmissiveTextureUploadJob
{
  protected:
    static AssetRegistry& Registry() { return EngineCore::GetInstance().GetAssetManager().GetRegistry(); }

    // Writes the 1x1 PNG at `path` and registers it, as the file watcher does for a new file.
    static GUID WritePngAt(const fs::path& path)
    {
        std::ofstream stream(path, std::ios::binary);
        stream.write(reinterpret_cast<const char*>(kOnePixelPng), sizeof(kOnePixelPng));
        stream.close();
        (void)Registry().RegisterAsset(path);
        EXPECT_TRUE(Registry().SetMetaValue(path, kTextureCompressionMetaKey, "none"));
        return Registry().GetAssetGUID(path);
    }

    // Removes the file and its registration, as the file watcher does for a deleted file.
    static void RemoveFile(const fs::path& path)
    {
        std::error_code error;
        fs::remove(path, error);
        (void)Registry().TryUnregisterAssetByPath(path);
    }

    fs::path NewTexturePath() const { return m_Workspace / "Assets" / (GUID::Generate().ToString() + ".png"); }

    Material* RegisterMaterial(const GUID& material)
    {
        return m_Materials.Register(material, MaterialDocument::CreateDefaultPBR("TextureFileComesBack"));
    }
};

} // namespace

// The file of a drawn texture goes and its load fails; the same bytes come back under the same
// path, and the slot samples the texture again with no new bind of the material.
TEST_F(TextureFileComesBack, ASlotWhoseTextureFailedIsBoundAgainWhenItsFileComesBack)
{
    const fs::path path = NewTexturePath();
    const GUID texture = WritePngAt(path);
    ASSERT_FALSE(texture.IsNull());
    const GUID material = GUID::Generate();
    Material* mat = RegisterMaterial(material);
    ASSERT_NE(mat, nullptr);
    m_Textures.BindMaterialTextureRef(mat, material, kEmissive, texture, std::nullopt);
    PumpUntilSettled(material);
    ASSERT_TRUE(mat->GetTexture(kEmissive).IsValid()) << "drawn";

    // The asset manager no longer holds it (one it holds keeps drawing its old pixels): the load fails.
    RemoveFile(path);
    EngineCore::GetInstance().GetAssetManager().UnloadAsset(texture);
    m_Textures.Evict(texture);
    PumpUntilSettled(material);
    ASSERT_FALSE(mat->GetTexture(kEmissive).IsValid()) << "the load must fail while the file is away";
    EXPECT_EQ(mat->GetBindlessTextureIndex(kEmissive), m_Textures.DefaultBlackBindlessIndex()) << "failed";

    ASSERT_EQ(WritePngAt(path), texture) << "the path names the same texture when its file comes back";
    m_Textures.OnFileWritten(texture);
    PumpUntilSettled(material);
    EXPECT_TRUE(mat->GetTexture(kEmissive).IsValid()) << "bound again";
    EXPECT_NE(mat->GetBindlessTextureIndex(kEmissive), m_Textures.DefaultBlackBindlessIndex()) << "bound again";
}

// A material bound to a texture whose file is not registered yet (a checkout brings the file later)
// samples the texture once the file is registered.
TEST_F(TextureFileComesBack, ASlotBoundBeforeItsTextureIsRegisteredIsBoundOnceItIs)
{
    const fs::path path = NewTexturePath();
    const GUID texture = WritePngAt(path);
    ASSERT_FALSE(texture.IsNull());
    ASSERT_TRUE(Registry().TryUnregisterAssetByPath(path));
    const GUID material = GUID::Generate();
    Material* mat = RegisterMaterial(material);
    ASSERT_NE(mat, nullptr);
    m_Textures.BindMaterialTextureRef(mat, material, kEmissive, texture, std::nullopt);
    PumpUntilSettled(material);
    ASSERT_FALSE(mat->GetTexture(kEmissive).IsValid()) << "no texture is registered under the GUID yet";

    (void)Registry().RegisterAsset(path);
    ASSERT_EQ(Registry().GetAssetGUID(path), texture) << "the registration names the GUID the material holds";
    m_Textures.OnFileWritten(texture);
    PumpUntilSettled(material);
    EXPECT_TRUE(mat->GetTexture(kEmissive).IsValid()) << "bound once registered";
}

// A texture that no material slot holds (a terrain layer) gets its color space from its own declaration. A load
// started here would guess it from the extension.
TEST_F(TextureFileComesBack, ATextureWithoutASlotIsNotLoadedAgain)
{
    const fs::path path = NewTexturePath();
    const GUID texture = WritePngAt(path);
    ASSERT_FALSE(texture.IsNull());
    ASSERT_TRUE(Registry().TryUnregisterAssetByPath(path));
    EXPECT_FALSE(m_Textures.GetOrUpload(texture).IsValid());
    ASSERT_FALSE(m_Textures.IsUploadPending(texture)) << "the failure is kept";

    (void)Registry().RegisterAsset(path);
    ASSERT_EQ(Registry().GetAssetGUID(path), texture);
    m_Textures.OnFileWritten(texture);
    EXPECT_FALSE(m_Textures.IsUploadPending(texture)) << "the failure is still kept";
}

// A file that stays missing is not loaded again in the frames after its failure, and a write of a
// texture that loaded and that the AssetManager holds leaves its slot as it is: its AssetReloaded loads it.
TEST_F(TextureFileComesBack, AFileThatStaysMissingStartsNoLoadAndALoadedTextureIsNotLoadedAgain)
{
    const GUID loaded = WritePngAt(NewTexturePath());
    const fs::path missingPath = NewTexturePath();
    const GUID missing = WritePngAt(missingPath);
    ASSERT_FALSE(loaded.IsNull());
    ASSERT_FALSE(missing.IsNull());
    RemoveFile(missingPath);

    const GUID drawnMaterial = GUID::Generate();
    const GUID waitingMaterial = GUID::Generate();
    Material* drawn = RegisterMaterial(drawnMaterial);
    Material* waiting = RegisterMaterial(waitingMaterial);
    ASSERT_NE(drawn, nullptr);
    ASSERT_NE(waiting, nullptr);
    m_Textures.BindMaterialTextureRef(drawn, drawnMaterial, kEmissive, loaded, std::nullopt);
    m_Textures.BindMaterialTextureRef(waiting, waitingMaterial, kEmissive, missing, std::nullopt);
    PumpUntilSettled(drawnMaterial);
    PumpUntilSettled(waitingMaterial);
    const uint32_t drawnIndex = drawn->GetBindlessTextureIndex(kEmissive);
    ASSERT_NE(drawnIndex, m_Textures.DefaultBlackBindlessIndex()) << "drawn";
    ASSERT_EQ(waiting->GetBindlessTextureIndex(kEmissive), m_Textures.DefaultBlackBindlessIndex()) << "failed";
    ASSERT_TRUE(EngineCore::GetInstance().GetAssetManager().IsAssetLoaded(loaded)) << "held";

    for (int frame = 0; frame < 50; ++frame)
    {
        // The loaded texture's file is written: its slot keeps the texture and waits for no load.
        m_Textures.OnFileWritten(loaded);
        ASSERT_EQ(drawn->GetBindlessTextureIndex(kEmissive), drawnIndex) << "frame " << frame;
        ASSERT_EQ(m_Textures.PendingMaterialTextureBindCount(), 0u) << "frame " << frame;
        m_Textures.FlushPendingUploads();
        ASSERT_EQ(m_Textures.PendingMaterialTextureBindCount(), 0u) << "frame " << frame;
        ASSERT_EQ(waiting->GetBindlessTextureIndex(kEmissive), m_Textures.DefaultBlackBindlessIndex())
            << "frame " << frame;
    }
}

// The creation and a write of a failed texture's file reach OnFileWritten through the
// WrittenOnly events, as RenderServices subscribes it; a reload event does not.
TEST_F(TextureFileComesBack, ACreatedAndAModifiedEventLoadAFailedTextureAgain)
{
    AssetEventDispatcher& dispatcher = EngineCore::GetInstance().GetAssetManager().GetEventDispatcher();
    // The handler only enqueues, as a watcher thread may raise it; the test thread drains, as the frame does.
    std::mutex mutex;
    std::vector<GUID> written;
    AssetReloadInvalidator invalidator(
        dispatcher, AssetType::Texture,
        [&mutex, &written](const GUID& guid)
        {
            std::lock_guard lock(mutex);
            written.push_back(guid);
        },
        AssetReloadInvalidator::EventSet::WrittenOnly);
    const auto drain = [&]
    {
        std::vector<GUID> pending;
        {
            std::lock_guard lock(mutex);
            pending.swap(written);
        }
        for (const GUID& guid : pending)
            m_Textures.OnFileWritten(guid);
        return pending;
    };

    for (const AssetEventType event : {AssetEventType::AssetCreated, AssetEventType::AssetModified})
    {
        const fs::path path = NewTexturePath();
        const GUID texture = WritePngAt(path);
        ASSERT_TRUE(Registry().TryUnregisterAssetByPath(path));
        const GUID material = GUID::Generate();
        Material* mat = RegisterMaterial(material);
        ASSERT_NE(mat, nullptr);
        m_Textures.BindMaterialTextureRef(mat, material, kEmissive, texture, std::nullopt);
        PumpUntilSettled(material);
        ASSERT_FALSE(mat->GetTexture(kEmissive).IsValid()) << "no texture is registered under the GUID yet";

        (void)Registry().RegisterAsset(path);
        drain();
        dispatcher.DispatchEvent(AssetEvent{event, texture, AssetType::Texture, path});
        const std::vector<GUID> drained = drain();
        ASSERT_NE(std::find(drained.begin(), drained.end(), texture), drained.end())
            << "event " << static_cast<int>(event) << " did not reach the handler";
        PumpUntilSettled(material);
        EXPECT_TRUE(mat->GetTexture(kEmissive).IsValid()) << "event " << static_cast<int>(event);

        dispatcher.DispatchEvent(AssetEvent{AssetEventType::AssetReloaded, texture, AssetType::Texture, path});
        const std::vector<GUID> afterReload = drain();
        EXPECT_EQ(std::find(afterReload.begin(), afterReload.end(), texture), afterReload.end())
            << "a reload is no write";
    }
}

// A normal-map slot bound while its texture has no record decodes the file as linear data once
// it comes back: the comeback tags the texture for the slot before the load reads the tags.
TEST_F(TextureFileComesBack, ANormalMapThatComesBackIsTaggedAsLinearData)
{
    const StringId normal = HashStringId("normalMap");
    const fs::path path = NewTexturePath();
    const GUID texture = WritePngAt(path);
    ASSERT_TRUE(Registry().TryUnregisterAssetByPath(path));
    const GUID material = GUID::Generate();
    Material* mat = RegisterMaterial(material);
    ASSERT_NE(mat, nullptr);
    m_Textures.BindMaterialTextureRef(mat, material, normal, texture, std::nullopt);
    PumpUntilSettled(material);
    ASSERT_FALSE(mat->GetTexture(normal).IsValid()) << "no texture is registered under the GUID yet";

    (void)Registry().RegisterAsset(path);
    std::string colorSpace;
    ASSERT_FALSE(Registry().TryGetSessionOrStoredMetaValue(path, kTextureColorSpaceMetaKey, colorSpace))
        << "the bind could not tag a texture without a record";
    m_Textures.OnFileWritten(texture);

    std::string usage;
    EXPECT_TRUE(Registry().TryGetSessionOrStoredMetaValue(path, kTextureColorSpaceMetaKey, colorSpace));
    EXPECT_EQ(colorSpace, TextureColorSpaceMetaValue(TextureColorSpace::Linear));
    EXPECT_TRUE(Registry().TryGetSessionOrStoredMetaValue(path, kTextureUsageMetaKey, usage));
    EXPECT_EQ(usage, TextureCookUsageMetaValue(TextureCookUsage::Normal));
    PumpUntilSettled(material);
    EXPECT_TRUE(mat->GetTexture(normal).IsValid()) << "bound once registered";
}

// A Mask material's opacity slot bound while its texture has no record keeps its cutoff: once the file
// comes back, the texture's mips keep the coverage at that cutoff, as a bind with the file present does.
TEST_F(TextureFileComesBack, AMaskTextureThatComesBackKeepsItsCoverageAtTheMaterialCutoff)
{
    const StringId albedo = HashStringId("albedoMap");
    constexpr float kCutoff = 0.37f;
    const fs::path path = NewTexturePath();
    const GUID texture = WritePngAt(path);
    ASSERT_TRUE(Registry().TryUnregisterAssetByPath(path));
    const GUID material = GUID::Generate();
    Material* mat = RegisterMaterial(material);
    ASSERT_NE(mat, nullptr);
    m_Textures.BindMaterialTextureRef(mat, material, albedo, texture, kCutoff);
    PumpUntilSettled(material);
    ASSERT_FALSE(mat->GetTexture(albedo).IsValid()) << "no texture is registered under the GUID yet";

    (void)Registry().RegisterAsset(path);
    std::string coverage;
    ASSERT_FALSE(Registry().TryGetSessionOrStoredMetaValue(path, kTextureAlphaCoverageMetaKey, coverage))
        << "the bind could not tag a texture without a record";
    m_Textures.OnFileWritten(texture);

    std::string cutoff;
    EXPECT_TRUE(Registry().TryGetSessionOrStoredMetaValue(path, kTextureAlphaCoverageMetaKey, coverage));
    EXPECT_EQ(coverage, kTextureAlphaCoverageDefault);
    EXPECT_TRUE(Registry().TryGetSessionOrStoredMetaValue(path, kTextureAlphaCutoffMetaKey, cutoff));
    EXPECT_EQ(cutoff, TextureAlphaCutoffMetaValue(kCutoff));
    PumpUntilSettled(material);
    EXPECT_TRUE(mat->GetTexture(albedo).IsValid()) << "bound once registered";
}

namespace GameEngine::Engine::Renderer
{
// Runs a load's completion as a worker would, with the epoch the load was scheduled under.
struct TextureFileComesBackTestAccess
{
    static uint32_t Epoch(TextureService& service, const GUID& texture)
    {
        std::lock_guard lock(service.m_PendingTexturesMutex);
        return service.m_TextureEpochByGuid[texture];
    }
    static void FinishFailedLoad(TextureService& service, const GUID& texture, uint32_t epoch)
    {
        service.FinishTextureLoad(texture, epoch, /*replaces=*/false,
                                  Result<SharedPtr<Asset>, AssetError>(AssetError::Missing));
    }
    // True while a load's result for `texture` waits for the next FlushPendingUploads.
    static bool UploadWaits(TextureService& service, const GUID& texture)
    {
        std::lock_guard lock(service.m_PendingTexturesMutex);
        return std::ranges::any_of(service.m_PendingGpuUploads, [&](const TextureService::PendingGpuUpload& upload)
                                   { return upload.TextureGuid == texture; });
    }
};
} // namespace GameEngine::Engine::Renderer

// A load that fails after an Evict superseded it leaves the newer load's binds: the slot takes the
// texture the newer load brings.
TEST_F(TextureFileComesBack, AFailureThatAnEvictSupersededLeavesTheNewerLoad)
{
    const GUID texture = WritePngAt(NewTexturePath());
    ASSERT_FALSE(texture.IsNull());
    const GUID material = GUID::Generate();
    Material* mat = RegisterMaterial(material);
    ASSERT_NE(mat, nullptr);
    m_Textures.BindMaterialTextureRef(mat, material, kEmissive, texture, std::nullopt);
    PumpUntilSettled(material);
    ASSERT_TRUE(mat->GetTexture(kEmissive).IsValid()) << "drawn";

    const uint32_t supersededEpoch = TextureFileComesBackTestAccess::Epoch(m_Textures, texture);
    m_Textures.Evict(texture);
    TextureFileComesBackTestAccess::FinishFailedLoad(m_Textures, texture, supersededEpoch);
    PumpUntilSettled(material);
    EXPECT_TRUE(mat->GetTexture(kEmissive).IsValid()) << "the newer load must bind the slot";
}

// An SVG has no cooked form: assigned in a material's document, it loads through an upload job that the
// AssetManager does not hold, so no AssetReloaded comes for it. A write of its file brings its new pixels.
// An SVG rasters at a set longest axis, so the written file changes the aspect to change the texture's size.
TEST_F(TextureFileComesBack, AWrittenSvgThatTheAssetManagerDoesNotHoldShowsItsNewPixels)
{
    const fs::path path = m_Workspace / "Assets" / (GUID::Generate().ToString() + ".svg");
    const auto writeSvg = [&path](int svgWidth, int svgHeight, const char* fill)
    {
        std::ofstream(path) << "<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"" << svgWidth << "\" height=\"" << svgHeight
                            << "\"><rect width=\"" << svgWidth << "\" height=\"" << svgHeight << "\" fill=\"" << fill
                            << "\"/></svg>";
    };
    writeSvg(16, 16, "red");
    (void)Registry().RegisterAsset(path);
    ASSERT_TRUE(Registry().SetMetaValue(path, kTextureCompressionMetaKey, "none"));
    const GUID texture = Registry().GetAssetGUID(path);
    ASSERT_FALSE(texture.IsNull());
    MaterialDocument doc = MaterialDocument::CreateDefaultPBR("TextureFileComesBack");
    const GUID material = GUID::Generate();
    Material* mat = m_Materials.Register(material, doc);
    ASSERT_NE(mat, nullptr);
    doc.textures["emissiveMap"] = texture.ToString();
    m_Textures.UpdateMaterialTextures(material, doc);
    PumpUntilSettled(material);
    const TextureHandle before = mat->GetTexture(kEmissive);
    ASSERT_TRUE(before.IsValid()) << "drawn";
    ASSERT_FALSE(EngineCore::GetInstance().GetAssetManager().IsAssetLoaded(texture)) << "not held";
    uint32_t width = 0;
    uint32_t height = 0;
    m_Device->GetTextureSize(before, width, height);
    ASSERT_GT(width, 0u);
    ASSERT_EQ(height, width) << "a square SVG rasters square";
    const uint32_t side = width;

    writeSvg(32, 16, "blue");
    m_Textures.OnFileWritten(texture);
    PumpUntilSettled(material);
    const TextureHandle after = mat->GetTexture(kEmissive);
    ASSERT_TRUE(after.IsValid()) << "drawn again";
    EXPECT_NE(after, before) << "the slot must show the written file, not the old texture";
    m_Device->GetTextureSize(after, width, height);
    EXPECT_EQ(width, side) << "the written file's raster";
    EXPECT_EQ(height, side / 2) << "the written file's raster, not the old square picture";
}

// A save in two writes: the load of the half-written file has not landed when the write that
// completes the file comes. That write supersedes the load, and the slot shows the whole file.
TEST_F(TextureFileComesBack, AWriteThatOvertakesALoadShowsTheWholeFile)
{
    const fs::path path = m_Workspace / "Assets" / (GUID::Generate().ToString() + ".svg");
    const std::string whole = "<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"32\" height=\"16\">"
                              "<rect width=\"32\" height=\"16\" fill=\"blue\"/></svg>";
    std::ofstream(path) << whole.substr(0, whole.size() / 2);
    (void)Registry().RegisterAsset(path);
    ASSERT_TRUE(Registry().SetMetaValue(path, kTextureCompressionMetaKey, "none"));
    const GUID texture = Registry().GetAssetGUID(path);
    ASSERT_FALSE(texture.IsNull());
    MaterialDocument doc = MaterialDocument::CreateDefaultPBR("TextureFileComesBack");
    const GUID material = GUID::Generate();
    Material* mat = m_Materials.Register(material, doc);
    ASSERT_NE(mat, nullptr);
    doc.textures["emissiveMap"] = texture.ToString();
    m_Textures.UpdateMaterialTextures(material, doc);
    // The upload job reads the half file. Nothing flushes, so its result waits.
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
    while (!TextureFileComesBackTestAccess::UploadWaits(m_Textures, texture) &&
           std::chrono::steady_clock::now() < deadline)
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    ASSERT_TRUE(TextureFileComesBackTestAccess::UploadWaits(m_Textures, texture)) << "the upload job never ended";

    std::ofstream(path) << whole;
    m_Textures.OnFileWritten(texture);
    PumpUntilSettled(material);
    const TextureHandle shown = mat->GetTexture(kEmissive);
    ASSERT_TRUE(shown.IsValid()) << "the slot must show the whole file, not the result of the half file";
    uint32_t width = 0;
    uint32_t height = 0;
    m_Device->GetTextureSize(shown, width, height);
    EXPECT_GT(width, 0u);
    EXPECT_EQ(height * 2, width) << "the whole file's raster";
}

// A write that comes while a load is kicked, before its result: the load fails after the write and
// the write supersedes it, so the failure is no verdict and the slot shows the whole file.
TEST_F(TextureFileComesBack, AWriteDuringAKickedLoadSupersedesItsFailure)
{
    const fs::path path = m_Workspace / "Assets" / (GUID::Generate().ToString() + ".svg");
    const std::string whole = "<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"32\" height=\"16\">"
                              "<rect width=\"32\" height=\"16\" fill=\"blue\"/></svg>";
    std::ofstream(path) << whole.substr(0, whole.size() / 2);
    (void)Registry().RegisterAsset(path);
    ASSERT_TRUE(Registry().SetMetaValue(path, kTextureCompressionMetaKey, "none"));
    const GUID texture = Registry().GetAssetGUID(path);
    ASSERT_FALSE(texture.IsNull());
    const GUID material = GUID::Generate();
    Material* mat = RegisterMaterial(material);
    ASSERT_NE(mat, nullptr);
    {
        // No worker runs the load, so it stays kicked with no result. The bind kicks it through
        // ScheduleMaterialTextureLoad and records the slot.
        Tests::HeldWorkers held(EngineCore::GetInstance().GetJobSystem());
        m_Textures.BindMaterialTextureRef(mat, material, kEmissive, texture, std::nullopt);
        const uint32_t kickedEpoch = TextureFileComesBackTestAccess::Epoch(m_Textures, texture);
        std::ofstream(path) << whole;
        m_Textures.OnFileWritten(texture);
        TextureFileComesBackTestAccess::FinishFailedLoad(m_Textures, texture, kickedEpoch);
    }
    PumpUntilSettled(material);
    const TextureHandle shown = mat->GetTexture(kEmissive);
    ASSERT_TRUE(shown.IsValid()) << "the slot must show the whole file, not the failure of the kicked load";
    uint32_t width = 0;
    uint32_t height = 0;
    m_Device->GetTextureSize(shown, width, height);
    EXPECT_GT(width, 0u);
    EXPECT_EQ(height * 2, width) << "the whole file's raster";
}

// A write of a texture the AssetManager holds is followed by its AssetReloaded: the texture loads
// again once, on the reload, and the write leaves its slot as it is.
TEST_F(TextureFileComesBack, AWrittenTextureThatTheAssetManagerHoldsLoadsAgainOnce)
{
    const GUID texture = WritePngAt(NewTexturePath());
    ASSERT_FALSE(texture.IsNull());
    const GUID material = GUID::Generate();
    Material* mat = RegisterMaterial(material);
    ASSERT_NE(mat, nullptr);
    m_Textures.BindMaterialTextureRef(mat, material, kEmissive, texture, std::nullopt);
    PumpUntilSettled(material);
    const uint32_t shownIndex = mat->GetBindlessTextureIndex(kEmissive);
    ASSERT_NE(shownIndex, m_Textures.DefaultBlackBindlessIndex()) << "drawn";
    ASSERT_TRUE(EngineCore::GetInstance().GetAssetManager().IsAssetLoaded(texture)) << "held";

    const uint32_t epoch = TextureFileComesBackTestAccess::Epoch(m_Textures, texture);
    m_Textures.OnFileWritten(texture);
    EXPECT_EQ(TextureFileComesBackTestAccess::Epoch(m_Textures, texture), epoch) << "the write loads nothing";
    EXPECT_EQ(mat->GetBindlessTextureIndex(kEmissive), shownIndex) << "the write keeps the slot";
    EXPECT_EQ(m_Textures.PendingMaterialTextureBindCount(), 0u) << "the write keeps the slot";
    m_Textures.OnAssetChanged(texture);
    EXPECT_EQ(TextureFileComesBackTestAccess::Epoch(m_Textures, texture), epoch + 1) << "the reload loads it once";
}

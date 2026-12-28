// Per-frame systems that need an asset ask for it and go on: a frame never
// waits for a load, and a later frame uses the asset once it is resident. Each
// held load waits at a gate the test owns until the test opens it.

#include "HangGuard.h"
#include "HeldAssetImportFixture.h"

#include "AssetDatabase/AssetDatabasePaths.h"
#include "AssetDatabase/IAssetStore.h"
#include "AssetDatabase/RedirectChain.h"
#include "Assets/LensFlareDefinitionAsset.h"
#include "Assets/ParserRegistry.h"
#include "Components/Rendering/LensFlareSource.h"
#include "Components/Rendering/LocalBounds.h"
#include "Components/Rendering/MeshRenderer.h"
#include "Components/Rendering/MorphTargetWeights.h"
#include "Components/Transform.h"
#include "ECS/ECSTemplates.h"
#include "ECS/World.h"
#include "ECSModules/Rendering/Systems/MorphTargetSystem.h"
#include "Engine/Rendering/LensFlareRenderFeature.h"
#include "Engine/Rendering/Systems/LensFlareExtractionSystem.h"
#include "Engine/Rendering/TextureService.h"
#include "Memory/AllocationCountScope.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <memory>
#include <span>
#include <string>
#include <thread>
#include <vector>

using namespace GameEngine;
using namespace GameEngine::Engine::Renderer;
using GameEngine::Testing::HeldAssetImportFixture;
using GameEngine::Testing::ImportGate;

namespace
{

constexpr float32 kDt = 1.0f / 60.0f;

// Poll step while draining a scheduled texture upload.
constexpr std::chrono::milliseconds kUploadPollInterval{5};

// A 2x2 white RGBA PNG.
constexpr std::array<uint8, 71> kWhitePng = {
    0x89, 0x50, 0x4E, 0x47, 0x0D, 0x0A, 0x1A, 0x0A, 0x00, 0x00, 0x00, 0x0D, 0x49, 0x48, 0x44, 0x52, 0x00, 0x00,
    0x00, 0x02, 0x00, 0x00, 0x00, 0x02, 0x08, 0x06, 0x00, 0x00, 0x00, 0x72, 0xB6, 0x0D, 0x24, 0x00, 0x00, 0x00,
    0x0E, 0x49, 0x44, 0x41, 0x54, 0x78, 0x9C, 0x63, 0xF8, 0x0F, 0x05, 0x0C, 0x30, 0x06, 0x00, 0x8F, 0x82, 0x0F,
    0xF1, 0x3C, 0xA5, 0x56, 0x51, 0x00, 0x00, 0x00, 0x00, 0x49, 0x45, 0x4E, 0x44, 0xAE, 0x42, 0x60, 0x82};

// One triangle with one morph target, so the morph pass registers its mesh.
Mesh MakeMorphTriangle()
{
    Mesh mesh{};
    mesh.Name = "HeldMorphTriangle";
    Vertex v0{}, v1{}, v2{};
    v0.Position[1] = 1.0f;
    v1.Position[0] = -1.0f;
    v2.Position[0] = 1.0f;
    v0.Normal[2] = v1.Normal[2] = v2.Normal[2] = 1.0f;
    mesh.Vertices = {v0, v1, v2};
    mesh.Indices = {0, 1, 2};
    mesh.MinBounds[0] = -1.0f;
    mesh.MaxBounds[0] = 1.0f;
    mesh.MaxBounds[1] = 1.0f;

    MorphTarget target{};
    target.Name = "raise";
    target.VertexIndices = {0u};
    target.PositionDeltas = {0.0f, 1.0f, 0.0f};
    mesh.MorphTargets.push_back(std::move(target));
    return mesh;
}

// A model whose decode waits at the gate, then holds the morph triangle or fails.
class HeldMorphModelAsset final : public ModelAsset
{
  public:
    HeldMorphModelAsset(const GUID& guid, const std::filesystem::path& path, ImportGate& gate, bool decodeFails)
        : ModelAsset(guid, path), m_Gate(gate), m_DecodeFails(decodeFails)
    {
    }

    bool Load() override { return HoldThenFill(); }
    bool LoadFromData(std::span<const uint8> /*data*/) override { return HoldThenFill(); }

  private:
    bool HoldThenFill()
    {
        m_Gate.Hold();
        if (m_DecodeFails)
            return false;
        Vector<Mesh> meshes;
        meshes.push_back(MakeMorphTriangle());
        SetMeshesForTest(std::move(meshes));
        return IsLoaded();
    }

    ImportGate& m_Gate;
    bool m_DecodeFails;
};

// A lens flare definition whose decode waits at the gate.
class HeldFlareDefinitionAsset final : public LensFlareDefinitionAsset
{
  public:
    HeldFlareDefinitionAsset(const GUID& guid, const std::filesystem::path& path, ImportGate& gate)
        : LensFlareDefinitionAsset(guid, path), m_Gate(gate)
    {
    }

    bool Load() override
    {
        m_Gate.Hold();
        return LensFlareDefinitionAsset::Load();
    }

    bool LoadFromData(std::span<const uint8> data) override
    {
        m_Gate.Hold();
        return LensFlareDefinitionAsset::LoadFromData(data);
    }

  private:
    ImportGate& m_Gate;
};

// Makes .lensflare files held definitions. Its priority is above the engine's own parser.
class HeldFlareDefinitionParser final : public AssetParser
{
  public:
    explicit HeldFlareDefinitionParser(ImportGate& gate) : m_Gate(gate) {}

    AssetType GetAssetType() const override { return AssetType::LensFlareDefinition; }
    std::vector<std::string> GetSupportedExtensions() const override { return {".lensflare"}; }
    int GetPriority() const override { return 1000; }
    std::string GetName() const override { return "HeldFlareDefinitionParser"; }

    AssetParseResult Parse(const AssetMetadata& metadata, AssetManager& /*assetManager*/) override
    {
        return AssetParseResult(std::make_shared<HeldFlareDefinitionAsset>(metadata.Guid, metadata.Path, m_Gate));
    }

  private:
    ImportGate& m_Gate;
};

class SystemAssetRequestTest : public HeldAssetImportFixture
{
  protected:
    void TearDown() override
    {
        // A decode still held at the gate would stop the engine's shutdown.
        m_FrameGate.Release();
        if (m_FrameWatchdog.joinable())
            m_FrameWatchdog.join();
        if (m_FlareParser)
            Assets().GetParserRegistry().UnregisterParser(m_FlareParser);
        HeldAssetImportFixture::TearDown();
    }

    static AssetManager& Assets() { return EngineCore::GetInstance().GetAssetManager(); }

    void HoldMorphModels(bool decodeFails)
    {
        Types().UnregisterAssetType(AssetType::Model);
        AssetTypeRegistration held = m_ModelRegistration;
        held.factory = [this, decodeFails](const AssetMetadata& metadata) -> SharedPtr<Asset> {
            return std::make_shared<HeldMorphModelAsset>(metadata.Guid, metadata.Path, m_FrameGate, decodeFails);
        };
        EXPECT_TRUE(Types().RegisterAssetType(held));
        m_ModelOverridden = true;
    }

    GUID RegisterHeldMorphModel(bool decodeFails = false)
    {
        HoldMorphModels(decodeFails);
        return RegisterFile("held_morph.gltf", Testing::kHeldTriangleGltf);
    }

    GUID RegisterHeldFlareDefinition(const GUID& atlasGuid)
    {
        m_FlareParser = std::make_shared<HeldFlareDefinitionParser>(m_FrameGate);
        EXPECT_TRUE(Assets().GetParserRegistry().RegisterParser(m_FlareParser, m_FlareParser->GetPriority()));
        const std::string definition =
            R"({"atlas":")" + atlasGuid.ToString() + R"(","elements":[{"sprite":"glow"}]})";
        return RegisterFile("held.lensflare", definition.c_str());
    }

    GUID RegisterPng(const char* fileName)
    {
        const std::filesystem::path path = m_Root / "Assets" / fileName;
        {
            std::ofstream out(path, std::ios::binary);
            out.write(reinterpret_cast<const char*>(kWhitePng.data()), kWhitePng.size());
        }
        EXPECT_TRUE(Registry().RegisterAsset(path));
        return Registry().GetAssetGUID(path);
    }

    // Drains a scheduled texture upload until the cache settles or the hang guard ends the wait.
    Rendering::TextureHandle WaitForScheduledUpload(const GUID& textureGuid)
    {
        TextureService& textures = m_Services->Textures();
        const auto deadline = std::chrono::steady_clock::now() + Tests::kHangGuard;
        while (textures.IsUploadPending(textureGuid))
        {
            textures.FlushPendingUploads();
            if (!textures.IsUploadPending(textureGuid) || std::chrono::steady_clock::now() >= deadline)
                break;
            std::this_thread::sleep_for(kUploadPollInterval);
        }
        return textures.IsUploadPending(textureGuid) ? Rendering::TextureHandle{}
                                                     : textures.GetOrUpload(textureGuid);
    }

    // The GPU texture of a PNG: its load and its upload, done before the judged frames.
    Rendering::TextureHandle UploadTexture(const GUID& textureGuid)
    {
        TextureService& textures = m_Services->Textures();
        const Rendering::TextureHandle handle = textures.GetOrUpload(textureGuid);
        EXPECT_NE(Assets().LoadAssetAsync(textureGuid).get(), nullptr);
        if (handle.IsValid())
            return handle;
        return WaitForScheduledUpload(textureGuid);
    }

    // A frame that waits for the held load returns only after the watchdog opened the gate.
    void StartFrameWatchdog()
    {
        m_FrameWatchdog = std::thread([this] { m_FrameGate.OpenAfterHangGuard(); });
    }

    static AssetRequestState StateOf(const GUID& guid) { return Assets().GetAssetOrRequestLoad(guid).State; }

    static void ExpectResident(const GUID& guid)
    {
        const AssetRequestResult request = Assets().GetAssetOrRequestLoad(guid);
        EXPECT_EQ(request.State, AssetRequestState::Resident);
        EXPECT_NE(request.Instance, nullptr);
    }

    // Opens the gate and joins the held load from this thread, which is no job worker.
    SharedPtr<Asset> ReleaseAndJoin(const GUID& guid)
    {
        m_FrameGate.Release();
        return Assets().LoadAssetAsync(guid).get();
    }

    ImportGate m_FrameGate;
    std::thread m_FrameWatchdog;
    std::shared_ptr<HeldFlareDefinitionParser> m_FlareParser;
};

} // namespace

TEST_F(SystemAssetRequestTest, GetAssetOrRequestLoadStartsOneLoadAndNeverWaits)
{
    EXPECT_EQ(StateOf(GUID::Generate()), AssetRequestState::CannotLoad);
    EXPECT_EQ(Assets().GetInFlightLoadCount(), 0u) << "an unknown id started a load";

    const GUID modelGuid = RegisterHeldMorphModel();
    StartFrameWatchdog();
    EXPECT_EQ(StateOf(modelGuid), AssetRequestState::Loading);
    EXPECT_EQ(StateOf(modelGuid), AssetRequestState::Loading);
    EXPECT_FALSE(m_FrameGate.IsReleased()) << "the request waited for the held load";
    EXPECT_EQ(Assets().GetInFlightLoadCount(), 1u);

    ASSERT_NE(ReleaseAndJoin(modelGuid), nullptr);
    EXPECT_EQ(m_FrameGate.Entered(), 1) << "two requests decoded the model twice";
    ExpectResident(modelGuid);
}

TEST_F(SystemAssetRequestTest, GetAssetOrRequestLoadStartsNoNewLoadForAnIdWhoseLoadFailed)
{
    const GUID modelGuid = RegisterHeldMorphModel(/*decodeFails=*/true);
    EXPECT_EQ(StateOf(modelGuid), AssetRequestState::Loading);
    ASSERT_EQ(ReleaseAndJoin(modelGuid), nullptr);

    EXPECT_EQ(StateOf(modelGuid), AssetRequestState::CannotLoad);
    EXPECT_EQ(StateOf(modelGuid), AssetRequestState::CannotLoad);
    // Joins any load that a later request started, so that its decode is counted.
    EXPECT_EQ(Assets().LoadAssetAsync(modelGuid).get(), nullptr);
    EXPECT_EQ(m_FrameGate.Entered(), 1) << "a later request decoded the failed model again";
    EXPECT_EQ(Assets().GetInFlightLoadCount(), 0u);
}

// A redirect `derived -> stable` where only the derived GUID has a record: both GUIDs load, as
// with LoadAssetAsync, which finds the record through the redirect to the stable GUID.
TEST_F(SystemAssetRequestTest, GetAssetOrRequestLoadStartsTheLoadOfAnIdKnownThroughARedirect)
{
    const GUID derived = RegisterHeldMorphModel();
    const GUID stable = GUID::Generate();
    ASSERT_TRUE(Registry().AddRedirect(derived, stable));
    ASSERT_EQ(Registry().ResolveGuid(derived), stable);

    StartFrameWatchdog();
    EXPECT_EQ(StateOf(derived), AssetRequestState::Loading);
    EXPECT_EQ(StateOf(stable), AssetRequestState::Loading);
    EXPECT_FALSE(m_FrameGate.IsReleased()) << "the request waited for the held load";
    EXPECT_EQ(Assets().GetInFlightLoadCount(), 1u) << "the redirected id started no load";

    ASSERT_NE(ReleaseAndJoin(derived), nullptr);
    ExpectResident(stable);
    ExpectResident(derived);
    // Joins any load that an ask after the load started, so that its decode is counted.
    ASSERT_NE(Assets().LoadAssetAsync(stable).get(), nullptr);
    EXPECT_EQ(m_FrameGate.Entered(), 1) << "an ask after the load decoded the model again";
}

// A reference renamed more times than one resolve follows: the resolve stops one hop before the
// record, and the registry's lookup follows the rest. The id loads, as with LoadAssetAsync.
TEST_F(SystemAssetRequestTest, GetAssetOrRequestLoadStartsTheLoadOfAnIdRenamedMoreTimesThanOneResolveFollows)
{
    const GUID modelGuid = RegisterHeldMorphModel();
    std::vector<GUID> chain(AssetDatabase::kMaxRedirectChainDepth + 1);
    for (GUID& link : chain)
        link = GUID::Generate();
    chain.push_back(modelGuid);
    for (size_t i = 0; i + 1 < chain.size(); ++i)
        ASSERT_TRUE(Registry().AddRedirect(chain[i], chain[i + 1]));
    const GUID oldest = chain.front();
    ASSERT_NE(Registry().ResolveGuid(oldest), modelGuid) << "one resolve followed the whole chain";

    StartFrameWatchdog();
    EXPECT_EQ(StateOf(oldest), AssetRequestState::Loading);
    EXPECT_FALSE(m_FrameGate.IsReleased()) << "the request waited for the held load";
    EXPECT_EQ(Assets().GetInFlightLoadCount(), 1u) << "the id renamed past one resolve started no load";

    ASSERT_NE(ReleaseAndJoin(modelGuid), nullptr);
    ExpectResident(oldest);
    ExpectResident(modelGuid);
    // Joins any load that an ask after the load started, so that its decode is counted.
    ASSERT_NE(Assets().LoadAssetAsync(modelGuid).get(), nullptr);
    EXPECT_EQ(m_FrameGate.Entered(), 1) << "an ask after the load decoded the model again";
}

// A rename in a mounted source: the redirect is in the mount's store, and the project's store has
// none. The new GUID loads, as with LoadAssetAsync, and both GUIDs read Resident after one decode.
TEST_F(SystemAssetRequestTest, GetAssetOrRequestLoadStartsTheLoadOfAnIdRedirectedInAMountedStore)
{
    HoldMorphModels(/*decodeFails=*/false);
    const std::filesystem::path mountRoot = m_Root / "mount";
    const GUID recordGuid = GUID::Generate();
    const GUID newGuid = GUID::Generate();
    std::filesystem::create_directories(mountRoot);
    std::ofstream(mountRoot / "held_morph_m.gltf", std::ios::binary) << Testing::kHeldTriangleGltf;
    const AssetDatabase::AssetDatabasePaths dbPaths = AssetDatabase::GetDefaultPathsForAssetRoot(mountRoot, {}, {});
    std::filesystem::create_directories(dbPaths.authoritativeFile.parent_path());
    std::ofstream(dbPaths.authoritativeFile, std::ios::binary)
        << "{\"format\":\"assetdb\",\"version\":2}\n"
        << "{\"guid\":\"" << recordGuid.ToString() << "\",\"path\":\"held_morph_m.gltf\",\"type\":\"Model\",\"missing\":false}\n"
        << "{\"redirect_from\":\"" << recordGuid.ToString() << "\",\"redirect_to\":\"" << newGuid.ToString() << "\"}\n";
    AssetSourceDesc mount{};
    mount.Alias = "mount";
    mount.Root = mountRoot;
    mount.DerivedIdentity = false;
    mount.AuthoritativeDbFile = dbPaths.authoritativeFile;
    mount.CacheRoot = dbPaths.cacheRoot;
    mount.Priority = 25;
    mount.RegisterFileWatcher = false;
    ASSERT_TRUE(Assets().RegisterSource(mount));
    Registry().WaitForStartupScan("mount");
    ASSERT_TRUE(Registry().RegisterAsset(mountRoot / "held_morph_m.gltf", "mount"));
    ASSERT_EQ(Registry().GetAssetGUID(mountRoot / "held_morph_m.gltf"), recordGuid) << "the mount took another GUID";
    const auto project = Registry().ProjectSourcePinned();
    ASSERT_FALSE(project && project->HasStore() && project->Store->ResolveRedirect(recordGuid))
        << "the project store holds the redirect too";
    ASSERT_EQ(Registry().ResolveGuid(recordGuid), newGuid) << "the redirect of the mount is not read";

    StartFrameWatchdog();
    EXPECT_EQ(StateOf(newGuid), AssetRequestState::Loading);
    EXPECT_FALSE(m_FrameGate.IsReleased()) << "the request waited for the held load";
    EXPECT_EQ(Assets().GetInFlightLoadCount(), 1u) << "the id redirected in the mount started no load";

    ASSERT_NE(ReleaseAndJoin(newGuid), nullptr);
    ExpectResident(newGuid);
    ExpectResident(recordGuid);
    // Joins any load that an ask after the load started, so that its decode is counted.
    ASSERT_NE(Assets().LoadAssetAsync(newGuid).get(), nullptr);
    EXPECT_EQ(m_FrameGate.Entered(), 1) << "an ask after the load decoded the model again";
}

// A redirected id whose load failed: the failure is kept under the GUID that holds the record,
// so both GUIDs answer CannotLoad and start no new load.
TEST_F(SystemAssetRequestTest, GetAssetOrRequestLoadAnswersCannotLoadForAFailedIdKnownThroughARedirect)
{
    const GUID derived = RegisterHeldMorphModel(/*decodeFails=*/true);
    const GUID stable = GUID::Generate();
    ASSERT_TRUE(Registry().AddRedirect(derived, stable));
    EXPECT_EQ(StateOf(stable), AssetRequestState::Loading);
    ASSERT_EQ(ReleaseAndJoin(stable), nullptr);

    EXPECT_EQ(StateOf(stable), AssetRequestState::CannotLoad);
    EXPECT_EQ(StateOf(derived), AssetRequestState::CannotLoad);
    EXPECT_EQ(Assets().LoadAssetAsync(stable).get(), nullptr);
    EXPECT_EQ(m_FrameGate.Entered(), 1) << "an ask after the failed load decoded the model again";
    EXPECT_EQ(Assets().GetInFlightLoadCount(), 0u);
}

// A frame system asks every frame for an asset that does not change: a failed or unknown id
// must cost no heap request and no load after the first call.
TEST_F(SystemAssetRequestTest, GetAssetOrRequestLoadAnswersAFailedOrUnknownIdWithNoWork)
{
    const GUID failedGuid = RegisterHeldMorphModel(/*decodeFails=*/true);
    EXPECT_EQ(StateOf(failedGuid), AssetRequestState::Loading);
    ASSERT_EQ(ReleaseAndJoin(failedGuid), nullptr);
    const GUID unknownGuid = GUID::Generate();
    EXPECT_EQ(StateOf(unknownGuid), AssetRequestState::CannotLoad);

    constexpr int kFrames = 16;
    uint64 requests = 0;
    {
        const Memory::AllocationCountScope scope(Memory::CountWindow::ThisThread);
        for (int frame = 0; frame < kFrames; ++frame)
        {
            (void)Assets().GetAssetOrRequestLoad(failedGuid);
            (void)Assets().GetAssetOrRequestLoad(unknownGuid);
        }
        requests = scope.Count();
    }
    EXPECT_EQ(requests, 0u) << "a failed or unknown id made heap requests on later calls";
    EXPECT_EQ(m_FrameGate.Entered(), 1) << "a later call loaded the failed model again";
    EXPECT_EQ(Assets().GetInFlightLoadCount(), 0u);
}

TEST_F(SystemAssetRequestTest, MorphTargetSystemDoesNotWaitOnALoadThatIsNotReady)
{
    const GUID modelGuid = RegisterHeldMorphModel();
    MorphTargetSystem morphSystem(&*m_Services);

    ECS::World world(nullptr);
    ECS::Entity entity = world.Create();
    Components::MeshRenderer meshRenderer{};
    meshRenderer.modelAssetGuid.Set(modelGuid);
    meshRenderer.meshId = 0;
    entity.Set(meshRenderer);
    entity.Set(Components::MorphTargetWeights{});
    entity.Set(Components::LocalBounds{});
    world.ProcessCommands();

    StartFrameWatchdog();
    morphSystem.Update(world, kDt);
    EXPECT_FALSE(m_FrameGate.IsReleased()) << "the frame waited for the held model";
    EXPECT_FALSE(Assets().IsAssetLoaded(modelGuid));
    EXPECT_EQ(Assets().GetInFlightLoadCount(), 1u) << "the frame did not request the model";
    EXPECT_EQ(world.GetComponent<Components::MeshRenderer>(entity.GetHandle())->meshGpuHandleId, 0u);

    ASSERT_NE(ReleaseAndJoin(modelGuid), nullptr);
    EXPECT_EQ(m_FrameGate.Entered(), 1);
    morphSystem.Update(world, kDt);
    EXPECT_NE(world.GetComponent<Components::MeshRenderer>(entity.GetHandle())->meshGpuHandleId, 0u)
        << "the frame after the load did not register the model's mesh";
}

TEST_F(SystemAssetRequestTest, LensFlareExtractionSystemDoesNotWaitOnALoadThatIsNotReady)
{
    const GUID textureGuid = RegisterPng("flare_atlas.png");
    const Rendering::TextureHandle texture = UploadTexture(textureGuid);
    ASSERT_TRUE(texture.IsValid());
    const std::string atlas = R"({"texture":")" + textureGuid.ToString() +
                              R"(","sprites":[{"name":"glow","u":0,"v":0,"w":1,"h":1}]})";
    const GUID atlasGuid = RegisterFile("held.flareatlas", atlas.c_str());
    ASSERT_NE(Assets().LoadAssetAsync(atlasGuid).get(), nullptr);
    const GUID definitionGuid = RegisterHeldFlareDefinition(atlasGuid);

    LensFlareExtractionSystem flareSystem(&*m_Services);
    ECS::World world(nullptr);
    ECS::Entity entity = world.Create();
    Components::LensFlareSource source{};
    source.Flare.Set(definitionGuid);
    entity.Set(source);
    entity.Set(Components::WorldTransform{});
    // A light whose flare id the registry does not know draws the built-in flare.
    ECS::Entity unknownFlareLight = world.Create();
    Components::LensFlareSource unknownSource{};
    unknownSource.Flare.Set(GUID::Generate());
    unknownFlareLight.Set(unknownSource);
    unknownFlareLight.Set(Components::WorldTransform{});
    // A light whose flare failed to load, and a light with no flare asset, draw the built-in flare.
    const GUID failedFlareGuid = RegisterFile("broken.flareatlas", "not an atlas");
    ASSERT_EQ(Assets().LoadAssetAsync(failedFlareGuid).get(), nullptr);
    ECS::Entity failedFlareLight = world.Create();
    Components::LensFlareSource failedSource{};
    failedSource.Flare.Set(failedFlareGuid);
    failedFlareLight.Set(failedSource);
    failedFlareLight.Set(Components::WorldTransform{});
    ECS::Entity noFlareLight = world.Create();
    noFlareLight.Set(Components::LensFlareSource{});
    noFlareLight.Set(Components::WorldTransform{});
    world.ProcessCommands();
    const auto& feature = m_Services->EnsureFeature<LensFlareRenderFeature>();

    // While the definition loads, its light draws no flare; the built-in flare has five elements.
    StartFrameWatchdog();
    flareSystem.Update(world, kDt);
    EXPECT_FALSE(m_FrameGate.IsReleased()) << "the frame waited for the held definition";
    EXPECT_FALSE(Assets().IsAssetLoaded(definitionGuid));
    EXPECT_EQ(Assets().GetInFlightLoadCount(), 1u) << "the frame did not request the definition";
    ASSERT_EQ(feature.GetFlares().size(), 3u) << "the light whose flare loads drew a flare, or another light drew none";
    for (const ResolvedFlare& flare : feature.GetFlares())
        EXPECT_EQ(flare.Elements.size(), 5u);

    ASSERT_NE(ReleaseAndJoin(definitionGuid), nullptr);
    EXPECT_EQ(m_FrameGate.Entered(), 1);
    flareSystem.Update(world, kDt);
    ASSERT_EQ(feature.GetFlares().size(), 4u);
    const auto authored = std::find_if(feature.GetFlares().begin(), feature.GetFlares().end(),
                                       [&texture](const ResolvedFlare& flare) { return flare.Atlas == texture; });
    ASSERT_NE(authored, feature.GetFlares().end()) << "the frame after the load did not use the definition";
    EXPECT_EQ(authored->Elements.size(), 1u);
}

// The flare's assets are resident and its texture's upload is scheduled but not flushed: the light
// draws no flare, not the built-in one, until the upload lands.
TEST_F(SystemAssetRequestTest, LensFlareExtractionSystemDrawsNoFlareWhileItsTextureUploadIsScheduled)
{
    const GUID textureGuid = RegisterPng("scheduled_atlas.png");
    ASSERT_NE(Assets().LoadAssetAsync(textureGuid).get(), nullptr);
    const std::string atlas = R"({"texture":")" + textureGuid.ToString() +
                              R"(","sprites":[{"name":"glow","u":0,"v":0,"w":1,"h":1}]})";
    const GUID atlasGuid = RegisterFile("scheduled.flareatlas", atlas.c_str());
    ASSERT_NE(Assets().LoadAssetAsync(atlasGuid).get(), nullptr);
    const GUID definitionGuid = RegisterHeldFlareDefinition(atlasGuid);
    ASSERT_NE(ReleaseAndJoin(definitionGuid), nullptr);

    LensFlareExtractionSystem flareSystem(&*m_Services);
    ECS::World world(nullptr);
    ECS::Entity entity = world.Create();
    Components::LensFlareSource source{};
    source.Flare.Set(definitionGuid);
    entity.Set(source);
    entity.Set(Components::WorldTransform{});
    world.ProcessCommands();
    const auto& feature = m_Services->EnsureFeature<LensFlareRenderFeature>();

    flareSystem.Update(world, kDt);
    ASSERT_TRUE(m_Services->Textures().IsUploadPending(textureGuid)) << "the frame scheduled no upload";
    EXPECT_TRUE(feature.GetFlares().empty()) << "the light drew a flare while its texture upload was scheduled";

    const Rendering::TextureHandle texture = WaitForScheduledUpload(textureGuid);
    ASSERT_TRUE(texture.IsValid()) << "the scheduled upload did not land";
    flareSystem.Update(world, kDt);
    ASSERT_EQ(feature.GetFlares().size(), 1u);
    EXPECT_EQ(feature.GetFlares()[0].Atlas, texture) << "the frame after the upload did not draw the authored flare";
    EXPECT_EQ(feature.GetFlares()[0].Elements.size(), 1u);
}

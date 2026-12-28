// An image that a model file embeds loads through the texture import cook, as an image file does: the
// first open cooks it into the derived cache of the model's source, a later open adopts that artifact,
// and the slots of the model that bind it decide its cook by the rules of an image file's tags (issue 4120).

#include <gtest/gtest.h>

#include "AssetDatabase/AssetDatabasePaths.h"
#include "AssetDatabase/AssetStore_TextJsonl.h"
#include "Assets/AssetManager.h"
#include "Assets/ModelAsset.h"
#include "Assets/TextureAsset.h"
#include "Assets/TextureCook.h"
#include "Assets/Textures/EmbeddedTextureLoad.h"
#include "Assets/Textures/EmbeddedTextureUses.h"
#include "Core/Application.h"
#include "Core/Engine.h"
#include "Engine/Build/TexturePackageCook.h"
#include "Engine/Rendering/Material.h"
#include "Engine/Rendering/MaterialSystem.h"
#include "Engine/Rendering/ModelMaterialBridge.h"
#include "Engine/Rendering/RenderServices.h"
#include "Engine/Rendering/TextureService.h"
#include "HangGuard.h"
#include "HeldJobWorkers.h"
#include "Image/Encode.h"
#include "LogCapture.h"
#include "Memory/Testing/EngineAllocationsCounted.h"
#include "Memory/Testing/ScopedAllocationFault.h"
#include "Rendering/Core/Device.h"
#include "Rendering/Materials/MaterialDocument.h"
#include "SharedHeadlessDevice.h"
#include "TestEnvVar.h"
#include "TestTempDir.h"
#include "Types/FlatMap.h"
#include "Types/Fnv1a.h"
#include "Types/PathUtils.h"
#include "Types/StringUtils.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <future>
#include <memory>
#include <new>
#include <string>
#include <system_error>
#include <thread>
#include <vector>

using namespace GameEngine;
using namespace GameEngine::Engine::Renderer;
using namespace GameEngine::Rendering;
namespace fs = std::filesystem;

namespace GameEngine::Engine::Renderer
{
struct EmbeddedLoadTestAccess
{
    // Ends the one load that waits to start, with no texture and no memory left, as a decode job that throws does.
    static void EndTheWaitingLoadWithoutMemory(TextureService& service)
    {
        const EmbeddedTextureLoad load = std::move(service.m_DeferredEmbeddedLoads.front());
        service.m_DeferredEmbeddedLoads.clear();
        service.m_UploadJobCounter.Add(1);
        const Memory::Testing::ScopedAllocationFault fault{0, 1, Memory::Testing::FaultRepeat::Every};
        load.OnLoaded(nullptr);
    }
};
} // namespace GameEngine::Engine::Renderer

namespace
{

constexpr StringId kAlbedo = HashStringId("albedoMap");
constexpr StringId kNormal = HashStringId("normalMap");
constexpr StringId kMetallicRoughness = HashStringId("metallicRoughnessMap");
constexpr StringId kOcclusion = HashStringId("aoMap");
constexpr uint32 kSize = 64;

// An RGBA image of kSize x kSize. A texel is opaque on every fourth column and clear elsewhere when
// `lines` is set, so a quarter of it passes a Mask cutoff of 0.5; else it is opaque everywhere.
std::vector<uint8> GreyImage(bool lines)
{
    std::vector<uint8> texels(size_t(kSize) * kSize * 4);
    for (uint32 y = 0; y < kSize; ++y)
        for (uint32 x = 0; x < kSize; ++x)
        {
            uint8* texel = &texels[(size_t(y) * kSize + x) * 4];
            texel[0] = uint8(96 + (x & 31));
            texel[1] = uint8(128 + (y & 31));
            texel[2] = 112;
            texel[3] = !lines || x % 4 == 0 ? 255 : 0;
        }
    return texels;
}

// A tangent-space normal map of kSize x kSize with ripples, so its mips lose normal length.
std::vector<uint8> RippleNormals()
{
    std::vector<uint8> texels(size_t(kSize) * kSize * 4);
    for (uint32 y = 0; y < kSize; ++y)
        for (uint32 x = 0; x < kSize; ++x)
        {
            const float nx = 0.6f * std::sin(float(x) * 1.7f);
            const float ny = 0.6f * std::cos(float(y) * 2.3f);
            const float nz = std::sqrt(std::max(0.0f, 1.0f - nx * nx - ny * ny));
            uint8* texel = &texels[(size_t(y) * kSize + x) * 4];
            texel[0] = uint8(std::lround((nx * 0.5f + 0.5f) * 255.0f));
            texel[1] = uint8(std::lround((ny * 0.5f + 0.5f) * 255.0f));
            texel[2] = uint8(std::lround((nz * 0.5f + 0.5f) * 255.0f));
            texel[3] = 255;
        }
    return texels;
}

Vector<EmbeddedImage> ImagesOf(std::initializer_list<std::vector<uint8>> encodedImages)
{
    Vector<EmbeddedImage> images;
    for (const std::vector<uint8>& encoded : encodedImages)
    {
        EmbeddedImage& image = images.emplace_back();
        image.MimeType = "image/png";
        image.Data = ByteBuffer::CopyOf(encoded);
        image.ContentHash = Hashing::Fnv1a64(image.Data.Data(), image.Data.Size());
    }
    return images;
}

std::vector<uint8> Png(const std::vector<uint8>& rgba)
{
    return Image::EncodePng(rgba, kSize, kSize);
}

// The fraction of `rgba` texels whose alpha passes `cutoff`.
float Coverage(const std::vector<uint8>& rgba, float cutoff)
{
    size_t passing = 0;
    for (size_t i = 3; i < rgba.size(); i += 4)
        passing += rgba[i] >= cutoff * 255.0f ? 1 : 0;
    return rgba.empty() ? 0.0f : float(passing) / float(rgba.size() / 4);
}

// Runs on a device that samples no BC formats too: the images then cook to the uncompressed form.
class EmbeddedTextureSlots : public testing::Test
{
  protected:
    void SetUp() override
    {
        m_Device = SharedHeadlessDevice();
        if (!m_Device)
            GTEST_SKIP() << "No Vulkan device available";
        m_PreviousDirectory = fs::current_path();
        m_Workspace = TestUtils::MakeUniqueTempDirectory("ge-embedded-cook");
        fs::create_directories(m_Workspace / "Assets");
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
        StartRenderServices();
        // The model whose source's derived cache holds the artifacts. Its file is never parsed.
        m_ModelPath = m_Workspace / "Assets" / "Hedge.glb";
        std::ofstream(m_ModelPath, std::ios::binary) << "model";
        const auto registered = engine.GetAssetManager().GetRegistry().RegisterAssetByPath(m_ModelPath);
        ASSERT_TRUE(registered.IsOk());
        m_ModelGuid = registered.Value();
        const auto cacheRoot = engine.GetAssetManager().GetRegistry().TryGetCacheRoot(m_ModelGuid);
        ASSERT_TRUE(cacheRoot.has_value());
        m_CookDirectory = *cacheRoot / AssetDatabase::kTextureCacheDirectoryName;
    }

    // The device is shared by the executable's tests, so it stays up. The engine moves the working
    // directory into the workspace, which then cannot be removed until it moves back.
    void TearDown() override
    {
        if (!m_Device)
            return;
        if (m_Services)
            m_Services->Shutdown();
        // After a pipeline build the material system waits on the engine's job pool when it is destroyed.
        m_Services.reset();
        EngineCore::GetInstance().Shutdown();
        fs::current_path(m_PreviousDirectory);
        std::error_code error;
        fs::remove_all(m_Workspace, error);
    }

    void StartRenderServices()
    {
        m_Services = std::make_unique<RenderServices>();
        ASSERT_TRUE(m_Services->Initialize(m_Device));
    }

    // A second open of the project: render services that hold no texture yet.
    void RestartRenderServices()
    {
        m_Services->Shutdown();
        StartRenderServices();
    }

    // A material of the model, as model spawning registers it: `slot` takes the model's image `image`.
    Material* SpawnMaterial(const Vector<EmbeddedImage>& images, const char* slot,
                            MaterialAlphaMode alphaMode = MaterialAlphaMode::Opaque, uint32 image = 0)
    {
        MaterialDocument doc = MaterialDocument::CreateDefaultPBR("EmbeddedCook");
        doc.alphaMode = alphaMode;
        doc.textures[slot] = std::string(kEmbeddedTexturePrefix) + std::to_string(image);
        Material* mat = m_Services->Materials().RegisterMaterialFromDocument(GUID::Generate(), doc);
        if (mat)
            Textures().ResolveEmbeddedTextures(mat, doc, m_ModelGuid, images);
        return mat;
    }

    // Pumps the drain until the material has no bind left waiting on a job.
    void PumpUntilSettled(const Material& mat)
    {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(60);
        while (!Textures().IsMaterialTextureBindingComplete(mat.GetGuid()) &&
               std::chrono::steady_clock::now() < deadline)
        {
            Textures().FlushPendingUploads();
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        Textures().FlushPendingUploads();
        ASSERT_TRUE(Textures().IsMaterialTextureBindingComplete(mat.GetGuid())) << "the upload job never settled";
    }

    // The cooked artifacts in the model's derived cache, companions excluded.
    std::vector<fs::path> Artifacts() const
    {
        std::vector<fs::path> artifacts;
        std::error_code error;
        for (const auto& entry : fs::directory_iterator(m_CookDirectory, error))
            if (entry.path().extension() == ".ktx2" && entry.path().filename().string().find(".nvar.") ==
                                                           std::string::npos)
                artifacts.push_back(entry.path());
        // The first write makes the folder, so a missing folder holds no artifact.
        if (error && error != std::errc::no_such_file_or_directory)
            ADD_FAILURE() << "cannot list " << PathToUtf8(m_CookDirectory) << ": " << error.message();
        return artifacts;
    }

    // An image file of the project with these bytes.
    GUID AddFile(const char* name, const std::vector<uint8>& bytes)
    {
        const fs::path file = m_Workspace / "Assets" / name;
        std::ofstream(file, std::ios::binary)
            .write(reinterpret_cast<const char*>(bytes.data()), std::streamsize(bytes.size()));
        const auto registered = EngineCore::GetInstance().GetAssetManager().GetRegistry().RegisterAssetByPath(file);
        EXPECT_TRUE(registered.IsOk());
        return registered.IsOk() ? registered.Value() : GUID::Null();
    }

    Rendering::TextureFormat BoundFormat(const Material& mat, StringId slot) const
    {
        return m_Device->GetTextureFormat(mat.GetTexture(slot));
    }

    TextureService& Textures() { return m_Services->Textures(); }

    GUID m_ModelGuid;
    fs::path m_ModelPath;
    fs::path m_CookDirectory;
    fs::path m_Workspace;
    fs::path m_PreviousDirectory;
    IDevice* m_Device = nullptr;
    std::unique_ptr<RenderServices> m_Services;
};

class EmbeddedTextureCook : public EmbeddedTextureSlots
{
  protected:
    void SetUp() override
    {
        EmbeddedTextureSlots::SetUp();
        if (!IsSkipped() && (TextureAsset::GetGpuTranscodeTarget() != TextureGpuTranscodeTarget::BC7 ||
                             !IsTextureCookEncoderAvailable()))
            GTEST_SKIP() << "the device samples no BC formats, or this build has no BC encoder";
    }
};

// The engine's asset decode gate has three slots, one of them for textures.
class EmbeddedTextureCookOneSlot : public EmbeddedTextureCook
{
    GameEngine::Testing::ScopedEnvVar m_DecodeSlots{"GE_ASSET_DECODE_MAX", "3"};
};

// The open-time log lines of the import cook: one per cook it starts.
size_t CountCookStarts(const std::vector<std::string>& lines)
{
    return size_t(std::count_if(lines.begin(), lines.end(), [](const std::string& line)
                                { return line.find("Texture cook:") != std::string::npos &&
                                         line.find("started") != std::string::npos; }));
}

} // namespace

// The first open cooks a color image into a block-compressed artifact in the model's derived cache,
// and the slot binds that form.
TEST_F(EmbeddedTextureCook, AColdOpenCooksTheImageIntoTheModelsDerivedCache)
{
    std::vector<std::string> warnings;
    Material* mat = nullptr;
    {
        TestLog::ScopedLogCapture capture(&warnings, Logger::LogLevel::Warning);
        mat = SpawnMaterial(ImagesOf({Png(GreyImage(false))}), "albedoMap");
        ASSERT_NE(mat, nullptr);
        PumpUntilSettled(*mat);
    }

    EXPECT_EQ(BoundFormat(*mat, kAlbedo), Rendering::TextureFormat::BC7_SRGB) << "the image uploaded without the cook";
    // A write that the system refuses leaves no artifact: the load warns and binds the bytes that it cooked.
    EXPECT_EQ(Artifacts().size(), 1u) << "no cooked artifact in " << PathToUtf8(m_CookDirectory) << "\n"
                                      << Join(warnings, "\n");
}

// A second open adopts the artifact of the first: it starts no cook, and the slot binds the cooked form.
TEST_F(EmbeddedTextureCook, ASecondOpenAdoptsTheArtifactAndCooksNothing)
{
    const Vector<EmbeddedImage> images = ImagesOf({Png(GreyImage(false))});
    Material* first = SpawnMaterial(images, "albedoMap");
    ASSERT_NE(first, nullptr);
    PumpUntilSettled(*first);
    ASSERT_EQ(Artifacts().size(), 1u);

    RestartRenderServices();
    std::vector<std::string> lines;
    Material* second = nullptr;
    {
        TestLog::ScopedLogCapture capture(&lines, Logger::LogLevel::Info);
        second = SpawnMaterial(images, "albedoMap");
        ASSERT_NE(second, nullptr);
        PumpUntilSettled(*second);
    }
    EXPECT_EQ(CountCookStarts(lines), 0u) << "the second open cooked the image again";
    EXPECT_EQ(BoundFormat(*second, kAlbedo), Rendering::TextureFormat::BC7_SRGB);
    EXPECT_EQ(Artifacts().size(), 1u);
}

// A Mask material that reads the image as opacity keeps the image's alpha coverage in its small mips,
// as it does for an image file. The model's opaque material binds the same image first: both slots
// then bind the one texture that serves them.
TEST_F(EmbeddedTextureCook, AMaskMaterialsOpacityImageKeepsItsCoverageInItsSmallMips)
{
    const Vector<EmbeddedImage> images = ImagesOf({Png(GreyImage(true))});
    Material* opaque = SpawnMaterial(images, "albedoMap");
    Material* masked = SpawnMaterial(images, "albedoMap", MaterialAlphaMode::Mask);
    ASSERT_NE(opaque, nullptr);
    ASSERT_NE(masked, nullptr);
    PumpUntilSettled(*masked);
    PumpUntilSettled(*opaque);

    EXPECT_EQ(BoundFormat(*masked, kAlbedo), Rendering::TextureFormat::BC7_SRGB) << "the image uploaded without the cook";
    EXPECT_EQ(opaque->GetTexture(kAlbedo), masked->GetTexture(kAlbedo)) << "one image of one model binds one texture";
    const std::vector<fs::path> artifacts = Artifacts();
    ASSERT_EQ(artifacts.size(), 1u) << "no cooked artifact in " << PathToUtf8(m_CookDirectory);

    TextureAsset cooked(GUID::Generate(), artifacts.front());
    ASSERT_TRUE(cooked.Load());
    const auto& levels = cooked.GetMipChain();
    ASSERT_GE(levels.size(), 3u);
    const TextureMipDesc& smallest = levels.back();
    std::vector<uint8> rgba;
    ASSERT_TRUE(DecodeBlockPayloadRGBA8(GameEngine::TextureFormat::BC7, smallest.Width, smallest.Height,
                                        cooked.GetPixelData() + smallest.Offset, size_t(smallest.Size), rgba));
    const float sourceCoverage = Coverage(GreyImage(true), 0.5f);
    EXPECT_NEAR(Coverage(rgba, 0.5f), sourceCoverage, 0.1f)
        << "the " << smallest.Width << "x" << smallest.Height << " mip lost the image's alpha coverage";
}

// The materials of a model bind their images before the next flush starts a cook. An image that an
// opaque and a Mask material share cooks once, for both uses, also when the workers are idle.
TEST_F(EmbeddedTextureCook, AnImageThatTwoMaterialsUseTwoWaysCooksOnce)
{
    constexpr auto kIdleWorkersStartAJob = std::chrono::milliseconds(200);
    const Vector<EmbeddedImage> images = ImagesOf({Png(GreyImage(true))});
    std::vector<std::string> lines;
    {
        TestLog::ScopedLogCapture capture(&lines, Logger::LogLevel::Info);
        Material* opaque = SpawnMaterial(images, "albedoMap");
        ASSERT_NE(opaque, nullptr);
        std::this_thread::sleep_for(kIdleWorkersStartAJob);
        Material* masked = SpawnMaterial(images, "albedoMap", MaterialAlphaMode::Mask);
        ASSERT_NE(masked, nullptr);
        PumpUntilSettled(*masked);
        PumpUntilSettled(*opaque);
    }
    EXPECT_EQ(CountCookStarts(lines), 1u) << "a cook ran for a key that the Mask material replaced";
    EXPECT_EQ(Artifacts().size(), 1u);
}

// An image that a model reads as color, as a normal map and as data has one texture for each: the slots of
// one read share a texture, and the order of the binds changes nothing.
TEST_F(EmbeddedTextureCook, AnImageReadInDifferentWaysBindsOneTextureForEach)
{
    const Vector<EmbeddedImage> images = ImagesOf({Png(RippleNormals())});
    const std::vector<const char*> orders[] = {{"albedoMap", "normalMap", "aoMap", "metallicRoughnessMap"},
                                               {"metallicRoughnessMap", "aoMap", "normalMap", "albedoMap"}};
    for (const std::vector<const char*>& order : orders)
    {
        SCOPED_TRACE(order.front());
        RestartRenderServices();
        FlatMap<StringId, Material*> bySlot;
        for (const char* slot : order)
            bySlot.InsertOrAssign(HashStringId(slot), SpawnMaterial(images, slot));
        for (const auto& [slot, mat] : bySlot)
        {
            ASSERT_NE(mat, nullptr);
            PumpUntilSettled(*mat);
        }
        EXPECT_EQ(BoundFormat(**bySlot.Find(kAlbedo), kAlbedo), Rendering::TextureFormat::BC7_SRGB);
        EXPECT_EQ(BoundFormat(**bySlot.Find(kNormal), kNormal), Rendering::TextureFormat::BC5_UNORM);
        EXPECT_EQ(BoundFormat(**bySlot.Find(kMetallicRoughness), kMetallicRoughness),
                  Rendering::TextureFormat::BC7_UNORM);
        EXPECT_EQ((*bySlot.Find(kOcclusion))->GetTexture(kOcclusion),
                  (*bySlot.Find(kMetallicRoughness))->GetTexture(kMetallicRoughness));
        EXPECT_EQ(Artifacts().size(), 3u);
    }
}

// A normal map binds with its normal-variance companion, as an image file does.
TEST_F(EmbeddedTextureCook, ANormalMapBindsItsVarianceCompanion)
{
    Material* mat = SpawnMaterial(ImagesOf({Png(RippleNormals())}), "normalMap");
    ASSERT_NE(mat, nullptr);
    PumpUntilSettled(*mat);

    EXPECT_EQ(BoundFormat(*mat, kNormal), Rendering::TextureFormat::BC5_UNORM) << "the normal map uploaded without the cook";
    EXPECT_NE(mat->GetNormalVarianceIndex(), 0u);
    EXPECT_NE(mat->GetNormalVarianceIndex(), Textures().DefaultBlackBindlessIndex())
        << "the normal map has no variance companion";
}

namespace
{

enum class SlotStep
{
    TakeImage,
    TakeEmptyImage,
    TakeImageOfAnEmptyModel,
    TakeBrokenImage,
    TakeMalformedImage, // the model's document names no image index
    TakeFile,
    TakeBrokenFile,
    ReloadFile,
    ChangeFileSettings,
    RestoreFile, // a runtime texture on the slot ended
    NameImage,   // the document names the image again, as the undo of a texture assign does
    NameNothing, // the document's reference is no texture
    RegisterWithNothing,
    LoseModel, // the model leaves memory
    Clear,
    Settle,
};

enum class SlotShows
{
    Image,
    File,
    Nothing,
};

// What happened to a slot before the model's image changes its texture, and what the slot must show after.
struct SlotState
{
    const char* Name;
    std::vector<SlotStep> Steps;
    SlotShows After;
    bool NeedsReload = false; // only a reload of the model gives the image
};

const std::vector<SlotState>& SlotStates()
{
    using enum SlotStep;
    static const std::vector<SlotState> states = {
        {"that shows the image", {TakeImage, Settle}, SlotShows::Image},
        {"that waits for the image", {TakeImage}, SlotShows::Image},
        {"that shows the image that replaced a file", {TakeFile, TakeImage, Settle}, SlotShows::Image},
        {"that waits for the image that replaced a file", {TakeFile, TakeImage}, SlotShows::Image},
        {"that shows a file", {TakeImage, Settle, TakeFile, Settle}, SlotShows::File},
        {"that waits for a file", {TakeImage, Settle, TakeFile}, SlotShows::File},
        {"that waits for a file that reloads", {TakeFile, TakeImage, ReloadFile}, SlotShows::File},
        {"that waits for the image when its file's settings change",
         {TakeFile, Settle, TakeImage, ChangeFileSettings},
         SlotShows::File},
        {"that takes its file back", {TakeFile, TakeImage, RestoreFile}, SlotShows::File},
        {"whose file assign is undone", {TakeImage, Settle, TakeFile, Settle, NameImage}, SlotShows::Image},
        {"whose waiting file assign is undone", {TakeImage, TakeFile, NameImage}, SlotShows::Image},
        {"whose file failed", {TakeImage, Settle, TakeBrokenFile, Settle}, SlotShows::Nothing},
        {"that was cleared", {TakeImage, Settle, Clear}, SlotShows::Nothing},
        {"that was cleared while it waited", {TakeImage, Clear}, SlotShows::Nothing},
        {"that names no texture while a file loads", {TakeFile, NameNothing}, SlotShows::Nothing},
        {"that names no texture while the image loads", {TakeImage, NameNothing}, SlotShows::Nothing},
        {"that registers with no texture while a file loads", {TakeFile, RegisterWithNothing}, SlotShows::Nothing},
        {"whose model names no image index while a file loads", {TakeFile, TakeMalformedImage}, SlotShows::Nothing},
        {"whose image had no bytes", {TakeFile, TakeEmptyImage}, SlotShows::Image, true},
        {"whose image had no bytes when its file landed", {TakeFile, TakeEmptyImage, Settle}, SlotShows::Image, true},
        {"whose model had no images", {TakeFile, TakeImageOfAnEmptyModel, Settle}, SlotShows::Image, true},
        {"whose image failed", {TakeFile, TakeBrokenImage, Settle}, SlotShows::Image, true},
        {"whose model left memory", {TakeFile, TakeImage, Settle, LoseModel}, SlotShows::Image, true},
        {"whose model left memory while it waited", {TakeFile, TakeImage, LoseModel}, SlotShows::Image, true},
    };
    return states;
}

} // namespace

// The last bind owns a slot. When the model's image changes its texture (another slot widens its uses, or the
// model reloads), a slot that the image took last shows the new texture, whatever it showed or waited for. A
// slot that a file or no texture took later stays as it is.
TEST_F(EmbeddedTextureSlots, AnImageThatChangesItsTextureTakesTheSlotsThatItTookLast)
{
    const std::vector<uint8> broken = {0x89, 'P', 'N', 'G', 0, 1, 2, 3, 4, 5, 6, 7};
    const Vector<EmbeddedImage> images = ImagesOf({Png(GreyImage(true))});
    const GUID file = AddFile("File.png", Png(RippleNormals()));
    const GUID brokenFile = AddFile("Broken.png", broken);
    MaterialDocument imageDocument = MaterialDocument::CreateDefaultPBR("Slot");
    imageDocument.textures["albedoMap"] = std::string(kEmbeddedTexturePrefix) + "0";
    MaterialDocument clearedDocument = imageDocument;
    clearedDocument.textures["albedoMap"].clear();
    MaterialDocument nothingDocument = imageDocument;
    nothingDocument.textures["albedoMap"] = "no texture";
    MaterialDocument malformedDocument = imageDocument;
    malformedDocument.textures["albedoMap"] = std::string(kEmbeddedTexturePrefix) + "x";

    const auto take = [&](Material& mat, SlotStep step)
    {
        switch (step)
        {
        case SlotStep::TakeImage: Textures().ResolveEmbeddedTextures(&mat, imageDocument, m_ModelGuid, images); break;
        case SlotStep::TakeEmptyImage:
            Textures().ResolveEmbeddedTextures(&mat, imageDocument, m_ModelGuid, ImagesOf({{}}));
            break;
        case SlotStep::TakeImageOfAnEmptyModel:
            Textures().ResolveEmbeddedTextures(&mat, imageDocument, m_ModelGuid, {});
            break;
        case SlotStep::TakeBrokenImage:
            Textures().ResolveEmbeddedTextures(&mat, imageDocument, m_ModelGuid, ImagesOf({broken}));
            break;
        case SlotStep::TakeMalformedImage:
            Textures().ResolveEmbeddedTextures(&mat, malformedDocument, m_ModelGuid, images);
            break;
        case SlotStep::TakeFile:
            Textures().BindMaterialTextureRef(&mat, mat.GetGuid(), kAlbedo, file, std::nullopt);
            break;
        case SlotStep::TakeBrokenFile:
            Textures().BindMaterialTextureRef(&mat, mat.GetGuid(), kAlbedo, brokenFile, std::nullopt);
            break;
        case SlotStep::ReloadFile: Textures().Evict(file); break;
        case SlotStep::ChangeFileSettings:
            Textures().RequestReupload(file);
            Textures().FlushPendingUploads();
            break;
        case SlotStep::RestoreFile: Textures().RestoreMaterialTextureBinding(&mat, mat.GetGuid(), kAlbedo); break;
        case SlotStep::NameImage: Textures().UpdateMaterialTextures(mat.GetGuid(), imageDocument); break;
        case SlotStep::NameNothing: Textures().UpdateMaterialTextures(mat.GetGuid(), nothingDocument); break;
        case SlotStep::RegisterWithNothing:
            m_Services->Materials().RegisterMaterialFromDocument(mat.GetGuid(), nothingDocument);
            break;
        case SlotStep::LoseModel: Textures().ReloadEmbeddedForModel(m_ModelGuid, {}); break;
        case SlotStep::Clear: Textures().UpdateMaterialTextures(mat.GetGuid(), clearedDocument); break;
        case SlotStep::Settle: PumpUntilSettled(mat); break;
        }
    };
    struct ImageChange
    {
        const char* Name;
        bool Reload; // else another material widens the uses of the image
        TextureGpuTranscodeTarget Target;
    };
    // The device's own target is last, so the next test finds it.
    const TextureGpuTranscodeTarget deviceTarget = TextureAsset::GetGpuTranscodeTarget();
    const ImageChange changes[] = {{"model reload without BC formats", true, TextureGpuTranscodeTarget::RGBA32},
                                   {"wider uses", false, deviceTarget},
                                   {"model reload", true, deviceTarget}};
    for (const SlotState& state : SlotStates())
        for (const ImageChange& change : changes)
        {
            if (state.NeedsReload && !change.Reload)
                continue;
            SCOPED_TRACE(std::string("a slot ") + state.Name + ", " + change.Name);
            RestartRenderServices();
            TextureAsset::SetGpuTranscodeTarget(change.Target);
            Material* mat = m_Services->Materials().RegisterMaterialFromDocument(
                GUID::Generate(), MaterialDocument::CreateDefaultPBR("Slot"));
            ASSERT_NE(mat, nullptr);
            for (const SlotStep step : state.Steps)
                take(*mat, step);
            EXPECT_LE(Textures().PendingMaterialTextureBindCount(), 1u) << "two textures wait for one slot";

            if (change.Reload)
                Textures().ReloadEmbeddedForModel(m_ModelGuid, images);
            Material* other =
                SpawnMaterial(images, "albedoMap", change.Reload ? MaterialAlphaMode::Opaque : MaterialAlphaMode::Mask);
            ASSERT_NE(other, nullptr);
            PumpUntilSettled(*other);
            PumpUntilSettled(*mat);

            const TextureHandle shown = mat->GetTexture(kAlbedo);
            const TextureHandle expected = state.After == SlotShows::Image  ? other->GetTexture(kAlbedo)
                                           : state.After == SlotShows::File ? Textures().GetOrUpload(file)
                                                                            : TextureHandle{};
            EXPECT_EQ(shown, expected);
            EXPECT_EQ(shown.IsValid(), state.After != SlotShows::Nothing);
            EXPECT_TRUE(!shown.IsValid() || m_Device->IsTextureAlive(shown));
        }
}

// The editor's export of a model's materials binds each slot of a material file to the extracted image file and
// then to the model's image. A reload of the unchanged model starts the uses of the image again, and a Mask
// material widens them inside the reload: each slot still shows the image.
TEST_F(EmbeddedTextureSlots, AReloadKeepsTheImageOfTheMaterialFilesThatAModelMade)
{
    const std::vector<uint8> png = Png(GreyImage(true));
    const Vector<EmbeddedImage> images = ImagesOf({png});
    const GUID extracted = AddFile("Hedge_tex0.png", png);
    constexpr MaterialAlphaMode modes[] = {MaterialAlphaMode::Opaque, MaterialAlphaMode::Mask,
                                           MaterialAlphaMode::Opaque};
    std::vector<Material*> materials;
    for (const MaterialAlphaMode mode : modes)
        materials.push_back(SpawnMaterial(images, "albedoMap", mode));
    for (const MaterialAlphaMode mode : modes)
    {
        MaterialDocument placeholders = MaterialDocument::CreateDefaultPBR("Exported");
        placeholders.alphaMode = mode;
        placeholders.textures["albedoMap"] = std::string(kEmbeddedTexturePrefix) + "0";
        MaterialDocument document = placeholders;
        document.textures["albedoMap"] = extracted.ToString();
        materials.push_back(m_Services->Materials().RegisterMaterialFromDocument(GUID::Generate(), document));
        ASSERT_NE(materials.back(), nullptr);
        Textures().ResolveEmbeddedTextures(materials.back(), placeholders, m_ModelGuid, images);
    }
    for (const Material* mat : materials)
        PumpUntilSettled(*mat);
    Textures().ReloadEmbeddedForModel(m_ModelGuid, images);
    for (const Material* mat : materials)
        PumpUntilSettled(*mat);

    const TextureHandle image = materials.front()->GetTexture(kAlbedo);
    EXPECT_TRUE(image.IsValid());
    for (size_t index = 0; index < materials.size(); ++index)
        EXPECT_EQ(materials[index]->GetTexture(kAlbedo), image) << "material " << index;
}

// The document of a material names the model's image again after an image file took the slot: the undo of a
// texture assign. The slot shows the image, or waits for it while it loads, and needs no reload of the model.
TEST_F(EmbeddedTextureSlots, AnUndoneTextureAssignShowsTheImageAgain)
{
    const Vector<EmbeddedImage> images = ImagesOf({Png(GreyImage(false))});
    MaterialDocument imageDocument = MaterialDocument::CreateDefaultPBR("Assigned");
    imageDocument.textures["albedoMap"] = std::string(kEmbeddedTexturePrefix) + "0";
    MaterialDocument fileDocument = imageDocument;
    fileDocument.textures["albedoMap"] = AddFile("File.png", Png(RippleNormals())).ToString();
    for (const bool loaded : {true, false})
    {
        SCOPED_TRACE(loaded ? "the image is loaded" : "the image loads");
        RestartRenderServices();
        const Material* mat = SpawnMaterial(images, "albedoMap");
        const Material* other = SpawnMaterial(images, "albedoMap");
        ASSERT_NE(mat, nullptr);
        ASSERT_NE(other, nullptr);
        if (loaded)
            PumpUntilSettled(*mat);
        Textures().UpdateMaterialTextures(mat->GetGuid(), fileDocument);
        if (loaded)
            PumpUntilSettled(*mat);
        Textures().UpdateMaterialTextures(mat->GetGuid(), imageDocument);
        PumpUntilSettled(*mat);
        PumpUntilSettled(*other);
        EXPECT_TRUE(mat->GetTexture(kAlbedo).IsValid());
        EXPECT_EQ(mat->GetTexture(kAlbedo), other->GetTexture(kAlbedo));
    }
}

// A material that goes while its slot waits for a texture takes the wait with it: a material that has its GUID
// later does not get the texture.
TEST_F(EmbeddedTextureSlots, AMaterialThatGoesDropsTheBindsThatWait)
{
    const GUID file = AddFile("File.png", Png(RippleNormals()));
    const GUID guid = GUID::Generate();
    const MaterialDocument document = MaterialDocument::CreateDefaultPBR("Gone");
    Material* first = m_Services->Materials().RegisterMaterialFromDocument(guid, document);
    ASSERT_NE(first, nullptr);
    Textures().BindMaterialTextureRef(first, guid, kAlbedo, file, std::nullopt);
    m_Services->Materials().Registry().Unregister(guid);
    EXPECT_EQ(Textures().PendingMaterialTextureBindCount(), 0u);

    const Material* second = m_Services->Materials().RegisterMaterialFromDocument(guid, document);
    ASSERT_NE(second, nullptr);
    PumpUntilSettled(*second);
    EXPECT_FALSE(second->GetTexture(kAlbedo).IsValid());
}

// One image file can hold occlusion, roughness and metalness. Both slots record what they need of it before its
// load starts, so the file loads once and no reload follows. The order of the slots in the document is the hash
// map's: with both orders of insertion, one bind order starts at the slot that needs less.
TEST_F(EmbeddedTextureSlots, AnImageFileInTwoSlotsOfAMaterialLoadsOnce)
{
    AssetManager& assets = EngineCore::GetInstance().GetAssetManager();
    for (const int round : {0, 1, 2, 3})
    {
        const bool edited = round >= 2;
        const bool occlusionFirst = round % 2 == 0;
        SCOPED_TRACE(edited ? "an edit of the material" : "a registration of the material");
        SCOPED_TRACE(occlusionFirst ? "occlusion inserted first" : "metallic-roughness inserted first");
        const std::string name = "Packed" + std::to_string(round) + ".png";
        const GUID file = AddFile(name.c_str(), Png(RippleNormals()));
        const GUID guid = GUID::Generate();
        MaterialDocument doc = MaterialDocument::CreateDefaultPBR("Packed");
        Material* mat = edited ? m_Services->Materials().RegisterMaterialFromDocument(guid, doc) : nullptr;
        doc.textures.clear(); // the default document names a slot already, which fixes the order
        doc.textures[occlusionFirst ? "aoMap" : "metallicRoughnessMap"] = file.ToString();
        doc.textures[occlusionFirst ? "metallicRoughnessMap" : "aoMap"] = file.ToString();

        std::vector<std::string> lines;
        {
            TestLog::ScopedLogCapture capture(&lines);
            if (edited)
                Textures().UpdateMaterialTextures(guid, doc);
            else
                mat = m_Services->Materials().RegisterMaterialFromDocument(guid, doc);
            ASSERT_NE(mat, nullptr);
            PumpUntilSettled(*mat);
            // Starts the reload that a slot asked for while the load ran.
            assets.Update();
        }
        EXPECT_EQ(TestLog::CountLinesContaining(lines, "Auto-reloading asset"), 0u) << Join(lines, "\n");
        std::string usage;
        assets.GetRegistry().TryGetSessionOrStoredMetaValue(m_Workspace / "Assets" / name, kTextureUsageMetaKey, usage);
        EXPECT_EQ(usage, "packed");
    }
}

// A slot that was cleared while its texture loaded stays empty when the texture lands.
TEST_F(EmbeddedTextureSlots, AClearedSlotStaysEmptyWhenItsTextureLands)
{
    const Vector<EmbeddedImage> images = ImagesOf({Png(GreyImage(false))});
    const GUID file = AddFile("File.png", Png(RippleNormals()));
    MaterialDocument cleared = MaterialDocument::CreateDefaultPBR("Cleared");
    cleared.textures["albedoMap"].clear();
    for (const bool embedded : {true, false})
    {
        SCOPED_TRACE(embedded ? "an image of the model" : "an image file");
        const auto spawn = [&]
        {
            Material* mat = embedded ? SpawnMaterial(images, "albedoMap")
                                     : m_Services->Materials().RegisterMaterialFromDocument(
                                           GUID::Generate(), MaterialDocument::CreateDefaultPBR("File"));
            if (mat && !embedded)
                Textures().BindMaterialTextureRef(mat, mat->GetGuid(), kAlbedo, file, std::nullopt);
            return mat;
        };
        Material* mat = spawn();
        Material* other = spawn();
        ASSERT_NE(mat, nullptr);
        ASSERT_NE(other, nullptr);
        Textures().UpdateMaterialTextures(mat->GetGuid(), cleared);
        PumpUntilSettled(*other);
        PumpUntilSettled(*mat);
        EXPECT_TRUE(other->GetTexture(kAlbedo).IsValid());
        EXPECT_FALSE(mat->GetTexture(kAlbedo).IsValid());
    }
}

// A reload of the model with a changed image cooks the new image, binds it, and releases the old texture.
TEST_F(EmbeddedTextureCook, AReloadWithAChangedImageCooksAndBindsTheNewImage)
{
    Material* mat = SpawnMaterial(ImagesOf({Png(GreyImage(false))}), "albedoMap");
    ASSERT_NE(mat, nullptr);
    PumpUntilSettled(*mat);
    const TextureHandle before = mat->GetTexture(kAlbedo);

    Textures().ReloadEmbeddedForModel(m_ModelGuid, ImagesOf({Png(GreyImage(true))}));
    PumpUntilSettled(*mat);

    const TextureHandle after = mat->GetTexture(kAlbedo);
    EXPECT_NE(after, before);
    EXPECT_TRUE(m_Device->IsTextureAlive(after));
    EXPECT_FALSE(m_Device->IsTextureAlive(before));
    EXPECT_EQ(BoundFormat(*mat, kAlbedo), Rendering::TextureFormat::BC7_SRGB) << "the new image uploaded without the cook";
    EXPECT_EQ(Artifacts().size(), 2u);
}

// A model that leaves memory while its image cooks leaves no texture behind: the job's result is
// dropped, and the slot shows its default.
TEST_F(EmbeddedTextureCook, AModelThatLeavesWhileItsImageCooksLeavesNoTexture)
{
    Material* mat = SpawnMaterial(ImagesOf({Png(GreyImage(false))}), "albedoMap");
    ASSERT_NE(mat, nullptr);
    Textures().ReloadEmbeddedForModel(m_ModelGuid, {});
    PumpUntilSettled(*mat);

    EXPECT_FALSE(mat->GetTexture(kAlbedo).IsValid());
    EXPECT_TRUE(mat->IsTextureAwaited(static_cast<uint32_t>(TextureSlot::kAlbedo)));
    EXPECT_EQ(Textures().PendingMaterialTextureBindCount(), 0u);
}

// An image that does not decode logs one error line that names its model and the image, and its slot
// keeps its default.
TEST_F(EmbeddedTextureCook, ACorruptImageLogsOneLineThatNamesTheModelAndTheImage)
{
    const std::vector<uint8> corrupt = {0x89, 'P', 'N', 'G', 0, 1, 2, 3, 4, 5, 6, 7};
    std::vector<Logger::LogMessage> lines;
    Material* mat = nullptr;
    {
        TestLog::ScopedLogCapture capture(&lines, Logger::LogLevel::Error);
        mat = SpawnMaterial(ImagesOf({corrupt}), "albedoMap");
        ASSERT_NE(mat, nullptr);
        PumpUntilSettled(*mat);
    }
    EXPECT_FALSE(mat->GetTexture(kAlbedo).IsValid());
    EXPECT_TRUE(mat->IsTextureAwaited(static_cast<uint32_t>(TextureSlot::kAlbedo)));
    ASSERT_EQ(lines.size(), 1u) << (lines.empty() ? std::string("no error line") : lines.front().Message);
    EXPECT_NE(lines.front().Message.find("Hedge.glb image 0"), std::string::npos) << lines.front().Message;
}

// The images of a cold open wait for a texture slot of the asset decode gate, as image files do, and run
// in the Background lane: they take neither the other workers nor the frame's lane.
TEST_F(EmbeddedTextureCookOneSlot, ColdImagesTakeTheTextureSlotsOfTheGateInTheBackgroundLane)
{
    const Vector<EmbeddedImage> images = ImagesOf({Png(GreyImage(false)), Png(GreyImage(true)), Png(RippleNormals())});
    std::vector<Material*> materials;
    for (uint32 image = 0; image < images.size(); ++image)
        materials.push_back(SpawnMaterial(images, "albedoMap", MaterialAlphaMode::Opaque, image));
    m_Services->Materials().FlushAsyncMaterialCompiles();

    GameEngine::Testing::WorkerHold hold;
    ASSERT_TRUE(hold.AllHeld());
    const auto before = GameEngine::Testing::LaneQueues::Now();
    Textures().FlushPendingUploads();
    const auto after = GameEngine::Testing::LaneQueues::Now();
    EXPECT_EQ(after.Normal, before.Normal) << "an image queued in the frame's lane";
    EXPECT_EQ(after.Background, before.Background + 1) << "the images did not wait for the one texture slot";
    hold.Release();

    for (const Material* mat : materials)
    {
        ASSERT_NE(mat, nullptr);
        PumpUntilSettled(*mat);
        EXPECT_EQ(BoundFormat(*mat, kAlbedo), Rendering::TextureFormat::BC7_SRGB);
    }
}

// A model that leaves memory while its images wait for the gate cancels them: none cooks.
TEST_F(EmbeddedTextureCookOneSlot, AModelThatLeavesCancelsItsImagesThatWaitForTheGate)
{
    const Vector<EmbeddedImage> images = ImagesOf({Png(GreyImage(false)), Png(GreyImage(true))});
    Material* first = SpawnMaterial(images, "albedoMap");
    Material* second = SpawnMaterial(images, "albedoMap", MaterialAlphaMode::Opaque, 1);
    ASSERT_NE(first, nullptr);
    ASSERT_NE(second, nullptr);
    std::vector<std::string> lines;
    {
        TestLog::ScopedLogCapture capture(&lines, Logger::LogLevel::Info);
        GameEngine::Testing::WorkerHold hold;
        ASSERT_TRUE(hold.AllHeld());
        Textures().FlushPendingUploads();
        Textures().ReloadEmbeddedForModel(m_ModelGuid, {});
        EXPECT_EQ(Textures().PendingMaterialTextureBindCount(), 0u);
        hold.Release();
        m_Services->Shutdown(); // waits for the loads that started
    }
    EXPECT_EQ(CountCookStarts(lines), 0u);
    EXPECT_TRUE(Artifacts().empty());
}

// A cancelled load that waits for the gate ends inside the cancel, and not when the cook before it ends.
TEST_F(EmbeddedTextureCookOneSlot, ACancelledLoadThatWaitsForTheGateEndsInsideTheCancel)
{
    AssetManager& assets = EngineCore::GetInstance().GetAssetManager();
    std::atomic<int> loaded{0};
    std::atomic<int> withdrawn{0};
    const auto start = [&](bool lines)
    {
        EmbeddedTextureLoad load{.Key = GUID::Generate(), .ModelGuid = m_ModelGuid, .DisplayPath = "image.png"};
        load.Bytes = ByteBuffer::CopyOf(Png(GreyImage(lines)));
        load.ContentHash = Hashing::Fnv1a64(load.Bytes.Data(), load.Bytes.Size());
        load.CancelRequested = std::make_shared<std::atomic<bool>>(false);
        load.OnLoaded = [&](SharedPtr<TextureAsset> texture) { ++(texture ? loaded : withdrawn); };
        const std::shared_ptr<std::atomic<bool>> cancel = load.CancelRequested;
        assets.LoadEmbeddedTexture(std::move(load));
        return cancel;
    };
    GameEngine::Testing::WorkerHold hold;
    ASSERT_TRUE(hold.AllHeld());
    start(false); // takes the one slot
    const auto cancel = start(true);
    assets.CancelEmbeddedTextureLoad(cancel);
    EXPECT_EQ(withdrawn, 1);
    hold.Release();
    EXPECT_TRUE(Tests::HoldsBeforeHangGuard([&] { return loaded == 1; }));
    EXPECT_EQ(withdrawn, 1);
}

// An owner that throws when it hears of the end of its load hears of it once, from the decode job and from a
// cancel, and gets one error line. The load still ends: the asset manager's shutdown waits for each.
TEST_F(EmbeddedTextureCookOneSlot, AnOwnerThatThrowsHearsOfTheEndOfItsLoadOnce)
{
    AssetManager& assets = EngineCore::GetInstance().GetAssetManager();
    std::atomic<int> decoded{0};
    std::atomic<int> cancelled{0};
    const auto start = [&](std::atomic<int>& calls)
    {
        EmbeddedTextureLoad load{.Key = GUID::Generate(), .ModelGuid = m_ModelGuid, .DisplayPath = "image.png"};
        load.Bytes = ByteBuffer::CopyOf(Png(GreyImage(false)));
        load.ContentHash = Hashing::Fnv1a64(load.Bytes.Data(), load.Bytes.Size());
        load.CancelRequested = std::make_shared<std::atomic<bool>>(false);
        load.OnLoaded = [&calls](SharedPtr<TextureAsset>)
        {
            ++calls;
            throw std::bad_alloc();
        };
        const std::shared_ptr<std::atomic<bool>> cancel = load.CancelRequested;
        assets.LoadEmbeddedTexture(std::move(load));
        return cancel;
    };
    std::vector<std::string> errors;
    {
        TestLog::ScopedLogCapture capture(&errors, Logger::LogLevel::Error);
        GameEngine::Testing::WorkerHold hold;
        ASSERT_TRUE(hold.AllHeld());
        start(decoded); // takes the one slot
        const auto cancel = start(cancelled);
        assets.CancelEmbeddedTextureLoad(cancel);
        hold.Release();
        EXPECT_TRUE(Tests::HoldsBeforeHangGuard([&] { return decoded > 0; }));
        m_Services->Shutdown();
        m_Services.reset();
        assets.Shutdown();
    }
    EXPECT_EQ(decoded, 1);
    EXPECT_EQ(cancelled, 1);
    EXPECT_EQ(std::ranges::count_if(errors, [](const std::string& line)
                                    { return line.find("image.png") != std::string::npos; }), 2) << Join(errors, "\n");
}

// An image that does not cook decodes to RGBA: one gray channel gives gray, not red.
TEST_F(EmbeddedTextureCook, AGrayImageThatDoesNotCookLoadsAsGray)
{
    std::vector<uint8> tga = {0, 0, 3, 0, 0, 0, 0, 0, 0, 0, 0, 0, 2, 0, 1, 0, 8, 0x20, 40, 200}; // 2 x 1, 8 bits
    EmbeddedTextureLoad load{.Key = GUID::Generate(), .DisplayPath = "gray.tga"};
    load.ModelGuid = GUID::Generate(); // no source, so no derived cache to cook into
    load.Bytes = ByteBuffer::CopyOf(tga);
    load.ContentHash = Hashing::Fnv1a64(tga.data(), tga.size());
    load.CancelRequested = std::make_shared<std::atomic<bool>>(false);
    std::promise<SharedPtr<TextureAsset>> ended;
    load.OnLoaded = [&](SharedPtr<TextureAsset> texture) { ended.set_value(std::move(texture)); };
    EngineCore::GetInstance().GetAssetManager().LoadEmbeddedTexture(std::move(load));
    const SharedPtr<TextureAsset> texture = ended.get_future().get();
    ASSERT_NE(texture, nullptr);
    ASSERT_EQ(texture->GetChannels(), 4u);
    const std::vector<uint8> expected = {40, 40, 40, 255, 200, 200, 200, 255};
    EXPECT_EQ(std::vector<uint8>(texture->GetPixelData(), texture->GetPixelData() + expected.size()), expected);
}

namespace
{

// A GLB holding one triangle whose Mask material reads image 0 as its base color and its occlusion, and
// image 1 as its normal map. Both images live in the binary chunk.
std::vector<uint8> HedgeGlb(const std::vector<uint8>& basePng, const std::vector<uint8>& normalPng)
{
    const auto padded = [](size_t size) { return (size + 3) & ~size_t(3); };
    std::vector<uint8> bin;
    const float positions[] = {0, 0, 0, 1, 0, 0, 0, 1, 0};
    bin.insert(bin.end(), reinterpret_cast<const uint8*>(positions),
               reinterpret_cast<const uint8*>(positions) + sizeof(positions));
    const size_t baseOffset = bin.size();
    bin.insert(bin.end(), basePng.begin(), basePng.end());
    bin.resize(padded(bin.size()));
    const size_t normalOffset = bin.size();
    bin.insert(bin.end(), normalPng.begin(), normalPng.end());
    bin.resize(padded(bin.size()));
    std::string json =
        R"({"asset":{"version":"2.0"},"scene":0,"scenes":[{"nodes":[0]}],"nodes":[{"mesh":0}],)"
        R"("meshes":[{"primitives":[{"attributes":{"POSITION":0},"material":0}]}],)"
        R"("accessors":[{"bufferView":0,"componentType":5126,"count":3,"type":"VEC3","min":[0,0,0],"max":[1,1,0]}],)"
        R"("materials":[{"name":"Leaves","alphaMode":"MASK","alphaCutoff":0.5,)"
        R"("pbrMetallicRoughness":{"baseColorTexture":{"index":0}},"normalTexture":{"index":1},"occlusionTexture":{"index":0}}],)"
        R"("textures":[{"source":0},{"source":1}],)"
        R"("images":[{"bufferView":1,"mimeType":"image/png"},{"bufferView":2,"mimeType":"image/png"}],)"
        R"("bufferViews":[{"buffer":0,"byteOffset":0,"byteLength":36},)"
        R"({"buffer":0,"byteOffset":)" + std::to_string(baseOffset) + R"(,"byteLength":)" +
        std::to_string(basePng.size()) + R"(},{"buffer":0,"byteOffset":)" + std::to_string(normalOffset) +
        R"(,"byteLength":)" + std::to_string(normalPng.size()) + R"(}],"buffers":[{"byteLength":)" +
        std::to_string(bin.size()) + "}]}";
    json.resize(padded(json.size()), ' ');
    std::vector<uint8> glb;
    const auto put32 = [&glb](uint32 value)
    {
        for (int shift = 0; shift < 32; shift += 8)
            glb.push_back(uint8(value >> shift));
    };
    put32(0x46546C67); // "glTF"
    put32(2);
    put32(uint32(12 + 8 + json.size() + 8 + bin.size()));
    put32(uint32(json.size()));
    put32(0x4E4F534A); // "JSON"
    glb.insert(glb.end(), json.begin(), json.end());
    put32(uint32(bin.size()));
    put32(0x004E4942); // "BIN"
    glb.insert(glb.end(), bin.begin(), bin.end());
    return glb;
}

} // namespace

// Two model files with the same bytes, both in memory. A material's document names their base color image.
class EmbeddedTextureLoadedModels : public EmbeddedTextureSlots
{
  protected:
    void SetUp() override
    {
        EmbeddedTextureSlots::SetUp();
        if (IsSkipped() || HasFatalFailure())
            return;
        const std::vector<uint8> glb = HedgeGlb(Png(GreyImage(true)), Png(RippleNormals()));
        for (const char* name : {"First.glb", "Second.glb"})
        {
            const GUID guid = AddFile(name, glb);
            m_Models.push_back(std::dynamic_pointer_cast<ModelAsset>(
                EngineCore::GetInstance().GetAssetManager().LoadAssetAsync(guid).get()));
            ASSERT_NE(m_Models.back(), nullptr);
        }
        m_Document = MaterialDocument::CreateDefaultPBR("Leaves");
        m_Document.textures["albedoMap"] = std::string(kEmbeddedTexturePrefix) + "0";
        m_MaskDocument = m_Document;
        m_MaskDocument.alphaMode = MaterialAlphaMode::Mask;
    }

    Material* Spawn(const GUID& model, const MaterialDocument& document)
    {
        Material* mat = m_Services->Materials().RegisterMaterialFromDocument(GUID::Generate(), document);
        if (mat)
            Textures().ResolveEmbeddedTextures(mat, document, model, m_Models.front()->GetEmbeddedImages());
        return mat;
    }

    std::vector<SharedPtr<ModelAsset>> m_Models;
    MaterialDocument m_Document;
    MaterialDocument m_MaskDocument;
};

// A material whose document turns to Mask shows the image with its alpha coverage at once, as a Mask material of
// a model with the same image does.
TEST_F(EmbeddedTextureLoadedModels, ADocumentThatTurnsToMaskShowsTheImageOfAMaskMaterial)
{
    const Material* edited = Spawn(m_Models[0]->GetGUID(), m_Document);
    const Material* mask = Spawn(m_Models[1]->GetGUID(), m_MaskDocument);
    ASSERT_NE(edited, nullptr);
    ASSERT_NE(mask, nullptr);
    PumpUntilSettled(*edited);
    PumpUntilSettled(*mask);
    ASSERT_TRUE(mask->GetTexture(kAlbedo).IsValid());
    ASSERT_NE(edited->GetTexture(kAlbedo), mask->GetTexture(kAlbedo)) << "the two uses of the image have one texture";

    Textures().UpdateMaterialTextures(edited->GetGuid(), m_MaskDocument);
    PumpUntilSettled(*edited);
    EXPECT_EQ(edited->GetTexture(kAlbedo), mask->GetTexture(kAlbedo));
}

// Two models with the same image share its load. When the load throws, no slot waits for it, and the next bind of
// each material's document shows the image.
TEST_F(EmbeddedTextureLoadedModels, ADocumentLoadsTheImageAgainAfterALoadThatThrew)
{
    if (!Memory::Testing::kEngineAllocationsCounted)
        GTEST_SKIP() << Memory::Testing::kEngineAllocationsNotCounted;
    const Material* materials[] = {Spawn(m_Models[0]->GetGUID(), m_Document),
                                   Spawn(m_Models[1]->GetGUID(), m_Document)};
    ASSERT_NE(materials[0], nullptr);
    ASSERT_NE(materials[1], nullptr);
    EXPECT_THROW(EmbeddedLoadTestAccess::EndTheWaitingLoadWithoutMemory(Textures()), std::bad_alloc);
    EXPECT_EQ(Textures().PendingMaterialTextureBindCount(), 0u);

    for (const Material* mat : materials)
    {
        Textures().UpdateMaterialTextures(mat->GetGuid(), m_Document);
        PumpUntilSettled(*mat);
        EXPECT_TRUE(mat->GetTexture(kAlbedo).IsValid());
    }
}

// A document that names an image which its model does not have leaves the slot at its default, and one line names
// the material and the model. The second model is not in memory, and no model gave the last material images.
TEST_F(EmbeddedTextureLoadedModels, ADocumentThatNamesNoImageOfTheModelLogsOneLine)
{
    MaterialDocument document = m_Document;
    document.textures["albedoMap"] = std::string(kEmbeddedTexturePrefix) + "7";
    struct Case
    {
        const Material* Mat;
        const char* Reason;
        bool LoadHelps;
    };
    const Case cases[] = {
        {Spawn(m_Models[0]->GetGUID(), m_Document), "First.glb' has no such image", true},
        {Spawn(m_ModelGuid, m_Document), "Hedge.glb' has no such image", true},
        {m_Services->Materials().RegisterMaterialFromDocument(GUID::Generate(), m_Document), "no model gave it images",
         false},
    };
    for (const auto& [mat, reason, loadHelps] : cases)
    {
        SCOPED_TRACE(reason);
        ASSERT_NE(mat, nullptr);
        PumpUntilSettled(*mat);
        ASSERT_EQ(mat->GetTexture(kAlbedo).IsValid(), loadHelps);
        std::vector<std::string> warnings;
        {
            TestLog::ScopedLogCapture capture(&warnings, Logger::LogLevel::Warning);
            Textures().UpdateMaterialTextures(mat->GetGuid(), document);
        }
        EXPECT_FALSE(mat->GetTexture(kAlbedo).IsValid());
        EXPECT_EQ(TestLog::CountLinesContaining(warnings, "Material 'Leaves' names '__embedded:7'"), 1u)
            << Join(warnings, "\n");
        EXPECT_EQ(TestLog::CountLinesContaining(warnings, reason), 1u) << Join(warnings, "\n");
        EXPECT_EQ(TestLog::CountLinesContaining(warnings, "Load the model again"), loadHelps ? 1u : 0u);
    }
}

// An export names the model whose images it cannot cook, because the model does not load.
TEST_F(EmbeddedTextureCook, AnExportNamesAModelThatDoesNotLoad)
{
    const fs::path contentRoot = m_Workspace / "Export";
    fs::create_directories(contentRoot / "Assets");
    AssetManifest manifest;
    manifest.entries = {{m_ModelGuid, AssetType::Model, m_ModelPath, fs::path("Assets") / "Hedge.glb", "project"}};
    TexturePackageCookStats stats;
    std::vector<fs::path> replacedSources;
    std::string error;
    std::vector<std::string> lines;
    {
        TestLog::ScopedLogCapture capture(&lines, Logger::LogLevel::Warning);
        ASSERT_TRUE(StagePackagedTextureCooks(contentRoot, manifest,
                                              EngineCore::GetInstance().GetAssetManager().GetRegistry(), nullptr,
                                              nullptr, {}, stats, replacedSources, error)) << error;
    }
    EXPECT_EQ(std::count_if(lines.begin(), lines.end(), [](const std::string& line)
                            { return line.find("Hedge.glb' does not load") != std::string::npos; }), 1);
}

// A project with one model that embeds two images, exported, and then the packaged game that opens the export.
class EmbeddedTextureExport : public EmbeddedTextureCook
{
  protected:
    void SetUp() override
    {
        EmbeddedTextureCook::SetUp();
        m_ContentRoot = m_Workspace / "Export";
        m_UserData = m_Workspace / "UserData";
    }

    // Writes the model's file and stages its export: the file, its record in the mount's manifest, its payloads.
    void Export(TexturePackageCookStats& stats)
    {
        const std::vector<uint8> glb = HedgeGlb(Png(GreyImage(true)), Png(RippleNormals()));
        std::ofstream(m_ModelPath, std::ios::binary | std::ios::trunc)
            .write(reinterpret_cast<const char*>(glb.data()), std::streamsize(glb.size()));
        fs::create_directories(m_ContentRoot / "Assets");
        fs::copy_file(m_ModelPath, m_ContentRoot / "Assets" / "Hedge.glb");
        AssetDatabase::AssetRecord record;
        record.guid = m_ModelGuid;
        record.type = AssetType::Model;
        record.path = "Hedge.glb";
        std::string error;
        AssetDatabase::AssetStore_TextJsonl store(nullptr);
        ASSERT_TRUE(store.UpsertAsset(record, &error)) << error;
        ASSERT_TRUE(store.SaveToFile(m_ContentRoot / "Assets" / ".assetmanifest", &error)) << error;
        AssetManifest manifest;
        manifest.entries = {
            {m_ModelGuid, AssetType::Model, m_ModelPath, fs::path("Assets") / "Hedge.glb", "project"}};
        auto& registry = EngineCore::GetInstance().GetAssetManager().GetRegistry();
        std::vector<fs::path> replacedSources;
        ASSERT_TRUE(StagePackagedTextureCooks(m_ContentRoot, manifest, registry, nullptr, nullptr, {}, stats,
                                              replacedSources, error)) << error;
    }

    // The packaged game: its asset root is the staged content, a read-only package.
    void OpenThePackage()
    {
        auto& engine = EngineCore::GetInstance();
        m_Services->Shutdown();
        engine.Shutdown();
        ApplicationConfig game;
        game.WorkspaceDirectory = m_ContentRoot.string();
        game.AssetDirectory = (m_ContentRoot / "Assets").string();
        game.AssetDatabaseFile = (m_UserData / "AssetDatabase.assetdb").string();
        game.AssetDatabaseCacheDirectory = (m_UserData / ".Cache" / "AssetDatabase").string();
        game.EnableEditor = false;
        ASSERT_TRUE(engine.Initialize(game));
        ASSERT_FALSE(engine.GetAssetManager().GetRegistry().GetDerivedArtifactPolicy(m_ModelGuid).CooksOnMiss);
        StartRenderServices();
    }

    // The model's one material, loaded with its images; `lines` takes the log of the load.
    Material* LoadTheModelsMaterial(MaterialAlphaMode alphaMode, std::vector<std::string>& lines)
    {
        TestLog::ScopedLogCapture capture(&lines, Logger::LogLevel::Info);
        const auto model = std::dynamic_pointer_cast<ModelAsset>(
            EngineCore::GetInstance().GetAssetManager().LoadAssetAsync(m_ModelGuid).get());
        if (!model)
            return nullptr;
        const auto converted = ModelMaterialBridge::ConvertAll(m_ModelGuid, model->GetMaterials());
        EXPECT_EQ(converted.size(), 1u);
        MaterialDocument document = converted.at(0).document;
        document.alphaMode = alphaMode;
        Material* mat = m_Services->Materials().RegisterMaterialFromDocument(GUID::Generate(), document);
        if (!mat)
            return nullptr;
        Textures().ResolveEmbeddedTextures(mat, document, m_ModelGuid, model->GetEmbeddedImages());
        PumpUntilSettled(*mat);
        return mat;
    }

    fs::path m_ContentRoot;
    fs::path m_UserData;
};

// An export ships the cooked form of a model's embedded images and records their uses on the model. The
// packaged game that opens the exported model binds those payloads and cooks nothing.
TEST_F(EmbeddedTextureExport, AnExportShipsTheCookedImagesAndThePackagedGameAdoptsThem)
{
    TexturePackageCookStats stats;
    ASSERT_NO_FATAL_FAILURE(Export(stats));
    EXPECT_EQ(stats.Textures, 3u);

    // The staged record holds the images' uses; they name the payloads in the mount's Tex/.
    AssetDatabase::AssetStore_TextJsonl staged(nullptr);
    AssetDatabase::AssetRecord record;
    std::string error;
    ASSERT_TRUE(staged.LoadFromFile(m_ContentRoot / "Assets" / ".assetmanifest", &error)) << error;
    ASSERT_TRUE(staged.TryGetAsset(m_ModelGuid, record));
    const auto recordedUses = record.kv.find(kModelEmbeddedTextureUsesMetaKey);
    ASSERT_NE(recordedUses, record.kv.end());
    EXPECT_EQ(recordedUses->second, "color;coverage=0.5,mask;linear\nnormal;linear");

    ASSERT_NO_FATAL_FAILURE(OpenThePackage());
    // The game changed the material: the record names the payload, not the slots that bind the image.
    std::vector<std::string> lines;
    const Material* mat = LoadTheModelsMaterial(MaterialAlphaMode::Opaque, lines);
    ASSERT_NE(mat, nullptr);
    EXPECT_EQ(BoundFormat(*mat, kAlbedo), Rendering::TextureFormat::BC7_SRGB);
    EXPECT_EQ(BoundFormat(*mat, kOcclusion), Rendering::TextureFormat::BC4_UNORM);
    EXPECT_EQ(BoundFormat(*mat, kNormal), Rendering::TextureFormat::BC5_UNORM);
    EXPECT_NE(mat->GetNormalVarianceIndex(), Textures().DefaultBlackBindlessIndex());
    EXPECT_EQ(CountCookStarts(lines), 0u) << "the packaged game cooked an image";
    EXPECT_EQ(TestLog::CountLinesContaining(lines, "rebuild the package"), 0u);
    EXPECT_FALSE(fs::exists(m_UserData / ".Cache" / "Tex")) << "the packaged game wrote a texture cache";
}

// An export by a build with no BC encoder ships the uncompressed form. A device that samples BC formats adopts it.
TEST_F(EmbeddedTextureExport, APackagedGameAdoptsTheUncompressedPayloads)
{
    TexturePackageCookStats stats;
    ASSERT_NO_FATAL_FAILURE(Export(stats));
    // The uncompressed artifacts of a project on a device without BC formats have the names of those payloads. The
    // export left its BC artifacts in the project's cache.
    fs::remove_all(m_CookDirectory);
    TextureAsset::SetGpuTranscodeTarget(TextureGpuTranscodeTarget::RGBA32);
    std::vector<std::string> lines;
    ASSERT_NE(LoadTheModelsMaterial(MaterialAlphaMode::Mask, lines), nullptr);
    ASSERT_EQ(CountCookStarts(lines), 3u) << Join(lines, "\n");
    const fs::path payloads = m_ContentRoot / AssetDatabase::kTextureCacheDirectoryName;
    ASSERT_GT(fs::remove_all(payloads), 1u) << "no payload in " << PathToUtf8(payloads);
    fs::copy(m_CookDirectory, payloads);

    ASSERT_NO_FATAL_FAILURE(OpenThePackage());
    ASSERT_EQ(TextureAsset::GetGpuTranscodeTarget(), TextureGpuTranscodeTarget::BC7);
    const Material* mat = LoadTheModelsMaterial(MaterialAlphaMode::Mask, lines);
    ASSERT_NE(mat, nullptr);
    EXPECT_EQ(BoundFormat(*mat, kAlbedo), Rendering::TextureFormat::RGBA8_SRGB);
    EXPECT_EQ(TestLog::CountLinesContaining(lines, "rebuild the package"), 0u) << Join(lines, "\n");
}

#include "SolidTga.h"
#include "TestTempDir.h"

#include "AssetDatabase/AssetStore_TextJsonl.h"
#include "Assets/AssetManager.h"
#include "FileSystem/Content/ContentArchiveWriter.h"
#include "FileSystem/Content/ContentSources.h"
#include "FileSystem/FileReadQueue.h"
#include "JobSystem/WorkStealingThreadPool.h"
#include "Logger/CallbackSink.h"
#include "Logger/Logger.h"
#include "Types/PathUtils.h"
#include "UI/BackgroundImageCache.h"
#include "UI/UIElement.h"
#include "UI/UIManager.h"
#include "UI/UiDispatcher.h"

#include <gtest/gtest.h>

#include <atomic>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>

using namespace GameEngine;

namespace
{

// A folder name with a Greek and a Hebrew letter as UTF-8: no single-byte code page holds both.
constexpr const char* kTwoScriptFolderUtf8 = "\xCE\xA9\xD7\x90";
// 0xFF is never a byte of UTF-8.
constexpr const char* kNotUtf8Text = "images/\xFF.tga";
constexpr const char* kImageName = "ge-image-4c7e.tga";
constexpr const char* kNotFoundWarning = "UI: background-image path";

// One project root with one image in an ASCII folder and one in a folder of two scripts, both registered.
struct ImageProject
{
    TestUtils::ScopedTempDir Root{TestUtils::MakeUniqueTempDirectory("UIBackgroundImageUtf8Path")};
    JobSystem::WorkStealingThreadPool Pool{2};
    FileSystem::FileReadQueue ReadQueue{Pool};
    AssetManager Assets;
    std::string AsciiText = std::string("images/") + kImageName;
    std::string TwoScriptText = std::string(kTwoScriptFolderUtf8) + "/" + kImageName;

    bool Build()
    {
        if (!Assets.Initialize(Root.Path(), &ReadQueue))
            return false;
        for (const std::string& text : {AsciiText, TwoScriptText})
        {
            const std::filesystem::path image = Root.Path() / PathFromUtf8(text);
            std::filesystem::create_directories(image.parent_path());
            UITesting::WriteSolidTga(image, 4, 4, 255, 255, 255);
            if (!Assets.GetRegistry().RegisterAsset(image))
                return false;
        }
        return true;
    }

    GUID GuidOf(const std::string& text) { return Assets.GetRegistry().GetAssetGUID(Root.Path() / PathFromUtf8(text)); }
};

// Counts the warnings of the style preload that a background-image path was not found.
struct NotFoundWarnings
{
    Logger::CallbackSink* Sink = nullptr;
    std::uint64_t CallbackId = 0;
    std::shared_ptr<std::atomic<int>> Count = std::make_shared<std::atomic<int>>(0);

    NotFoundWarnings()
    {
        Logger::Log::Initialize({});
        auto sink = std::make_unique<Logger::CallbackSink>();
        Sink = sink.get();
        CallbackId = Sink->RegisterCallback(
            [count = Count](const Logger::LogMessage& message)
            {
                if (message.Message.find(kNotFoundWarning) != std::string::npos)
                    count->fetch_add(1);
            });
        Logger::Log::AddSink(std::move(sink));
    }
    ~NotFoundWarnings() { Sink->UnregisterCallback(CallbackId); }

    int Read() const
    {
        Logger::Log::Flush();
        return Count->load();
    }
};

} // namespace

// The cache reads a path as UTF-8: an image in a folder of two scripts resolves like one in an ASCII folder.
TEST(UIBackgroundImageUtf8Path, APathWithLettersOfTwoScriptsResolvesToItsImage)
{
    ImageProject project;
    ASSERT_TRUE(project.Build());
    UI::BackgroundImageCache cache(/*device=*/nullptr, &project.Assets, std::make_shared<UI::UiDispatcher>(), {});

    const GUID ascii = project.GuidOf(project.AsciiText);
    const GUID twoScripts = project.GuidOf(project.TwoScriptText);
    ASSERT_FALSE(ascii.IsNull());
    ASSERT_FALSE(twoScripts.IsNull());
    EXPECT_EQ(cache.ResolvePath(project.AsciiText), ascii);
    EXPECT_EQ(cache.ResolvePath(project.TwoScriptText), twoScripts);
}

// Text that is not UTF-8 names no image, and the cache does not throw for it.
TEST(UIBackgroundImageUtf8Path, TextThatIsNotUtf8ResolvesToNothing)
{
    ImageProject project;
    ASSERT_TRUE(project.Build());
    UI::BackgroundImageCache cache(/*device=*/nullptr, &project.Assets, std::make_shared<UI::UiDispatcher>(), {});

    GUID resolved = GUID::Null();
    EXPECT_NO_THROW(resolved = cache.ResolvePath(kNotUtf8Text));
    EXPECT_TRUE(resolved.IsNull());
}

// The style preload reads a url() as UTF-8 too: it finds the image in a folder of two scripts and warns about nothing.
TEST(UIBackgroundImageUtf8Path, TheStylePreloadFindsAUrlWithLettersOfTwoScripts)
{
    ImageProject project;
    ASSERT_TRUE(project.Build());
    NotFoundWarnings warnings;
    const std::filesystem::path css = project.Root.Path() / "ge-style-4c7e.css";
    {
        std::ofstream file(css, std::ios::binary);
        file << "#icon { background-image: url(\"" << project.AsciiText << "\"); }\n"
             << "#other { background-image: url(\"" << project.TwoScriptText << "\"); }\n";
    }
    UIManager ui(nullptr, &project.Assets);

    ASSERT_TRUE(ui.AttachStyleFromFile(css.string()));
    EXPECT_EQ(warnings.Read(), 0);
}

// A layout on disk that the registry does not hold yet is registered on demand when it is asked for by its path.
TEST(UIRegisterOnDemand, ALayoutOnDiskThatTheRegistryLacksIsInstantiated)
{
    TestUtils::ScopedTempDir root{TestUtils::MakeUniqueTempDirectory("UILayoutOnDemand")};
    AssetManager assets;
    ASSERT_TRUE(assets.Initialize(root.Path()));
    assets.WaitForStartupScan();
    std::ofstream(root.Path() / "ge-panel-on-demand.uxml", std::ios::binary)
        << "<uielement class='panel'><uielement id='row'/></uielement>";
    UIManager ui(nullptr, &assets);
    ui.SetRoot(std::make_unique<UIElement>());
    EXPECT_TRUE(ui.InstantiateLayoutChildrenFromAssetPath(ui.GetRootElement(), "ge-panel-on-demand.uxml"));
}

// A style sheet loaded as an asset registers a url() image that is on disk and not in the registry yet.
TEST(UIRegisterOnDemand, AStyleSheetLoadedAsAnAssetRegistersItsUrlImage)
{
    ImageProject project;
    ASSERT_TRUE(project.Build());
    project.Assets.WaitForStartupScan();
    const std::filesystem::path image = project.Root.Path() / "images/ge-late-4c7e.tga";
    UITesting::WriteSolidTga(image, 4, 4, 255, 255, 255);
    const std::filesystem::path css = project.Root.Path() / "ge-style-late.css";
    std::ofstream(css, std::ios::binary) << "#icon { background-image: url(\"images/ge-late-4c7e.tga\"); }\n";
    AssetRegistry& registry = project.Assets.GetRegistry();
    ASSERT_TRUE(registry.RegisterAsset(css));
    ASSERT_TRUE(registry.GetAssetGUID(image).IsNull());
    NotFoundWarnings warnings;

    ASSERT_TRUE(project.Assets.LoadAssetAsync(registry.GetAssetGUID(css), AssetLoadPriority::Normal).get());
    EXPECT_EQ(warnings.Read(), 0);
    EXPECT_FALSE(registry.GetAssetGUID(image).IsNull());
}

// A packed game's registry is its shipped manifest: a url() image that the manifest lists resolves to the manifest's
// id, and an image that only the packed file holds gets no id (a packed game registers nothing) and one warning.
TEST(UIRegisterOnDemand, APackedGamesUrlImageHasTheManifestsIdAndAnUnlistedOneHasNone)
{
    TestUtils::ScopedTempDir root{TestUtils::MakeUniqueTempDirectory("UIPackedUrlImage")};
    const std::filesystem::path assetsRoot = root.Path() / "Assets";
    std::filesystem::create_directories(assetsRoot);
    const GUID listed = GUID::Generate();
    {
        AssetDatabase::AssetStore_TextJsonl manifest(nullptr);
        AssetDatabase::AssetRecord record;
        record.guid = listed;
        record.path = "images/listed.tga";
        record.type = AssetType::Texture;
        ASSERT_TRUE(manifest.UpsertAsset(record, nullptr));
        std::string error;
        ASSERT_TRUE(manifest.SaveToFile(assetsRoot / ".assetmanifest", &error)) << error;
    }
    const std::filesystem::path scratchImage = root.Path() / kImageName;
    UITesting::WriteSolidTga(scratchImage, 4, 4, 255, 255, 255);
    std::vector<std::uint8_t> bytes;
    {
        std::ifstream file(scratchImage, std::ios::binary);
        bytes.assign(std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>());
    }
    ASSERT_TRUE(std::filesystem::remove(scratchImage));
    FileSystem::ContentArchiveWriter writer;
    writer.Add("Assets/images/listed.tga", {bytes});
    writer.Add("Assets/images/unlisted.tga", {bytes});
    std::string error;
    ASSERT_TRUE(writer.Write(root.Path() / "Content.gepak", error)) << error;
    FileSystem::ContentSources sources;
    ASSERT_TRUE(sources.AddArchive(root.Path() / "Content.gepak", root.Path(), error)) << error;
    FileSystem::MountContent(std::move(sources));
    struct Unmount
    {
        ~Unmount() { FileSystem::MountContent({}); }
    } unmount;

    AssetManager assets;
    ASSERT_TRUE(assets.Initialize(assetsRoot));
    const std::filesystem::path unlisted = assetsRoot / "images/unlisted.tga";
    ASSERT_TRUE(FileSystem::ContentOrDiskHasFile(unlisted));
    NotFoundWarnings warnings;
    const std::filesystem::path css = assetsRoot / "ge-style-packed.css";
    std::ofstream(css, std::ios::binary) << "#icon { background-image: url(\"images/listed.tga\"); }\n"
                                         << "#other { background-image: url(\"images/unlisted.tga\"); }\n";
    UIManager ui(nullptr, &assets);
    ASSERT_TRUE(ui.AttachStyleFromFile(css.string()));
    EXPECT_EQ(warnings.Read(), 1);
    EXPECT_EQ(assets.GetRegistry().GetAssetGUID(assetsRoot / "images/listed.tga"), listed);
    EXPECT_TRUE(assets.GetRegistry().GetAssetGUID(unlisted).IsNull());
    assets.Shutdown();
}

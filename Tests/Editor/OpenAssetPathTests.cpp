#include <gtest/gtest.h>

#include "DebugServer/DebugServerReply.h"
#include "DebugServer/OpenAssetPath.h"

#include "Assets/AssetManager.h"
#include "Core/Engine.h"
#include "Editor/Registries/AssetOpenerRegistry.h"
#include "Editor/Registries/EditorPanelRegistry.h"
#include "Panels/Scribe/ScribeDocument.h"
#include "Panels/Scribe/ScribePanel.h"
#include "Types/PathUtils.h"
#include "UI/UIElement.h"
#include "UndoRedo/UndoRedoService.h"

#include "ScopedTestModule.h"
#include "TestTempDir.h"

#include <nlohmann/json.hpp>

#include <cctype>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

namespace
{
using namespace GameEngine;
using GameEngine::EditorTesting::ScopedTestModule;
namespace fs = std::filesystem;

constexpr const char* kMinimalScribeProgram = R"({ "root": { "id": 1, "name": "Guard" } })";

// The asset-addressed debug commands take project-relative paths from scripts
// and IPC clients. The engine parks the process CWD at the project root, so a
// CWD-relative probe finds "Assets/<file>" and returns it verbatim; the
// registry then prefixes the asset root a second time. These tests pin the
// resolution to the asset mounts by parking the CWD on a decoy tree that a
// CWD-relative probe WOULD find.

class ScopedCurrentPath
{
  public:
    explicit ScopedCurrentPath(const fs::path& newCurrentPath)
    {
        std::error_code ec;
        m_PreviousPath = fs::current_path(ec);
        if (ec)
            return;
        fs::current_path(newCurrentPath, ec);
        m_Active = !ec;
    }

    ~ScopedCurrentPath()
    {
        if (!m_Active)
            return;
        std::error_code ec;
        fs::current_path(m_PreviousPath, ec);
    }

    bool IsActive() const { return m_Active; }

  private:
    fs::path m_PreviousPath;
    bool m_Active{false};
};

class ScopedPanelOpener
{
  public:
    explicit ScopedPanelOpener(std::vector<std::string>& openedPanels)
    {
        Editor::EditorPanelRegistry::Get().SetPanelOpener(
            [&openedPanels](const std::string& id) { openedPanels.push_back(id); });
    }

    ~ScopedPanelOpener()
    {
        Editor::EditorPanelRegistry::Get().SetPanelOpener({});
    }

    ScopedPanelOpener(const ScopedPanelOpener&) = delete;
    ScopedPanelOpener& operator=(const ScopedPanelOpener&) = delete;
    ScopedPanelOpener(ScopedPanelOpener&&) = delete;
    ScopedPanelOpener& operator=(ScopedPanelOpener&&) = delete;
};

std::uint64_t NextTestModuleGeneration()
{
    static std::uint64_t nextGeneration = 0;
    return ++nextGeneration;
}

class OpenAssetPathTests : public ::testing::Test
{
  protected:
    static void SetUpTestSuite()
    {
        EngineCore& engine = EngineCore::GetInstance();
        if (!engine.IsInitialized())
        {
            ApplicationConfig config{};
            config.AssetDirectory = ".";
            config.WorkspaceDirectory = ".";
            config.EnableEditor = true;
            ASSERT_TRUE(engine.Initialize(config));
        }
    }

    void SetUp() override
    {
        m_AssetRoot = EngineCore::GetInstance().GetAssetManager().GetAssetRoot();
        ASSERT_FALSE(m_AssetRoot.empty());
        ASSERT_TRUE(m_AssetRoot.is_absolute());

        // Every test process of this build shares the asset root: a subfolder of this process
        // keeps a concurrent run of these tests from deleting the files this one resolves.
        m_Subdir = "OpenAssetPathTests_" + std::to_string(TestUtils::GetProcessIdForTests());
        m_AssetDir = m_AssetRoot / m_Subdir;
        m_AwayDir = TestUtils::MakeUniqueTempDirectory("GameEngine_OpenAssetPathTests_away");
        std::error_code ec;
        fs::remove_all(m_AssetDir, ec);
        fs::create_directories(m_AssetDir, ec);
        fs::create_directories(m_AwayDir / m_Subdir, ec);

        // The real asset under the asset root, and a decoy at the same relative
        // spelling under the parked CWD.
        Touch(m_AssetDir / kFile);
        Touch(m_AwayDir / m_Subdir / kFile);
    }

    void TearDown() override
    {
        std::error_code ec;
        fs::remove_all(m_AssetDir, ec);
        fs::remove_all(m_AwayDir, ec);
    }

    static void Touch(const fs::path& absPath, std::string_view contents = "{}")
    {
        std::ofstream out(absPath, std::ios::binary);
        out << contents;
        ASSERT_TRUE(fs::exists(absPath));
    }

    static std::string Canon(const fs::path& p)
    {
        std::error_code ec;
        fs::path c = fs::weakly_canonical(p, ec);
        if (ec || c.empty())
            c = p.lexically_normal();
        std::string s = c.generic_string();
#if defined(_WIN32)
        for (auto& ch : s)
            ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
#endif
        return s;
    }

    static const AssetManager& Assets() { return EngineCore::GetInstance().GetAssetManager(); }

    static constexpr const char* kFile = "asset.gltf";

    fs::path m_Subdir; // relative spelling of the asset folder under the asset root and the CWD
    fs::path m_AssetRoot;
    fs::path m_AssetDir;
    fs::path m_AwayDir; // CWD parked here: holds a decoy the mounts must beat
};

TEST_F(OpenAssetPathTests, RelativePathResolvesUnderAssetRootNotCwd)
{
    ScopedCurrentPath cwdGuard(m_AwayDir);
    ASSERT_TRUE(cwdGuard.IsActive());

    const fs::path resolved = Editor::ResolveOpenAssetPath(Assets(), m_Subdir / kFile);

    EXPECT_TRUE(resolved.is_absolute());
    EXPECT_EQ(Canon(resolved), Canon(m_AssetDir / kFile));
}

TEST_F(OpenAssetPathTests, AssetsPrefixedRelativePathIsNotDoubled)
{
    ScopedCurrentPath cwdGuard(m_AwayDir);
    ASSERT_TRUE(cwdGuard.IsActive());

    const fs::path resolved = Editor::ResolveOpenAssetPath(Assets(), fs::path("Assets") / m_Subdir / kFile);

    EXPECT_TRUE(resolved.is_absolute());
    EXPECT_EQ(Canon(resolved), Canon(m_AssetDir / kFile));
}

TEST_F(OpenAssetPathTests, AbsolutePathPassesThroughUnchanged)
{
    ScopedCurrentPath cwdGuard(m_AwayDir);
    ASSERT_TRUE(cwdGuard.IsActive());

    const fs::path absPath = m_AwayDir / m_Subdir / kFile;
    const fs::path resolved = Editor::ResolveOpenAssetPath(Assets(), absPath);

    EXPECT_EQ(Canon(resolved), Canon(absPath));
}

TEST_F(OpenAssetPathTests, EmptyPathStaysEmpty)
{
    EXPECT_TRUE(Editor::ResolveOpenAssetPath(Assets(), fs::path{}).empty());
}

TEST_F(OpenAssetPathTests, OpenAssetOpensScribeFileInScribePanel)
{
    const fs::path scribeFile = m_AssetDir / "Guard.scribe";
    Touch(scribeFile, kMinimalScribeProgram);

    Editor::UndoRedoService undo;
    const ScopedTestModule moduleGuard("open_asset_path_scribe_test", NextTestModuleGeneration());
    Editor::ScribePanel::Register(&undo);

    std::vector<std::string> openedPanels;
    ScopedPanelOpener panelOpener(openedPanels);

    bool animationCalled = false;
    bool graphCalled = false;
    Editor::OpenAssetHandlers handlers;
    handlers.OpenAnimation = [&animationCalled](const fs::path&, std::string_view)
    {
        animationCalled = true;
        return nlohmann::json{{"ok", true}};
    };
    handlers.OpenGraph = [&graphCalled](const fs::path&, std::string_view)
    {
        graphCalled = true;
        return nlohmann::json{{"ok", true}};
    };

    const nlohmann::json reply = Editor::DispatchOpenAssetRequest(
        nlohmann::json{{"path", (m_Subdir / "Guard.scribe").generic_string()}},
        Assets(),
        Editor::AssetOpenerRegistry::Get(),
        handlers);

    ASSERT_FALSE(Editor::IsRefusal(reply)) << Editor::RefusalReason(reply);
    EXPECT_TRUE(reply.value("ok", false));
    EXPECT_EQ(reply.value("panel", std::string{}), Editor::kScribePanelId);
    EXPECT_EQ(Canon(PathFromUtf8(reply.value("path", std::string{}))), Canon(scribeFile));
    EXPECT_EQ(openedPanels, std::vector<std::string>{Editor::kScribePanelId});
    EXPECT_FALSE(animationCalled);
    EXPECT_FALSE(graphCalled);

    Editor::EditorPanelDescriptor descriptor;
    ASSERT_TRUE(Editor::EditorPanelRegistry::Get().TryGetPanel(Editor::kScribePanelId, descriptor));
    std::unique_ptr<UIElement> panel = descriptor.Factory();
    auto* scribe = dynamic_cast<Editor::ScribePanel*>(panel.get());
    ASSERT_NE(scribe, nullptr);
    ASSERT_NE(scribe->GetDocument(), nullptr);
    EXPECT_EQ(Canon(scribe->GetDocument()->GetPath()), Canon(scribeFile));
}

TEST_F(OpenAssetPathTests, OpenAssetMatchesScribeExtensionCaseInsensitively)
{
    const fs::path scribeFile = m_AssetDir / "Guard.SCRIBE";
    Touch(scribeFile, kMinimalScribeProgram);

    Editor::UndoRedoService undo;
    const ScopedTestModule moduleGuard("open_asset_path_scribe_test", NextTestModuleGeneration());
    Editor::ScribePanel::Register(&undo);

    std::vector<std::string> openedPanels;
    ScopedPanelOpener panelOpener(openedPanels);

    const nlohmann::json reply = Editor::DispatchOpenAssetRequest(
        nlohmann::json{{"path", (m_Subdir / "Guard.SCRIBE").generic_string()}},
        Assets(),
        Editor::AssetOpenerRegistry::Get(),
        Editor::OpenAssetHandlers{});

    ASSERT_FALSE(Editor::IsRefusal(reply)) << Editor::RefusalReason(reply);
    EXPECT_TRUE(reply.value("ok", false));
    EXPECT_EQ(reply.value("panel", std::string{}), Editor::kScribePanelId);
    EXPECT_EQ(Canon(PathFromUtf8(reply.value("path", std::string{}))), Canon(scribeFile));
    EXPECT_EQ(openedPanels, std::vector<std::string>{Editor::kScribePanelId});

    Editor::EditorPanelDescriptor descriptor;
    ASSERT_TRUE(Editor::EditorPanelRegistry::Get().TryGetPanel(Editor::kScribePanelId, descriptor));
    std::unique_ptr<UIElement> panel = descriptor.Factory();
    auto* scribe = dynamic_cast<Editor::ScribePanel*>(panel.get());
    ASSERT_NE(scribe, nullptr);
    ASSERT_NE(scribe->GetDocument(), nullptr);
    EXPECT_EQ(Canon(scribe->GetDocument()->GetPath()), Canon(scribeFile));
}

TEST_F(OpenAssetPathTests, OpenAssetRefusesScribeWhenNoOpenerIsRegistered)
{
    const fs::path scribeFile = m_AssetDir / "Guard.scribe";
    Touch(scribeFile, kMinimalScribeProgram);

    const Editor::AssetOpenerRegistry emptyOpeners;
    const nlohmann::json reply = Editor::DispatchOpenAssetRequest(
        nlohmann::json{{"path", (m_Subdir / "Guard.scribe").generic_string()}},
        Assets(),
        emptyOpeners,
        Editor::OpenAssetHandlers{});

    ASSERT_TRUE(Editor::IsRefusal(reply));
    EXPECT_EQ(Editor::RefusalReason(reply), "No opener is registered for .scribe files");
}

TEST_F(OpenAssetPathTests, OpenAssetRefusesMissingOrDirectoryScribePath)
{
    Editor::UndoRedoService undo;
    const ScopedTestModule moduleGuard("open_asset_path_scribe_test", NextTestModuleGeneration());
    Editor::ScribePanel::Register(&undo);

    std::vector<std::string> openedPanels;
    ScopedPanelOpener panelOpener(openedPanels);

    const fs::path missingFile = m_AssetDir / "Missing.scribe";
    ASSERT_FALSE(fs::exists(missingFile));
    const nlohmann::json missingReply = Editor::DispatchOpenAssetRequest(
        nlohmann::json{{"path", (m_Subdir / "Missing.scribe").generic_string()}},
        Assets(),
        Editor::AssetOpenerRegistry::Get(),
        Editor::OpenAssetHandlers{});
    EXPECT_TRUE(Editor::IsRefusal(missingReply)) << missingReply.dump();
    EXPECT_FALSE(missingReply.value("ok", false));
    EXPECT_EQ(Editor::RefusalReason(missingReply), "Asset file not found: " + PathToNativeUtf8(missingFile.lexically_normal()));
    EXPECT_TRUE(openedPanels.empty());

    const fs::path scribeDir = m_AssetDir / "Folder.scribe";
    std::error_code ec;
    ASSERT_TRUE(fs::create_directories(scribeDir, ec));
    ASSERT_FALSE(ec);
    ASSERT_TRUE(fs::is_directory(scribeDir));
    const nlohmann::json dirReply = Editor::DispatchOpenAssetRequest(
        nlohmann::json{{"path", (m_Subdir / "Folder.scribe").generic_string()}},
        Assets(),
        Editor::AssetOpenerRegistry::Get(),
        Editor::OpenAssetHandlers{});
    EXPECT_TRUE(Editor::IsRefusal(dirReply)) << dirReply.dump();
    EXPECT_FALSE(dirReply.value("ok", false));
    EXPECT_EQ(Editor::RefusalReason(dirReply), "Asset file not found: " + PathToNativeUtf8(scribeDir.lexically_normal()));
    EXPECT_TRUE(openedPanels.empty());
}

TEST_F(OpenAssetPathTests, OpenAssetRefusesUnsupportedExtension)
{
    const fs::path unsupported = m_AssetDir / "data.xyz";
    Touch(unsupported);

    bool openerCalled = false;
    Editor::AssetOpenerRegistry openers;
    openers.Register({"sentinelXyz",
                      [](std::string_view ext) { return ext == ".xyz"; },
                      [&openerCalled](const fs::path&)
                      {
                          openerCalled = true;
                          return true;
                      }});

    bool animationCalled = false;
    bool graphCalled = false;
    Editor::OpenAssetHandlers handlers;
    handlers.OpenAnimation = [&animationCalled](const fs::path&, std::string_view)
    {
        animationCalled = true;
        return nlohmann::json{{"ok", true}};
    };
    handlers.OpenGraph = [&graphCalled](const fs::path&, std::string_view)
    {
        graphCalled = true;
        return nlohmann::json{{"ok", true}};
    };

    const nlohmann::json reply = Editor::DispatchOpenAssetRequest(
        nlohmann::json{{"path", (m_Subdir / "data.xyz").generic_string()}},
        Assets(),
        openers,
        handlers);

    ASSERT_TRUE(Editor::IsRefusal(reply));
    EXPECT_EQ(Editor::RefusalReason(reply), "Unsupported asset type: .xyz");
    EXPECT_FALSE(openerCalled);
    EXPECT_FALSE(animationCalled);
    EXPECT_FALSE(graphCalled);
}

TEST_F(OpenAssetPathTests, OpenAssetRoutesAnimationAndGraphExtensionsUnchanged)
{
    Touch(m_AssetDir / "clip.anim");
    Touch(m_AssetDir / "seq.timeline");
    Touch(m_AssetDir / "set.clipset");
    Touch(m_AssetDir / "logic.graph");
    Touch(m_AssetDir / "shader.glsl");

    std::vector<std::string> animationExts;
    std::vector<std::string> graphExts;
    Editor::OpenAssetHandlers handlers;
    handlers.OpenAnimation = [&animationExts](const fs::path& path, std::string_view ext)
    {
        animationExts.emplace_back(ext);
        return nlohmann::json{{"ok", true}, {"route", "animation"}, {"path", PathToNativeUtf8(path)}};
    };
    handlers.OpenGraph = [&graphExts](const fs::path& path, std::string_view ext)
    {
        graphExts.emplace_back(ext);
        return nlohmann::json{{"ok", true}, {"route", "graph"}, {"path", PathToNativeUtf8(path)}};
    };

    const Editor::AssetOpenerRegistry emptyOpeners;
    for (const char* name : {"clip.anim", "seq.timeline", "set.clipset", kFile})
    {
        const nlohmann::json reply = Editor::DispatchOpenAssetRequest(
            nlohmann::json{{"path", (m_Subdir / name).generic_string()}}, Assets(), emptyOpeners, handlers);
        ASSERT_FALSE(Editor::IsRefusal(reply)) << name << ": " << Editor::RefusalReason(reply);
        EXPECT_EQ(reply.value("route", std::string{}), "animation");
    }
    EXPECT_EQ(animationExts, (std::vector<std::string>{".anim", ".timeline", ".clipset", ".gltf"}));

    for (const char* name : {"logic.graph", "shader.glsl"})
    {
        const nlohmann::json reply = Editor::DispatchOpenAssetRequest(
            nlohmann::json{{"path", (m_Subdir / name).generic_string()}}, Assets(), emptyOpeners, handlers);
        ASSERT_FALSE(Editor::IsRefusal(reply)) << name << ": " << Editor::RefusalReason(reply);
        EXPECT_EQ(reply.value("route", std::string{}), "graph");
    }
    EXPECT_EQ(graphExts, (std::vector<std::string>{".graph", ".glsl"}));
}

TEST_F(OpenAssetPathTests, OpenAssetRefusesEmptyOrUnresolvablePath)
{
    const Editor::AssetOpenerRegistry emptyOpeners;
    const Editor::OpenAssetHandlers handlers;

    const nlohmann::json nonObjectReply =
        Editor::DispatchOpenAssetRequest(nlohmann::json(nullptr), Assets(), emptyOpeners, handlers);
    ASSERT_TRUE(Editor::IsRefusal(nonObjectReply));
    EXPECT_EQ(Editor::RefusalReason(nonObjectReply), "Provide path");

    const nlohmann::json nonStringReply =
        Editor::DispatchOpenAssetRequest(nlohmann::json{{"path", 42}}, Assets(), emptyOpeners, handlers);
    ASSERT_TRUE(Editor::IsRefusal(nonStringReply));
    EXPECT_EQ(Editor::RefusalReason(nonStringReply), "Provide path");

    const nlohmann::json missingReply =
        Editor::DispatchOpenAssetRequest(nlohmann::json::object(), Assets(), emptyOpeners, handlers);
    ASSERT_TRUE(Editor::IsRefusal(missingReply));
    EXPECT_EQ(Editor::RefusalReason(missingReply), "Provide path");

    const nlohmann::json emptyReply =
        Editor::DispatchOpenAssetRequest(nlohmann::json{{"path", ""}}, Assets(), emptyOpeners, handlers);
    ASSERT_TRUE(Editor::IsRefusal(emptyReply));
    EXPECT_EQ(Editor::RefusalReason(emptyReply), "Provide path");

    const nlohmann::json badMountReply = Editor::DispatchOpenAssetRequest(
        nlohmann::json{{"path", "unknownMount:Guard.scribe"}}, Assets(), emptyOpeners, handlers);
    ASSERT_TRUE(Editor::IsRefusal(badMountReply));
    EXPECT_EQ(Editor::RefusalReason(badMountReply), "Cannot resolve asset path: unknownMount:Guard.scribe");
}

} // namespace

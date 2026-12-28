// The project that the exports of ShipRulesExportTests ship: one Always folder, one Never folder and one scene.
#pragma once

#include "Assets/AssetManager.h"
#include "Assets/RuntimeHumanoidProfile.h"
#include "Core/Engine.h"
#include "Engine/Build/BuildPipeline.h"
#include "SharedShaderCache.h"
#include "TestTempDir.h"

#include <gtest/gtest.h>

#include <array>
#include <filesystem>
#include <fstream>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace GameEngine::TestUtils
{
/// Writes `bytes` to `path` and makes its folders.
inline void WriteFile(const std::filesystem::path& path, std::string_view bytes)
{
    std::filesystem::create_directories(path.parent_path());
    std::ofstream out(path, std::ios::binary);
    out.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
}

/// A project on disk, the engine that is open on it, and the folder that its export goes to. A process has one engine,
/// so close a project before another one starts.
class ShipRulesProject
{
public:
    /// Writes the project's files. Its exports are for the target `platform`.
    explicit ShipRulesProject(std::string platform) : Platform(std::move(platform))
    {
        WriteFile(Assets / "Scenes/Main.scene", "[scene name=\"Main\" version=1]\n");
        WriteFile(Assets / "Data/units.json", "{}");
        WriteFile(Assets / "Loose/notes.json", "{}");
        WriteFile(Assets / "Old/units.json", "{}");
        // Opaque mandatory dependencies; no test here renders text or retargets a rig.
        WriteFile(Assets / "Fonts/Roboto-Regular.ttf", "TTFDATA");
        WriteFile(Assets / kRuntimeHumanoidProfilePath, "{}");
        // The public prebuilt-runtime route stages this header without launching it.
        std::array<char, 20> elf{};
        elf[0] = 0x7f; elf[1] = 'E'; elf[2] = 'L'; elf[3] = 'F';
        elf[4] = 2; elf[5] = 1; elf[18] = 62;
        WriteFile(Runtime / "Player", {elf.data(), elf.size()});
    }

    /// Writes FolderRules and DatabaseRows as the records of the project's asset database, then starts the engine.
    void Start()
    {
        std::string database = "{\"format\":\"assetdb\",\"version\":2}\n";
        for (const auto& [folder, ship] : FolderRules)
            database += "{\"folder_rule\":\"" + folder + "\",\"ship\":\"" + ship + "\"}\n";
        WriteFile(Project / "AssetDatabase.assetdb", database + DatabaseRows);
        ApplicationConfig config;
        config.WorkspaceDirectory = Project.string();
        config.AssetDirectory = Assets.string();
        config.AssetDatabaseFile = (Project / "AssetDatabase.assetdb").string();
        config.AssetDatabaseCacheDirectory = (Project / ".Cache/AssetDatabase").string();
        Engine.emplace();
        ASSERT_TRUE(Engine->Initialize(config));
        UseSharedShaderCache();
        Engine->GetAssetManager().WaitForStartupScan();
    }

    /// Stops the engine. The project's files stay until the project goes.
    void Close()
    {
        Engine.reset();
        ShareCookedPrograms(CookCache);
        std::filesystem::current_path(PreviousDirectory);
    }

    BuildSettings Settings() const
    {
        BuildSettings build;
        build.platformName = Platform;
        build.projectRoot = Project;
        build.prebuiltPlayerDirectory = Runtime;
        build.outputDirectory = Output;
        build.compileScripts = false;
        build.buildConfiguration = "Release";
        build.scenes = {"Scenes/Main.scene"};
        build.playerConfig.gameName = "ShipRulesProbe";
        return build;
    }

    // The project and output folders hold text that a shell changes (cmd expands %OS%; sh expands $5 and
    // runs the backticks), so each export that starts a tool proves that the tool gets these paths as written.
#if defined(_WIN32)
    static constexpr std::string_view kShellFolder = "Orange %OS% & ^ $5 'a'";
#else
    static constexpr std::string_view kShellFolder = "Tower $5 `echo x`";
#endif
    const std::string Platform;
    ScopedTempDir Temporary{MakeUniqueTempDirectory("ship_rules_export")};
    const std::filesystem::path PreviousDirectory = std::filesystem::current_path();
    const std::filesystem::path Project = Temporary.Path() / kShellFolder;
    const std::filesystem::path Assets = Project / "Assets";
    const std::filesystem::path Runtime = Temporary.Path() / "Runtime";
    const std::filesystem::path Output = Temporary.Path() / (std::string(kShellFolder) + " out");
    /// The cache and the record of the material cook that an export runs.
    const std::filesystem::path CookCache = Project / ".Build/MaterialVariantCook";
    /// The engine between Start and Close.
    std::optional<EngineCore> Engine;
    // Folder ship rules: {folder, rule}.
    std::vector<std::pair<std::string, std::string>> FolderRules = {{"Data", "always"}, {"Old", "never"}};
    // More rows of that database, each with its line end.
    std::string DatabaseRows;
};
} // namespace GameEngine::TestUtils

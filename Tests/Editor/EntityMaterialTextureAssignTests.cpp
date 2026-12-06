#include "Editor/Entities/EntityMaterialTextureAssign.h"

#include "Assets/AssetManager.h"
#include "Assets/AssetRegistry.h"
#include "Components/Rendering/MeshRenderer.h"
#include "Core/Application.h"
#include "Core/Engine.h"
#include "ECS/ECSTemplates.h"
#include "ECS/World.h"
#include "LogCapture.h"
#include "Logger/Logger.h"
#include "ScopedFileRangeHold.h"
#include "TestTempDir.h"

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <string>
#include <system_error>
#include <thread>
#include <vector>

#include <gtest/gtest.h>

using namespace GameEngine;

namespace
{
constexpr const char* kSourceAlias = "materialtextureassign";
constexpr std::chrono::seconds kUnmountTimeout{20};
constexpr std::chrono::milliseconds kUnmountPollInterval{1};

bool SaysTheMaterialIsNotRestored(const std::string& line)
{
    return line.find("so the redo did not restore the material that the texture drop made") != std::string::npos &&
           line.find("then try again") != std::string::npos;
}
} // namespace

class EntityMaterialTextureAssignTests : public ::testing::Test
{
protected:
    // A recreate registers and loads the file it wrote, which needs the engine's asset manager. The suite's
    // folder is an asset source, so a file in it gets a GUID when something registers it.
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

        s_Root = TestUtils::MakeUniqueTempDirectory("ge_material_texture_assign");
        // Tests check whether RecreateMaterialFile itself registers files in this folder, so neither
        // a background startup scan nor a file watcher may register them.
        AssetSourceDesc source{};
        source.Alias = kSourceAlias;
        source.Root = s_Root;
        source.RequiresScan = false;
        source.RegisterFileWatcher = false;
        ASSERT_TRUE(engine.GetAssetManager().RegisterSource(source));
    }

    static void TearDownTestSuite()
    {
        EngineCore& engine = EngineCore::GetInstance();
        if (engine.IsInitialized())
        {
            AssetManager& assets = engine.GetAssetManager();
            struct UnmountState
            {
                bool Removed = false;
                bool Succeeded = false;
            };
            auto unmountState = std::make_shared<UnmountState>();
            if (assets.BeginUnregisterSource(kSourceAlias,
                                             [unmountState](bool succeeded)
                                             {
                                                 unmountState->Succeeded = succeeded;
                                                 unmountState->Removed = true;
                                             }))
            {
                const auto deadline = std::chrono::steady_clock::now() + kUnmountTimeout;
                while (!unmountState->Removed && std::chrono::steady_clock::now() < deadline)
                {
                    assets.Update();
                    if (!unmountState->Removed)
                        std::this_thread::sleep_for(kUnmountPollInterval);
                }
                EXPECT_TRUE(unmountState->Removed) << "the test source did not finish unmounting";
                EXPECT_TRUE(unmountState->Succeeded) << "the test source unmount failed";
            }
        }
        if (!s_Root.empty())
        {
            std::error_code removeError;
            std::filesystem::remove_all(s_Root, removeError);
            s_Root.clear();
        }
    }

    static AssetRegistry& Registry() { return EngineCore::GetInstance().GetAssetManager().GetRegistry(); }

    static std::filesystem::path s_Root;
};

std::filesystem::path EntityMaterialTextureAssignTests::s_Root;

#if defined(_WIN32)
// Another program holds a file at the material's path, so it can be neither written past its end nor
// replaced: the recreate returns false, the file keeps its bytes and the registry does not take it.
TEST_F(EntityMaterialTextureAssignTests, RecreateOverAFileAnotherProgramHoldsFailsAndKeepsTheFile)
{
    const std::filesystem::path path = s_Root / "Created.material";
    const std::string existing = "{}\n";
    std::ofstream(path, std::ios::binary) << existing;
    {
        const TestUtils::ScopedFileRangeHold hold(path, existing.size());
        ASSERT_TRUE(hold.IsHeld());

        EXPECT_FALSE(Editor::RecreateMaterialFile(path, "{ \"schemaVersion\": 3, \"materialName\": \"Created\" }\n"));
    }
    std::ifstream input(path, std::ios::binary);
    EXPECT_EQ(std::string(std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()), existing)
        << "the failed recreate changed the file";
    EXPECT_TRUE(Registry().FindRegisteredGuid(path).IsNull()) << "the failed recreate registered the file";
}
#endif

// The replay of a texture drop that made a material, after its undo: a folder takes the material's
// path, so the file cannot be made again. The replay fails, the mesh keeps no material, and the
// warning says that the material is not restored.
TEST_F(EntityMaterialTextureAssignTests, AReplayThatCannotWriteTheMaterialItMadeChangesNothing)
{
    ECS::World world;
    const ECS::EntityHandle entity = world.CreateEntity();
    world.AddComponentImmediate(entity, Components::MeshRenderer{});

    Editor::TextureOnMeshAssignState state{};
    state.entity = entity;
    state.slotKey = "albedoMap";
    state.createdNewMaterial = true;
    state.newMaterialPath = s_Root / "Taken.material";
    state.newMaterialJson = "{ \"schemaVersion\": 3, \"materialName\": \"Taken\" }\n";
    state.newMaterialGuid = GUID::Generate();
    std::filesystem::create_directories(state.newMaterialPath);

    std::vector<std::string> warnings;
    {
        TestLog::ScopedLogCapture capture(&warnings, Logger::LogLevel::Warning);
        EXPECT_FALSE(Editor::ReplayTextureOnMeshAssign(world, state));
    }
    EXPECT_TRUE(std::any_of(warnings.begin(), warnings.end(), SaysTheMaterialIsNotRestored))
        << "no warning says that the material is not restored";
    EXPECT_TRUE(world.GetComponent<Components::MeshRenderer>(entity)->materialAssetGuid.ToGuid().IsNull())
        << "the failed replay pointed the mesh at a material that has no file";
}

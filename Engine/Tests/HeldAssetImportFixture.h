#pragma once

// A temp project whose model and material imports wait at a gate the test
// releases: a cold import still in flight. The engine is started on the
// project; each held decode waits at the gate and can be made to fail. A frame
// that waits for one returns only after the watchdog opened the gate at the
// hang guard, so a closed gate after a frame proves that it did not wait.
// Shared by the resolve tests: a fixture per file derives from it so each file
// keeps its own test suite.

#include <gtest/gtest.h>

#include "Assets/AssetManager.h"
#include "Assets/AssetRegistry.h"
#include "Assets/MaterialAsset.h"
#include "Assets/ModelAsset.h"
#include "Core/Engine.h"
#include "ECSModules/Rendering/SkeletonStore.h"
#include "Engine/Rendering/RenderServices.h"
#include "EngineTestShaderSetup.h"
#include "HangGuard.h"
#include "ImportGate.h"
#include "Rendering/Common/Utils.h"
#include "Rendering/Core/Device.h"
#include "SharedHeadlessDevice.h"
#include "TemporaryWorkspaceEngineFixture.h"

#include <filesystem>
#include <fstream>
#include <memory>
#include <optional>
#include <thread>

namespace GameEngine::Testing
{

// One triangle, its buffer embedded.
inline constexpr const char* kHeldTriangleGltf =
    R"({"asset":{"version":"2.0"},"scene":0,"scenes":[{"nodes":[0]}],"nodes":[{"mesh":0,"name":"Tri"}],)"
    R"("meshes":[{"name":"Tri","primitives":[{"attributes":{"POSITION":0},"indices":1}]}],)"
    R"("accessors":[{"bufferView":0,"componentType":5126,"count":3,"type":"VEC3","min":[0,0,0],"max":[1,1,0]},)"
    R"({"bufferView":1,"componentType":5123,"count":3,"type":"SCALAR"}],)"
    R"("bufferViews":[{"buffer":0,"byteOffset":0,"byteLength":36},{"buffer":0,"byteOffset":36,"byteLength":6}],)"
    R"("buffers":[{"byteLength":44,"uri":"data:application/octet-stream;base64,)"
    R"(AAAAAAAAAAAAAAAAAACAPwAAAAAAAAAAAAAAAAAAgD8AAAAAAAABAAIAAAA="}]})";

// The smallest material document that parses.
inline constexpr const char* kHeldMinimalMaterial =
    R"({"schemaVersion": 3, "materialName": "HeldMaterial", "lightingModel": "StandardPBR"})";

// A model whose decode waits at the gate. A skinned one gains a skeleton once
// it has loaded, as a rigged import does.
class HeldModelAsset final : public ModelAsset
{
  public:
    HeldModelAsset(const GUID& guid, const std::filesystem::path& path, ImportGate& gate, bool fails, bool skinned)
        : ModelAsset(guid, path), m_Gate(gate), m_Fails(fails), m_Skinned(skinned)
    {
    }

    bool Load() override
    {
        m_Gate.Hold(AssetType::Model);
        return Finish(!m_Fails && ModelAsset::Load());
    }

    bool LoadFromData(std::span<const uint8> data) override
    {
        m_Gate.Hold(AssetType::Model);
        return Finish(!m_Fails && ModelAsset::LoadFromData(data));
    }

  private:
    bool Finish(bool loaded)
    {
        if (loaded && m_Skinned)
        {
            auto& store = Engine::Renderer::SkeletonStore::Instance();
            const uint32 skeleton = store.CreateSkeleton(3);
            store.Get(skeleton)->SkinJointCount = 3;
            store.Get(skeleton)->JointNodes = {0, 1, 2};
            SetSkeletonIdForTest(skeleton);
        }
        return loaded;
    }

    ImportGate& m_Gate;
    bool m_Fails = false;
    bool m_Skinned = false;
};

class HeldMaterialAsset final : public MaterialAsset
{
  public:
    HeldMaterialAsset(const GUID& guid, const std::filesystem::path& path, ImportGate& gate, bool fails)
        : MaterialAsset(guid, path), m_Gate(gate), m_Fails(fails)
    {
    }

    bool Load() override
    {
        m_Gate.Hold(AssetType::Material);
        return !m_Fails && MaterialAsset::Load();
    }

    bool LoadFromData(std::span<const uint8> data) override
    {
        m_Gate.Hold(AssetType::Material);
        return !m_Fails && MaterialAsset::LoadFromData(data);
    }

  private:
    ImportGate& m_Gate;
    bool m_Fails = false;
};

class HeldAssetImportFixture : public TemporaryWorkspaceEngineFixture
{
  protected:
    void SetUp() override
    {
        TemporaryWorkspaceEngineFixture::SetUp();
        if (!m_Initialized)
            return;
        // Asset types come from the type registry's factory: TearDown puts the engine's own back.
        ASSERT_TRUE(Types().TryGetAssetTypeRegistration(AssetType::Model, m_ModelRegistration));
        ASSERT_TRUE(Types().TryGetAssetTypeRegistration(AssetType::Material, m_MaterialRegistration));
        Rendering::Utils::SetShaderFileLoader(nullptr);
        Rendering::Utils::SetShaderPathResolver(&Testing::EngineTestShaderPathResolver);
        m_Device = MakeHeadlessDevice();
        if (!m_Device)
            GTEST_SKIP() << "No Vulkan device available";
        ASSERT_TRUE(m_Services->Initialize(m_Device.get()));
        m_ServicesInitialized = true;
        m_Watchdog = std::thread([this] { m_Gate.OpenAfterHangGuard(); });
    }

    void TearDown() override
    {
        m_Gate.Release();
        if (m_Watchdog.joinable())
            m_Watchdog.join();
        if (m_Initialized)
            EngineCore::GetInstance().DisableRenderingLoop();
        if (m_ServicesInitialized)
            m_Services->Shutdown();
        // Destroyed while the engine runs: a material system that prewarmed drains on the job system.
        m_Services.reset();
        if (m_Device)
            m_Device->Shutdown();
        if (m_Initialized)
        {
            if (m_ModelOverridden)
            {
                Types().UnregisterAssetType(AssetType::Model);
                Types().RegisterAssetType(m_ModelRegistration);
            }
            if (m_MaterialOverridden)
            {
                Types().UnregisterAssetType(AssetType::Material);
                Types().RegisterAssetType(m_MaterialRegistration);
            }
        }
        TemporaryWorkspaceEngineFixture::TearDown();
    }

    static AssetTypeRegistry& Types()
    {
        return EngineCore::GetInstance().GetAssetManager().GetRegistry().GetTypeRegistry();
    }

    static AssetRegistry& Registry() { return EngineCore::GetInstance().GetAssetManager().GetRegistry(); }

    // Makes every model asset a held model (failing its load when `fails`,
    // gaining a skeleton when `skinned`) and registers a triangle glTF under
    // `fileName`; returns its GUID.
    GUID RegisterHeldModel(bool fails, bool skinned = false, const char* fileName = "hold_triangle.gltf")
    {
        if (!m_ModelOverridden)
        {
            Types().UnregisterAssetType(AssetType::Model);
            AssetTypeRegistration held = m_ModelRegistration;
            held.factory = [this, fails, skinned](const AssetMetadata& metadata) -> SharedPtr<Asset> {
                return std::make_shared<HeldModelAsset>(metadata.Guid, metadata.Path, m_Gate, fails, skinned);
            };
            EXPECT_TRUE(Types().RegisterAssetType(held));
            m_ModelOverridden = true;
        }
        return RegisterFile(fileName, kHeldTriangleGltf);
    }

    // Makes every material asset a held material and registers a minimal one
    // under `fileName`; returns its GUID.
    GUID RegisterHeldMaterial(bool fails, const char* fileName = "hold.material")
    {
        if (!m_MaterialOverridden)
        {
            Types().UnregisterAssetType(AssetType::Material);
            AssetTypeRegistration held = m_MaterialRegistration;
            held.factory = [this, fails](const AssetMetadata& metadata) -> SharedPtr<Asset> {
                return std::make_shared<HeldMaterialAsset>(metadata.Guid, metadata.Path, m_Gate, fails);
            };
            EXPECT_TRUE(Types().RegisterAssetType(held));
            m_MaterialOverridden = true;
        }
        return RegisterFile(fileName, kHeldMinimalMaterial);
    }

    GUID RegisterFile(const char* fileName, const char* contents)
    {
        const std::filesystem::path path = m_Root / "Assets" / fileName;
        {
            std::ofstream out(path, std::ios::binary);
            out << contents;
        }
        EXPECT_TRUE(Registry().RegisterAsset(path));
        return Registry().GetAssetGUID(path);
    }

    // The engine-managed rendering loop over this fixture's render services, the
    // frame path the Player runs; its world is the engine's primary world.
    ECS::World* EnableRenderingLoop()
    {
        EngineCore& engine = EngineCore::GetInstance();
        if (!engine.EnableRenderingLoop(&*m_Services))
            return nullptr;
        return engine.GetPrimaryWorld();
    }

    // One frame of the engine's per-frame work this test exercises: the asset
    // manager's main-thread update, then the rendering loop.
    void StepFrame()
    {
        EngineCore::GetInstance().GetAssetManager().Update();
        EngineCore::GetInstance().StepRenderingLoop(1.0f / 60.0f);
    }

    // One frame while the imports are held. True when it returned with the gate still closed.
    bool FrameReturnsWhileImportsAreHeld()
    {
        StepFrame();
        return !m_Gate.IsReleased();
    }

    // Frames until `done` holds.
    template <typename Done>
    testing::AssertionResult StepFramesUntil(Done done)
    {
        return Tests::HoldsBeforeHangGuard([this, &done] {
            if (done())
                return true;
            StepFrame();
            return false;
        });
    }

    AssetTypeRegistration m_ModelRegistration;
    AssetTypeRegistration m_MaterialRegistration;
    bool m_ModelOverridden = false;
    bool m_MaterialOverridden = false;
    ImportGate m_Gate;
    std::thread m_Watchdog;
    std::unique_ptr<Rendering::IDevice> m_Device;
    // Holds a value until TearDown.
    std::optional<Engine::Renderer::RenderServices> m_Services{std::in_place};
    bool m_ServicesInitialized = false;
};

} // namespace GameEngine::Testing

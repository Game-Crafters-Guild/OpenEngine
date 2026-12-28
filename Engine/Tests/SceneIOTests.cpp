#include "Particles/ParticleStack/ParticleStackAuthoring.h"
#include <gtest/gtest.h>

#include "EngineLogCapture.h"

#include "Scene/FieldSerializerRegistry.h"
#include "Scene/KeptSceneLines.h"
#include "Scene/ReflectionSceneSchema.h"
#include "Scene/RenderLayerMaskText.h"
#include "Scene/SavedAssetPathTextsTesting.h"
#include "Scene/SceneDoc.h"
#include "Scene/SceneEngineEmbedMaterializer.h"
#include "Scene/DrivenFieldListerLedger.h"
#include "Scene/DrivenFields.h"
#include "Scene/SceneIO.h"
#include "Scene/SceneSchemaRegistry.h"
#include "Scene/SceneValue.h"

#include "JobSystem/WorkStealingThreadPool.h"

#include <atomic>
#include <thread>

#include <nlohmann/json.hpp>

#include "AssetCore/GUID.h"
#include "Assets/AssetDependencyExtractor.h"
#include "Assets/AssetManager.h"
#include "Assets/MaterialAsset.h"
#include "Assets/ModelMaterialSlotTable.h"
#include "Assets/Packages/ProjectPackagesManifest.h"
#include "Assets/Parsers/SceneAssetParser.h"

#include "Components/Audio/AudioEmitter.h"
#include "Components/Hierarchy.h"
#include "Components/HierarchyQueries.h"
#include "Components/Name.h"
#include "Components/PrefabInstance.h"
#include "Animation/AnimationTimeline.h"
#include "Animation/TimelineSerializer.h"
#include "Components/Animation/AnimatedSprite2D.h"
#include "Components/Animation/Animator.h"
#include "Components/Animation/BoneSocket.h"
#include "Components/Animation/HumanoidRetargeterComponent.h"
#include "Components/Animation/ValueCurve.h"
#include "Components/Rendering/Camera.h"
#include "Components/Rendering/LODGroup.h"
#include "Components/Rendering/MorphTargetWeights.h"
#include "Components/Rendering/Ocean.h"
#include "Components/Rendering/Light.h"
#include "Components/Rendering/SkySunDrive.h"
#include "Components/Rendering/Skybox.h"
#include "Components/Rendering/FarRepresentation.h"
#include "Components/Rendering/MeshRenderer.h"
#include "Components/Navigation/NavigationAgent.h"
#include "Components/Navigation/NavigationSurface.h"
#include "Core/Engine.h"
#include "Engine/Rendering/Camera.h"
#include "Engine/Rendering/MeshNameRegistry.h"
#include "Engine/Rendering/PostProcessEffectRegistry.h"
#include "Components/Rendering/ParticleRenderer.h"
#include "Components/Rendering/Particles.h"
#include "Components/Rendering/PostProcessVolume.h"
#include "Components/Rendering/ReflectionProbe.h"
#include "Components/Terrain/TerrainModifierEffects.h"
#include "Components/Rendering/PostProcessEffects/AmbientOcclusionEffect.h"
#include "Components/Rendering/PostProcessEffects/AtmosphericCloudLayer.h"
#include "Components/Rendering/PostProcessEffects/VolumetricClouds.h"
#include "Components/Rendering/PostProcessEffects/BloomEffect.h"
#include "Components/Rendering/PostProcessEffects/ChromaticAberrationEffect.h"
#include "Components/Rendering/PostProcessEffects/ColorFilterEffect.h"
#include "Components/Rendering/PostProcessEffects/ColorGradeEffect.h"
#include "Components/Rendering/PostProcessEffects/ContrastAdaptiveSharpenEffect.h"
#include "Components/Rendering/PostProcessEffects/CrtEffect.h"
#include "Components/Rendering/PostProcessEffects/CubeLutEffect.h"
#include "Components/Rendering/PostProcessEffects/DebandEffect.h"
#include "Components/Rendering/PostProcessEffects/DepthOfFieldEffect.h"
#include "Components/Rendering/PostProcessEffects/ExposureAdjustmentEffect.h"
#include "Components/Rendering/PostProcessEffects/FastBlurEffect.h"
#include "Components/Rendering/PostProcessEffects/FilmSimulationEffect.h"
#include "Components/Rendering/PostProcessEffects/HeatDistortionEffect.h"
#include "Components/Rendering/PostProcessEffects/HeightFogEffect.h"
#include "Components/Rendering/PostProcessEffects/ScreenSpaceReflectionsEffect.h"
#include "Components/Rendering/PostProcessEffects/VolumetricFogEffect.h"
#include "Components/Rendering/PostProcessEffects/VignetteEffect.h"
#include "Components/Rendering/PostProcessEffects/ShadowSettingsEffect.h"
#include "Components/Rendering/PostProcessEffects/HeightFogEffectPresets.h"
#include "Components/Rendering/AmbientLight.h"
#include "Components/Rendering/SkyEnvironment.h"
#include "Components/RuntimeOnlyEntity.h"
#include "Components/SceneEntityTag.h"
#include "Components/SceneSubsceneInstance.h"
#include "Components/SceneViewHidden.h"
#include "Components/Rendering/WindVolume.h"
#include "Components/Spline/SplineComponent.h"
#include "Components/Spline/SplineExtrude.h"
#include "Components/Spline/SplineFence.h"
#include "Components/Spline/SplineWall.h"
#include "Components/Spline/SplinePlacement.h"
#include "Components/Markup/Markup.h"
#include "Components/Measure/MeasureComponent.h"
#include "Components/TemplateGroundPlaceholder.h"
#include "Components/Terrain/Terrain.h"
#include "Terrain/TerrainTypes.h" // kMaxTerrainMaterialLayers (the paint-layer clamp bound)
#include "TerrainGrass/TerrainGrassPresets.h"
#include "Engine/Build/GameConfig.h"
#include "FileSystem/FileSystem.h"
#include "Types/PathUtils.h"
#include "Components/Terrain/TerrainGrass.h"
#include "Components/Terrain/TerrainModifierEffects.h"
#include "Components/Terrain/TerrainModifierVolume.h"
#include "Components/Terrain/TerrainModifiers.h"
#include "Components/Terrain/TerrainPlanetRelief.h"
#include "Components/Transform.h"
#include "Components/Video/VideoTextureComponent.h"
#include "ECS/Component/ComponentFactory.h"
#include "ECS/Component/ComponentFieldRegistry.h"
#include "ECS/Component/ComponentRegistry.h"
#include "ECS/ECSTemplates.h"
#include "ECS/Entity.h"
#include "ECS/UnresolvedComponentStore.h"
#include "Logger/Logger.h"
#include "MarkupECS/MarkupService.h"
#include "Memory/AllocationCountScope.h"
#include "Memory/Testing/EngineAllocationsCounted.h"
#include "Components/Navigation/NavigationSource.h"
#include "Components/Terrain/GroundStreamingSource.h"
#include "PathfindingECS/Components/NavigationObstacle.h"
#include "PhysicsECS/Components/BoxColliderShape.h"
#include "PhysicsECS/Components/CharacterController.h"
#include "PhysicsECS/Components/PhysicsBody.h"
#include "SplineECS/SplineService.h"
#include "TerrainECS/Scene/TerrainSceneSchemas.h"
#include "TerrainECS/TerrainSizingPlan.h"
#include "TerrainECS/SurfaceHeightQuery.h"
#include "TerrainGrass/Scene/TerrainGrassSceneSchemas.h"
#include "Types/StringUtils.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <format>
#include <fstream>
#include <functional>
#include <array>
#include <iterator>
#include <sstream>
#include <span>
#include <limits>
#include <string>
#include <tuple>
#include <utility>
#include <vector>
#include "CommentStripper.h"
#include "ScopedGameModule.h"
#include "ScopedDeepTempDir.h"
#include "ShearedNodeBasis.h"
#include "StagedTestPaths.h"
#include "StructParser.h"
#include "TestTempDir.h"
#include "TypeHierarchy.h"
#include "ECS/WorldTestAccess.h"

using namespace GameEngine;

struct ClampedSplitRgbProbe
{
    float Tint[3] = {0.25f, 0.5f, 0.75f};
};
GE_REFLECT(ClampedSplitRgbProbe, Tint);

// A component that only reflection saves. Its fields register in the one test that reads it, so no reflection
// schema of it exists before that test. The name fits in a string with no heap buffer.
struct BlockScanProbe
{
    std::int32_t Value = 0;
};
GE_REFLECT(BlockScanProbe, Value);

// A component of the kept line tests. Its schema writes Target, which is no reflected field.
struct KeptReferenceProbe
{
    std::int32_t Order = 0;
    ECS::EntityHandle Target{};
};
GE_REFLECT(KeptReferenceProbe, Order);

// Components of the switch line tests. Only reflection saves SwitchLineProbe, so its lines come after the lines of
// the hand-written schemas; the token of SwitchLineProbeTail starts with its token.
struct SwitchLineProbe
{
    std::int32_t Value = 0;
};
GE_REFLECT(SwitchLineProbe, Value);

struct SwitchLineProbeTail
{
    std::int32_t Value = 0;
};

struct SwitchLineCaseProbe
{
    std::int32_t Value = 0;
};

namespace
{
// Example of a user-defined component + schema registered outside Engine libraries.
struct Health
{
    float value = 0.0f;
};

struct DebugMarker
{
    float value = 0.0f;
};

struct MatUser
{
    AssetType type = AssetType::Unknown;
    char guid[64]{}; // GUID string (null-terminated)
};

class HealthSchema final : public Scene::ISceneComponentSchema
{
  public:
    std::string_view GetComponentName() const override { return "Health"; }
    ECS::ComponentTypeId GetOwnedComponentType() const override { return ECS::GetComponentTypeId<Health>(); }

    void Serialize(const ECS::World& world, ECS::EntityHandle entity, [[maybe_unused]] const Scene::SceneWriteContext& ctx, std::vector<std::string>& outLines) const override
    {
        const auto* h = world.GetComponent<Health>(entity);
        if (!h)
            return;
        outLines.push_back(std::string("Health.value = ") + std::to_string(h->value));
    }

    bool ApplyProperty(ECS::World& world,
                       ECS::EntityHandle entity,
                       const Scene::SceneReadContext& ctx,
                       std::string_view property,
                       std::string_view value,
                       std::string* outError) const override
    {
        if (property != "value")
        {
            return Scene::ReportUnknownField(ctx, GetComponentName(), property, outError);
        }
        float v = 0.0f;
        if (!Scene::ParseFloat(value, v))
        {
            if (outError)
                *outError = "Health.value must be a number";
            return false;
        }
        world.AddComponentImmediate(entity, Health{v});
        return true;
    }
};

class DebugMarkerSchema final : public Scene::ISceneComponentSchema
{
  public:
    std::string_view GetComponentName() const override { return "DebugMarker"; }
    ECS::ComponentTypeId GetOwnedComponentType() const override { return ECS::GetComponentTypeId<DebugMarker>(); }

    void Serialize(const ECS::World& world, ECS::EntityHandle entity, [[maybe_unused]] const Scene::SceneWriteContext& ctx, std::vector<std::string>& outLines) const override
    {
        const auto* d = world.GetComponent<DebugMarker>(entity);
        if (!d)
            return;
        outLines.push_back(std::string("DebugMarker.value = ") + std::to_string(d->value));
    }

    bool ApplyProperty(ECS::World& world,
                       ECS::EntityHandle entity,
                       const Scene::SceneReadContext& ctx,
                       std::string_view property,
                       std::string_view value,
                       std::string* outError) const override
    {
        if (property != "value")
        {
            return Scene::ReportUnknownField(ctx, GetComponentName(), property, outError);
        }
        float v = 0.0f;
        if (!Scene::ParseFloat(value, v))
        {
            if (outError)
                *outError = "DebugMarker.value must be a number";
            return false;
        }
        world.AddComponentImmediate(entity, DebugMarker{v});
        return true;
    }

    bool Remove(ECS::World& world, ECS::EntityHandle entity) const override
    {
        world.RemoveComponentImmediate<DebugMarker>(entity);
        return true;
    }
};

GE_REGISTER_SCENE_SCHEMA(HealthSchema)
GE_REGISTER_SCENE_SCHEMA(DebugMarkerSchema)

class MatUserSchema final : public Scene::ISceneComponentSchema
{
  public:
    std::string_view GetComponentName() const override { return "MatUser"; }
    ECS::ComponentTypeId GetOwnedComponentType() const override { return ECS::GetComponentTypeId<MatUser>(); }

    void Serialize(const ECS::World& world, ECS::EntityHandle entity, [[maybe_unused]] const Scene::SceneWriteContext& ctx, std::vector<std::string>& outLines) const override
    {
        const auto* m = world.GetComponent<MatUser>(entity);
        if (!m)
            return;
        if (m->guid[0] == '\0')
            return;
        outLines.push_back(std::string("MatUser.material = &{") + std::string(m->guid) + "}");
    }

    bool ApplyProperty(ECS::World& world,
                       ECS::EntityHandle entity,
                       const Scene::SceneReadContext& ctx,
                       std::string_view property,
                       std::string_view value,
                       std::string* outError) const override
    {
        if (property != "material")
        {
            return Scene::ReportUnknownField(ctx, GetComponentName(), property, outError);
        }

        Scene::SceneValue v{};
        std::string perr;
        if (!Scene::ParseValue(value, v, &perr))
        {
            if (outError)
                *outError = perr;
            return false;
        }

        if (v.Kind != Scene::SceneValueKind::ResourceRef)
        {
            if (outError)
                *outError = "MatUser.material expects a #resource reference";
            return false;
        }

        AssetReference ref{};
        std::string rerr;
        if (!Scene::TryResolveResourceIdToAssetReference(ctx, v.StringValue, ref, &rerr))
        {
            if (outError)
                *outError = rerr;
            return false;
        }

        MatUser mu{};
        mu.type = ref.type;
        std::memset(mu.guid, 0, sizeof(mu.guid));
        const std::string gs = ref.guid.ToString();
        const size_t n = std::min(gs.size(), sizeof(mu.guid) - 1);
        std::memcpy(mu.guid, gs.data(), n);
        mu.guid[n] = '\0';
        world.AddComponentImmediate(entity, mu);
        return true;
    }
};

GE_REGISTER_SCENE_SCHEMA(MatUserSchema)

// V2 component+schema that exercises FormatAssetReferenceForSave/TryResolveAssetReference.
// Stored as POD so it satisfies the ECS Component concept.
struct MatUserV2
{
    char guid[64]{};  // null-terminated GUID string ("" when unset)
    char path[256]{}; // null-terminated path string ("" when unset)
};

class MatUserV2Schema final : public Scene::ISceneComponentSchema
{
  public:
    std::string_view GetComponentName() const override { return "MatUserV2"; }
    ECS::ComponentTypeId GetOwnedComponentType() const override { return ECS::GetComponentTypeId<MatUserV2>(); }

    void Serialize(const ECS::World& world, ECS::EntityHandle entity, [[maybe_unused]] const Scene::SceneWriteContext& ctx, std::vector<std::string>& outLines) const override
    {
        const auto* m = world.GetComponent<MatUserV2>(entity);
        if (!m)
            return;
        const bool hasGuid = m->guid[0] != '\0';
        const bool hasPath = m->path[0] != '\0';
        if (!hasGuid && !hasPath)
            return;
        GUID g = GUID::Null();
        if (hasGuid)
        {
            try
            {
                g = GUID(std::string(m->guid));
            }
            catch (...)
            {
            }
        }
        outLines.push_back(std::string("MatUserV2.mat = ") +
                           Scene::FormatAssetReferenceForSave(ctx, g, std::string_view(m->path)));
    }

    bool ApplyProperty(ECS::World& world,
                       ECS::EntityHandle entity,
                       const Scene::SceneReadContext& ctx,
                       std::string_view property,
                       std::string_view value,
                       std::string* outError) const override
    {
        if (property != "mat")
        {
            return Scene::ReportUnknownField(ctx, GetComponentName(), property, outError);
        }
        Scene::SceneValue sv{};
        if (!Scene::ParseValue(value, sv, outError))
            return false;

        AssetReference ref{};
        if (!Scene::TryResolveAssetReference(ctx, sv, AssetType::Material, ref, outError))
            return false;

        MatUserV2 mu{};
        if (!ref.guid.IsNull())
        {
            const std::string gs = ref.guid.ToString();
            const size_t n = std::min(gs.size(), sizeof(mu.guid) - 1);
            std::memcpy(mu.guid, gs.data(), n);
            mu.guid[n] = '\0';
        }
        if (!ref.path.empty())
        {
            const size_t n = std::min(ref.path.size(), sizeof(mu.path) - 1);
            std::memcpy(mu.path, ref.path.data(), n);
            mu.path[n] = '\0';
        }
        world.AddComponentImmediate(entity, mu);
        return true;
    }

    bool Remove(ECS::World& world, ECS::EntityHandle entity) const override
    {
        world.RemoveComponentImmediate<MatUserV2>(entity);
        return true;
    }

    void EnumerateAssetReferences(const ECS::World& world,
                                  ECS::EntityHandle entity,
                                  const AssetRefVisitor& visitor) const override
    {
        const auto* m = world.GetComponent<MatUserV2>(entity);
        if (!m || !visitor || m->guid[0] == '\0')
            return;
        GUID g = GUID::Null();
        try
        {
            g = GUID(std::string(m->guid));
        }
        catch (...)
        {
        }
        if (!g.IsNull())
        {
            const std::string_view path = m->path[0] != '\0' ? std::string_view(m->path) : std::string_view{};
            visitor(g, AssetType::Material, path, "mat");
        }
    }
};

GE_REGISTER_SCENE_SCHEMA(MatUserV2Schema)

// Test resolver: in-memory map of (guid <-> path) pairs.
// Set up in the test, then passed to Save/SceneReadOptions.
class FakeAssetResolver final : public Scene::ISceneAssetResolver
{
  public:
    void SetRoot(std::filesystem::path root) { m_Root = std::move(root); }
    // Mirrors the editor resolver: AssetRegistry::RegisterAssetByPath fails for
    // paths that aren't on disk, so GetOrCreateAssetGuid returns Null for them.
    void SetMintRequiresFileOnDisk(bool require) { m_MintRequiresFileOnDisk = require; }
    // Mirrors a packaged game on a volume with letter case: the identity store finds a listed asset in any letter case,
    // and TryGetGuidAndType needs the exact one.
    void SetStoreIgnoresCase(bool ignoresCase) { m_StoreIgnoresCase = ignoresCase; }
    // A further mount searched after the primary root, in registration order —
    // the editor mount, for a scene shipped with the editor.
    void AddMountRoot(std::filesystem::path root) { m_MountRoots.push_back(std::move(root)); }
    void Bind(const GUID& g, const std::filesystem::path& relPath, AssetType t)
    {
        const auto abs = (m_Root / relPath).lexically_normal();
        m_GuidToPath[g] = {abs, t};
        m_PathToGuid[PathToUtf8(abs.lexically_normal())] = {g, t};
    }
    void Unbind(const GUID& g)
    {
        auto it = m_GuidToPath.find(g);
        if (it == m_GuidToPath.end())
            return;
        m_PathToGuid.erase(PathToUtf8(it->second.first.lexically_normal()));
        m_GuidToPath.erase(it);
    }
    int MintCalls() const { return m_MintCalls; }
    // Mirrors the registry's journaled redirects (rename heals): ResolveGuid
    // chases these, records or not.
    void AddRedirect(const GUID& from, const GUID& to) { m_Redirects[from] = to; }

    std::filesystem::path GetAssetRoot() const override { return m_Root; }
    std::vector<std::filesystem::path> GetSourceRoots() const override { return {m_Root}; }
    // Mirrors AssetManager::ResolveAssetPath: the primary root is the project mount,
    // the first root holding the file wins, and nothing found anchors to the primary.
    std::filesystem::path ResolveAssetPath(const std::filesystem::path& authoredPath) const override
    {
        if (authoredPath.is_absolute())
            return authoredPath;
        if (m_Root.empty())
            return {};
        const auto primary = (m_Root / authoredPath).lexically_normal();
        if (std::filesystem::exists(primary))
            return primary;
        for (const auto& root : m_MountRoots)
        {
            const auto candidate = (root / authoredPath).lexically_normal();
            if (std::filesystem::exists(candidate))
                return candidate;
        }
        return primary;
    }
    GUID ResolveGuid(const GUID& g) const override
    {
        GUID resolved = g;
        for (int depth = 0; depth < 8; ++depth)
        {
            auto it = m_Redirects.find(resolved);
            if (it == m_Redirects.end() || it->second == resolved)
                break;
            resolved = it->second;
        }
        return resolved;
    }
    GUID GetOrCreateAssetGuid(const std::filesystem::path& abs) override
    {
        ++m_MintCalls;
        if (m_MintRequiresFileOnDisk && !std::filesystem::exists(abs))
            return GUID::Null();
        const auto key = PathToUtf8(abs.lexically_normal());
        auto it = m_PathToGuid.find(key);
        if (it != m_PathToGuid.end())
            return it->second.first;
        if (m_StoreIgnoresCase)
        {
            for (const auto& [listedPath, asset] : m_PathToGuid)
            {
                if (EqualsIgnoreCase(listedPath, key))
                    return asset.first;
            }
        }
        // Mint a deterministic GUID (NFC + lowercase) and bind it.
        const GUID g = GUID::Derive(GUID::Null(), key);
        m_GuidToPath[g] = {abs.lexically_normal(), AssetType::Unknown};
        m_PathToGuid[key] = {g, AssetType::Unknown};
        return g;
    }
    bool TryGetPathAndType(const GUID& g, std::filesystem::path& outPath, AssetType& outType) const override
    {
        auto it = m_GuidToPath.find(g);
        if (it == m_GuidToPath.end())
            return false;
        outPath = it->second.first;
        outType = it->second.second;
        return true;
    }
    bool TryGetGuidAndType(const std::filesystem::path& abs, GUID& outGuid, AssetType& outType) const override
    {
        const auto key = PathToUtf8(abs.lexically_normal());
        auto it = m_PathToGuid.find(key);
        if (it == m_PathToGuid.end())
            return false;
        outGuid = it->second.first;
        outType = it->second.second;
        return true;
    }

  private:
    std::filesystem::path m_Root;
    std::unordered_map<GUID, std::pair<std::filesystem::path, AssetType>> m_GuidToPath;
    std::unordered_map<std::string, std::pair<GUID, AssetType>> m_PathToGuid;
    std::unordered_map<GUID, GUID> m_Redirects;
    std::vector<std::filesystem::path> m_MountRoots;
    mutable int m_MintCalls = 0;
    bool m_MintRequiresFileOnDisk = false;
    bool m_StoreIgnoresCase = false;
};

static std::filesystem::path MakeTempPath(const char* filename)
{
    const auto dir = std::filesystem::temp_directory_path() / "GameEngine_SceneIOTests";
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    return (dir / filename).lexically_normal();
}

// Staged fixture mirror root (StageTestAssets); never climbs into the source tree.
static std::filesystem::path ResolveStagedFixturePath(const std::filesystem::path& relativePath)
{
    return (GameEngine::TestPaths::StagedRoot() / relativePath).lexically_normal();
}

static bool WriteFile(const std::filesystem::path& p, const std::string& text)
{
    std::ofstream f(p, std::ios::out | std::ios::binary | std::ios::trunc);
    if (!f.is_open())
        return false;
    f.write(text.data(), static_cast<std::streamsize>(text.size()));
    return f.good();
}

static bool ReadFile(const std::filesystem::path& p, std::string& out)
{
    std::ifstream f(p, std::ios::in | std::ios::binary);
    if (!f.is_open())
        return false;
    f.seekg(0, std::ios::end);
    const std::streamoff size = f.tellg();
    f.seekg(0, std::ios::beg);
    std::string s;
    if (size > 0)
        s.resize(static_cast<size_t>(size));
    if (size > 0)
        f.read(s.data(), size);
    out = std::move(s);
    return true;
}

static ECS::EntityHandle FindByTag(ECS::World& world, const std::string& tag)
{
    auto arches = world.GetAllArchetypes();
    for (auto* a : arches)
    {
        if (!a)
            continue;
        for (const auto& h : a->CollectEntities())
        {
            if (!h.IsValid() || !world.IsValid(h))
                continue;
            if (auto* t = world.GetComponent<Components::SceneEntityTag>(h))
            {
                if (t->View() == tag)
                    return h;
            }
        }
    }
    return ECS::EntityHandle{};
}
// Writes `text` to `path` and loads it; the load must succeed. Returns the load report.
static Scene::SceneDegradation LoadSceneTextWithReport(ECS::World& world, const std::filesystem::path& path,
                                                       const std::string& text)
{
    EXPECT_TRUE(WriteFile(path, text));
    Scene::SceneReadOptions opts{};
    const Scene::SceneInstantiateResult readResult = Scene::ReadSceneInto(world, path, opts);
    const Scene::SceneDegradation& degradation = readResult.Degradation;
    EXPECT_TRUE(readResult) << readResult.Error->message;
    return degradation;
}

struct UnknownFieldRow
{
    const char* Field;
    int Line;
};

// Expects the load report to hold one unknown-field row per {field, line} on `component` of entity
// `entityId` in `path`, and nothing else.
static void ExpectOnlyUnknownFieldRows(const Scene::SceneDegradation& report, const std::filesystem::path& path,
                                       const std::string& entityId, const std::string& component,
                                       std::initializer_list<UnknownFieldRow> rows)
{
    ASSERT_EQ(report.skips.size(), rows.size());
    for (const UnknownFieldRow& row : rows)
    {
        const auto skip = std::find_if(report.skips.begin(), report.skips.end(),
                                       [&row](const Scene::SceneDegradation::Skip& s)
                                       { return s.field == row.Field; });
        ASSERT_NE(skip, report.skips.end()) << component << "." << row.Field << " is not in the load report";
        EXPECT_EQ(skip->component, component);
        EXPECT_EQ(skip->entityId, entityId);
        EXPECT_EQ(skip->file, path);
        EXPECT_EQ(skip->line, row.Line) << row.Field;
        EXPECT_FALSE(skip->preserved) << row.Field;
        EXPECT_EQ(skip->message, Scene::UnknownFieldMessage(component, row.Field));
    }
}
} // namespace

TEST(SceneIO, Load_EntityWithoutName_GetsNameFromSceneId)
{
    const auto scenePath = MakeTempPath("noname.scene");
    const std::string src =
        "[scene name=\"NoName\" version=1]\n"
        "\n"
        "[entity id=\"main_camera\"]\n"
        "Transform.position = (0, 3, -10)\n"
        "Transform.rotation = (0, 0, 0, 1)\n"
        "Transform.scale = (1, 1, 1)\n";
    ASSERT_TRUE(WriteFile(scenePath, src));

    ECS::World world;
    ASSERT_TRUE(Scene::ReadSceneInto(world, scenePath, Scene::SceneReadOptions{}));

    auto h = FindByTag(world, "main_camera");
    ASSERT_TRUE(h.IsValid());
    auto* n = world.GetComponent<Components::Name>(h);
    ASSERT_NE(n, nullptr);
    EXPECT_EQ(n->View(), "main_camera");
}

// A raw component write (GE_ECSABI_SetComponentBytes) can fill all 64 bytes of a
// Name with no terminator. Saving must write exactly those 64
// bytes, not run on into the next entity's value in the same chunk column.
TEST(SceneIO, Save_ANameWithNoTerminatorWritesOnlyItsOwnBytes)
{
    const auto scenePath = MakeTempPath("name_no_terminator.scene");

    ECS::World world;
    const ECS::EntityHandle full = world.CreateEntity();
    const ECS::EntityHandle neighbour = world.CreateEntity();
    ASSERT_TRUE(full.IsValid());
    ASSERT_TRUE(neighbour.IsValid());
    Components::Name fullName{};
    std::memset(fullName.value, 'a', sizeof(fullName.value));
    world.AddComponentImmediate(full, fullName);
    Components::Name neighbourName{};
    std::memcpy(neighbourName.value, "Neighbour", 10);
    world.AddComponentImmediate(neighbour, neighbourName);

    const std::string fullNameText(sizeof(fullName.value), 'a');
    EXPECT_EQ(world.GetComponent<Components::Name>(full)->View(), fullNameText);

    ASSERT_TRUE(Scene::WriteSceneFile(world, scenePath, Scene::SceneWriteOptions{}));
    std::string body;
    ASSERT_TRUE(ReadFile(scenePath, body));
    EXPECT_NE(body.find("Name.value = \"" + fullNameText + "\"\n"), std::string::npos) << body;
    EXPECT_EQ(body.find("aNeighbour"), std::string::npos) << body;
}

// MakeName keeps the first 63 bytes of a longer ASCII text, then a null byte, and fills the rest of a
// shorter text's buffer with null bytes.
TEST(ComponentsName, MakeNameKeepsTheFirst63BytesAndFillsTheRestWithNullBytes)
{
    const std::string longText(80, 'L');
    const Components::Name longName = Components::MakeName(longText);
    constexpr std::size_t kKept = sizeof(longName.value) - 1;
    EXPECT_EQ(std::string_view(longName.value, kKept), std::string_view(longText).substr(0, kKept));
    EXPECT_EQ(longName.value[kKept], '\0');

    const Components::Name shortName = Components::MakeName("Flare");
    EXPECT_EQ(shortName.View(), "Flare");
    const Components::Name allNull{};
    EXPECT_EQ(std::memcmp(shortName.value + 5, allNull.value + 5, sizeof(shortName.value) - 5), 0);
}

// The far mark that the model placement path writes on a placement's root saves with its model and reads back.
TEST(SceneIO, ASceneKeepsTheFarMarkThroughSaveAndLoad)
{
    const auto scenePath = MakeTempPath("far_mark.scene");
    const GUID model = GUID::Derive(GUID{}, "scene-io-test/far-mark-tree");
    {
        ECS::World world;
        const ECS::EntityHandle root = world.CreateEntity();
        world.AddComponentImmediate(root, Components::Transform{});
        world.AddComponentImmediate(root, Components::MakeSceneEntityTag("tree"));
        Components::FarRepresentation mark;
        mark.Model.Set(model);
        world.AddComponentImmediate(root, mark);
        ASSERT_TRUE(Scene::WriteSceneFile(world, scenePath, Scene::SceneWriteOptions{}));
    }
    std::string body;
    ASSERT_TRUE(ReadFile(scenePath, body));
    EXPECT_NE(body.find("FarRepresentation.Model = "), std::string::npos) << body;

    ECS::World loaded;
    ASSERT_TRUE(Scene::ReadSceneInto(loaded, scenePath, Scene::SceneReadOptions{}));
    const ECS::EntityHandle root = FindByTag(loaded, "tree");
    ASSERT_TRUE(root.IsValid());
    const auto* mark = loaded.GetComponent<Components::FarRepresentation>(root);
    ASSERT_NE(mark, nullptr) << body;
    EXPECT_EQ(mark->Model.ToGuid(), model);
}

// A scene in a folder whose path passes the 260 characters of a plain Windows path saves, and the saved file loads.
TEST(SceneIO, ASceneUnderALongPathSavesAndLoads)
{
    const TestUtils::ScopedDeepTempDir root("SceneIOLongPath");
    const auto scenePath = root.Path() / TestUtils::LongRelativeFolder(300) / "deep.scene";
    {
        ECS::World world;
        const ECS::EntityHandle entity = world.CreateEntity();
        world.AddComponentImmediate(entity, Components::Transform{});
        world.AddComponentImmediate(entity, Components::MakeSceneEntityTag("deep"));
        ASSERT_TRUE(Scene::WriteSceneFile(world, scenePath, Scene::SceneWriteOptions{}));
    }
    ECS::World loaded;
    EXPECT_TRUE(Scene::ReadSceneInto(loaded, scenePath, Scene::SceneReadOptions{}));
    EXPECT_TRUE(FindByTag(loaded, "deep").IsValid());
}

// An autosave backup in a folder whose path passes the 260 characters of a plain Windows path names the scene that
// it is the backup of.
TEST(SceneIO, ABackupUnderALongPathReadsTheSceneItIsTheBackupOf)
{
    const TestUtils::ScopedDeepTempDir root("SceneIOLongPathBackup");
    const auto backupPath = root.Path() / TestUtils::LongRelativeFolder(300) / "Scene.backup.scene";
    ECS::World world;
    Scene::SceneWriteOptions options{};
    options.backupOf = "Scenes/deep.scene";
    ASSERT_TRUE(Scene::WriteSceneFile(world, backupPath, options));
    EXPECT_EQ(Scene::ReadSceneBackupOf(backupPath), "Scenes/deep.scene");
}

// A backup that is there and does not read now can hold work, so it is not a missing one. A link whose target is gone
// stands for that: its name is taken and it gives no file.
TEST(SceneIO, ABackupThatIsThereAndDoesNotReadIsNotAMissingOne)
{
    const TestUtils::ScopedTempDir root(TestUtils::MakeUniqueTempDirectory("SceneIOUnreadBackup"));
    EXPECT_EQ(Scene::ReadSceneBackupOf(root.Path() / "gone.scene"), "");
    EXPECT_EQ(Scene::ReadSceneBackupOf(root.Path()), "") << "a folder is no backup";
    const auto backup = root.Path() / "Scene.backup.scene";
    std::error_code error;
    std::filesystem::create_symlink(root.Path() / "gone.scene", backup, error);
    if (error)
        GTEST_SKIP() << "this user cannot create a link: " << error.message();
    EXPECT_FALSE(Scene::ReadSceneBackupOf(backup).has_value());
}

TEST(SceneIO, TheHeaderNameIsTheFileNameOfTheLastSave)
{
    const TestUtils::ScopedTempDir root(TestUtils::MakeUniqueTempDirectory("SceneIOHeaderName"));
    const auto yard = root.Path() / "Yard.scene";
    const auto garden = root.Path() / "Garden.scene";
    ECS::World world;
    ASSERT_TRUE(Scene::WriteSceneFile(world, yard, {}));
    EXPECT_EQ(Scene::ReadSceneHeaderName(yard), "Yard");
    std::filesystem::rename(yard, garden);
    EXPECT_EQ(Scene::ReadSceneHeaderName(garden), "Yard");
    EXPECT_EQ(Scene::ReadSceneHeaderName(yard), "") << "a file that is not there";
}

// A save removes the temporary file that a writer which died left beside the scene.
TEST(SceneIO, ASaveRemovesTheTemporaryFileOfAWriterThatDied)
{
    const TestUtils::ScopedTempDir root(TestUtils::MakeUniqueTempDirectory("SceneIOStaleTemporary"));
    const auto scenePath = root.Path() / "stale.scene";
    // A process id that no running process has.
    const auto stale = root.Path() / "stale.scene.ge-2147483600-77-0.tmp";
    std::ofstream(stale, std::ios::binary) << "x";
    ECS::World world;
    ASSERT_TRUE(Scene::WriteSceneFile(world, scenePath, Scene::SceneWriteOptions{}));
    EXPECT_FALSE(std::filesystem::exists(stale)) << "the temporary file of a writer that died stays";
}

// A copy of the scene that a person named with a date is no temporary file of the engine: a save keeps it.
TEST(SceneIO, ASaveKeepsACopyThatAPersonNamedWithADate)
{
    const TestUtils::ScopedTempDir root(TestUtils::MakeUniqueTempDirectory("SceneIODatedCopy"));
    const auto scenePath = root.Path() / "Camp.scene";
    const auto copy = root.Path() / "Camp.scene.2026-12-26.tmp";
    std::ofstream(copy, std::ios::binary) << "my camp";
    ECS::World world;
    ASSERT_TRUE(Scene::WriteSceneFile(world, scenePath, Scene::SceneWriteOptions{}));
    std::string bytes;
    ASSERT_TRUE(ReadFile(copy, bytes)) << "the save removed the copy";
    EXPECT_EQ(bytes, "my camp");
}

// A save that gets the kept lines of another file writes that file's comments into the target.
TEST(SceneIO, Save_WritesTheCommentsOfTheKeptLinesThatItGets)
{
    const auto source = MakeTempPath("kept_lines_source.scene");
    const auto target = MakeTempPath("kept_lines_target.scene");
    std::error_code ec;
    std::filesystem::remove(target, ec);
    {
        std::ofstream out(source, std::ios::binary | std::ios::trunc);
        out << "[scene name=\"kept_lines_source\" version=1]\n\n; the source's closing comment\n";
    }

    ECS::World world;
    Scene::SceneWriteOptions options{};
    const std::optional<Scene::KeptSceneLines> kept = Scene::ReadKeptSceneLines(source, nullptr);
    ASSERT_TRUE(kept);
    options.keptLines = &*kept;
    ASSERT_TRUE(Scene::WriteSceneFile(world, target, options));
    std::string body;
    ASSERT_TRUE(ReadFile(target, body));
    EXPECT_NE(body.find("; the source's closing comment"), std::string::npos) << body;
    std::filesystem::remove(source, ec);
    std::filesystem::remove(target, ec);
}

TEST(SceneIO, Load_VideoTexture_MigratesLegacyUniformName)
{
    const auto scenePath = MakeTempPath("videotex_legacy.scene");
    const std::string src =
        "[scene name=\"VideoLegacy\" version=1]\n"
        "\n"
        "[entity id=\"video_plane\"]\n"
        "Transform.position = (0, 0, 0)\n"
        "Transform.rotation = (0, 0, 0, 1)\n"
        "Transform.scale = (1, 1, 1)\n"
        "VideoTextureComponent.videoPath = \"videos/clip.mp4\"\n"
        "VideoTextureComponent.uniformName = \"uBaseColor\"\n"
        "VideoTextureComponent.loop = true\n"
        "VideoTextureComponent.playOnStart = true\n"
        "VideoTextureComponent.playbackSpeed = 1\n";
    ASSERT_TRUE(WriteFile(scenePath, src));

    ECS::World world;
    ASSERT_TRUE(Scene::ReadSceneInto(world, scenePath, Scene::SceneReadOptions{}));

    auto h = FindByTag(world, "video_plane");
    ASSERT_TRUE(h.IsValid());
    auto* c = world.GetComponent<Components::VideoTextureComponent>(h);
    ASSERT_NE(c, nullptr);
    // Pre-migration scenes carry "uBaseColor", which resolves to no material
    // texture slot; loading migrates it to the canonical base-color slot name.
    EXPECT_STREQ(c->uniformName, "albedoMap");
    EXPECT_STREQ(c->videoPath, "videos/clip.mp4");
}

// videoPath sits directly before uniformName in the component. A path that
// fills all 512 bytes with no terminator must save as exactly those bytes,
// not run on into the slot name.
TEST(SceneIO, Save_VideoPathWithNoTerminatorWritesOnlyItsOwnBytes)
{
    const auto scenePath = MakeTempPath("videotex_no_terminator.scene");

    ECS::World world;
    const ECS::EntityHandle e = world.CreateEntity();
    ASSERT_TRUE(e.IsValid());
    world.AddComponentImmediate(e, Components::MakeSceneEntityTag("v"));
    Components::VideoTextureComponent video{};
    std::memset(video.videoPath, 'v', sizeof(video.videoPath));
    world.AddComponentImmediate(e, video);

    const std::string fullPath(sizeof(video.videoPath), 'v');
    EXPECT_EQ(world.GetComponent<Components::VideoTextureComponent>(e)->VideoPath(), fullPath);

    ASSERT_TRUE(Scene::WriteSceneFile(world, scenePath, Scene::SceneWriteOptions{}));
    std::string body;
    ASSERT_TRUE(ReadFile(scenePath, body));
    EXPECT_NE(body.find("VideoTextureComponent.videoPath = \"" + fullPath + "\"\n"), std::string::npos) << body;
    EXPECT_EQ(body.find("valbedoMap"), std::string::npos) << body;
}

TEST(SceneIO, Load_AutoNumericEntityId_DoesNotCopyToName)
{
    const auto scenePath = MakeTempPath("autoid.scene");
    const std::string src =
        "[scene name=\"Auto\" version=1]\n"
        "\n"
        "[entity id=\"e_1048576\"]\n"
        "Transform.position = (0, 0, 0)\n"
        "Transform.rotation = (0, 0, 0, 1)\n"
        "Transform.scale = (1, 1, 1)\n";
    ASSERT_TRUE(WriteFile(scenePath, src));

    ECS::World world;
    ASSERT_TRUE(Scene::ReadSceneInto(world, scenePath, Scene::SceneReadOptions{}));

    auto h = FindByTag(world, "e_1048576");
    ASSERT_TRUE(h.IsValid());
    EXPECT_EQ(world.GetComponent<Components::Name>(h), nullptr);
}

// An id that only starts like a generated one is an authored id: with no saved Name, the load copies it into Name.
TEST(SceneIO, Load_IdLikeGeneratedButNotGenerated_CopiesToName)
{
    const auto scenePath = MakeTempPath("autoid_lookalike.scene");
    const std::string src =
        "[scene name=\"Lookalike\" version=1]\n"
        "\n"
        "[entity id=\"e_7_gate\"]\n"
        "Transform.position = (0, 0, 0)\n"
        "\n"
        "[entity id=\"e_7_\"]\n"
        "Transform.position = (0, 0, 0)\n"
        "\n"
        "[entity id=\"e_7_2_3\"]\n"
        "Transform.position = (0, 0, 0)\n";
    ASSERT_TRUE(WriteFile(scenePath, src));

    ECS::World world;
    ASSERT_TRUE(Scene::ReadSceneInto(world, scenePath, Scene::SceneReadOptions{}));

    for (const std::string id : {"e_7_gate", "e_7_", "e_7_2_3"})
    {
        const ECS::EntityHandle h = FindByTag(world, id);
        ASSERT_TRUE(h.IsValid()) << id;
        const auto* name = world.GetComponent<Components::Name>(h);
        ASSERT_NE(name, nullptr) << id;
        EXPECT_EQ(name->View(), id);
    }
}

// The scene id of an entity with no tag and no name is "e_" and its index.
TEST(SceneIO, Save_UntaggedUnnamedEntity_TakesSceneIdFromIndex)
{
    const auto scenePath = MakeTempPath("fallback_id_from_index.scene");

    ECS::World world;
    const ECS::EntityHandle entity = world.CreateEntity();
    ASSERT_TRUE(entity.IsValid());
    world.AddComponentImmediate(entity, Components::Transform{});
    const std::string expectedId = "e_" + std::to_string(entity.Index);

    ASSERT_TRUE(Scene::WriteSceneFile(world, scenePath, Scene::SceneWriteOptions{}));
    std::string saved;
    ASSERT_TRUE(ReadFile(scenePath, saved));
    EXPECT_NE(saved.find("[entity id=\"" + expectedId + "\"]"), std::string::npos) << saved;

    ECS::World reloaded;
    ASSERT_TRUE(Scene::ReadSceneInto(reloaded, scenePath, Scene::SceneReadOptions{}));
    EXPECT_TRUE(FindByTag(reloaded, expectedId).IsValid()) << saved;
}

// A fallback id that collides with a tag gets a suffix (e_5_2). A reload does not copy that generated id into Name.
TEST(SceneIO, Save_FallbackIdCollision_ReloadLeavesNameEmpty)
{
    const auto scenePath = MakeTempPath("fallback_id_collision.scene");

    ECS::World world;
    const ECS::EntityHandle tagged = world.CreateEntity();
    const ECS::EntityHandle untagged = world.CreateEntity();
    world.AddComponentImmediate(tagged, Components::Transform{});
    world.AddComponentImmediate(untagged, Components::Transform{});
    const std::string collidingId = "e_" + std::to_string(untagged.Index);
    world.AddComponentImmediate(tagged, Components::MakeSceneEntityTag(collidingId));
    const std::string suffixedId = collidingId + "_2";

    ASSERT_TRUE(Scene::WriteSceneFile(world, scenePath, Scene::SceneWriteOptions{}));
    std::string saved;
    ASSERT_TRUE(ReadFile(scenePath, saved));
    ASSERT_NE(saved.find("[entity id=\"" + suffixedId + "\"]"), std::string::npos) << saved;

    ECS::World reloaded;
    ASSERT_TRUE(Scene::ReadSceneInto(reloaded, scenePath, Scene::SceneReadOptions{}));
    const ECS::EntityHandle h = FindByTag(reloaded, suffixedId);
    ASSERT_TRUE(h.IsValid()) << saved;
    EXPECT_EQ(reloaded.GetComponent<Components::Name>(h), nullptr) << saved;
}

// A save that assigns no tags writes an untagged entity, prefab instance and subscene instance under the id
// from the index, in the writer's branch that keeps instances and in the branch that flattens them.
TEST(SceneIO, Save_WithoutTagAssignment_UntaggedSectionsTakeSceneIdFromIndex)
{
    const auto dir = std::filesystem::temp_directory_path() / "GameEngine_SceneIOTests";
    const auto prefabPath = MakeTempPath("fallback_id_crate.prefab");
    const auto scenePath = MakeTempPath("fallback_id_sections.scene");
    ASSERT_TRUE(WriteFile(prefabPath, "[prefab version=1]\n"
                                      "[entity id=\"root\"]\n"
                                      "Name.value = \"Crate\"\n"));
    ASSERT_TRUE(WriteFile(scenePath, "[scene name=\"S\" version=1]\n"
                                     "[resource id=\"p\" path=\"fallback_id_crate.prefab\"]\n"
                                     "[prefab id=\"crate\" source=\"p\"]\n"));

    ECS::World world;
    FakeAssetResolver resolver;
    resolver.SetRoot(dir);
    Scene::SceneReadOptions loadOptions{};
    loadOptions.AssetResolver = &resolver;
    ASSERT_TRUE(Scene::ReadSceneInto(world, scenePath, loadOptions));
    const ECS::EntityHandle instance = FindByTag(world, "crate");
    ASSERT_TRUE(instance.IsValid());
    world.RemoveComponentImmediate<Components::SceneEntityTag>(instance);

    const ECS::EntityHandle plain = world.CreateEntity();
    world.AddComponentImmediate(plain, Components::Transform{});
    const ECS::EntityHandle subscene = world.CreateEntity();
    Components::SceneSubsceneInstance marker{};
    const std::string_view source = "fallback_id_chunk.scene";
    std::memcpy(marker.sourcePath, source.data(), source.size());
    world.AddComponentImmediate(subscene, marker);

    Scene::SceneWriteOptions keepInstances{};
    keepInstances.ensureSceneEntityTags = false;
    keepInstances.assetResolver = &resolver;
    const auto keptPath = MakeTempPath("fallback_id_sections_kept.scene");
    const auto keptResult = Scene::WriteSceneFile(world, keptPath, keepInstances);
    ASSERT_TRUE(keptResult) << keptResult.Error->message;
    std::string kept;
    ASSERT_TRUE(ReadFile(keptPath, kept));
    EXPECT_NE(kept.find("[entity id=\"e_" + std::to_string(plain.Index) + "\"]"), std::string::npos) << kept;
    EXPECT_NE(kept.find("[prefab id=\"e_" + std::to_string(instance.Index) + "\""), std::string::npos) << kept;
    EXPECT_NE(kept.find("[subscene id=\"e_" + std::to_string(subscene.Index) + "\""), std::string::npos) << kept;

    Scene::SceneWriteOptions flatten = keepInstances;
    flatten.preservePrefabInstances = false;
    flatten.preserveSubscenes = false;
    const auto flatPath = MakeTempPath("fallback_id_sections_flat.scene");
    const auto flatResult = Scene::WriteSceneFile(world, flatPath, flatten);
    ASSERT_TRUE(flatResult) << flatResult.Error->message;
    std::string flat;
    ASSERT_TRUE(ReadFile(flatPath, flat));
    EXPECT_NE(flat.find("[entity id=\"e_" + std::to_string(plain.Index) + "\"]"), std::string::npos) << flat;
}

TEST(SceneIO, Load_NoAddReflectedComponentFromScene)
{
    const auto scenePath = MakeTempPath("no_add_reflected_component.scene");
    const std::string src =
        "[scene name=\"NoAdd\" version=1]\n"
        "\n"
        "[entity id=\"morph_part\"]\n"
        "MorphTargetWeights.weightCount = 7\n";
    ASSERT_TRUE(WriteFile(scenePath, src));

    ECS::World world;
    ASSERT_TRUE(Scene::ReadSceneInto(world, scenePath, Scene::SceneReadOptions{}));

    auto h = FindByTag(world, "morph_part");
    ASSERT_TRUE(h.IsValid());
    const auto* morph = world.GetComponent<Components::MorphTargetWeights>(h);
    ASSERT_NE(morph, nullptr);
    EXPECT_EQ(morph->weightCount, 7u);
}

TEST(SceneIO, LoadBasicScene_EntitiesAndParenting)
{
    const auto scenePath = MakeTempPath("basic.scene");
    const std::string src =
        "[scene name=\"Basic\" version=1]\n"
        "\n"
        "[entity id=\"root\"]\n"
        "Name.value = \"Root\"\n"
        "Transform.position = (1, 2, 3)\n"
        "\n"
        "[entity id=\"child\" parent=\"root\"]\n"
        "Name.value = \"Child\"\n"
        "Transform.position = (0, 0, 1)\n";
    ASSERT_TRUE(WriteFile(scenePath, src));

    ECS::World world;
    Scene::SceneInstantiateOptions opts{};
    opts.ClearWorldFirst = true;
    ASSERT_TRUE(Scene::ReadSceneInto(world, scenePath, {}, opts));

    auto root = FindByTag(world, "root");
    auto child = FindByTag(world, "child");
    ASSERT_TRUE(root.IsValid());
    ASSERT_TRUE(child.IsValid());

    {
        auto* n = world.GetComponent<Components::Name>(root);
        ASSERT_NE(n, nullptr);
        EXPECT_EQ(n->View(), "Root");
        auto* t = world.GetComponent<Components::Transform>(root);
        ASSERT_NE(t, nullptr);
        auto p = t->GetPosition();
        EXPECT_DOUBLE_EQ(p.X, 1.0);
        EXPECT_DOUBLE_EQ(p.Y, 2.0);
        EXPECT_DOUBLE_EQ(p.Z, 3.0);
    }
    {
        auto* n = world.GetComponent<Components::Name>(child);
        ASSERT_NE(n, nullptr);
        EXPECT_EQ(n->View(), "Child");
        auto* p = world.GetComponent<Components::Parent>(child);
        ASSERT_NE(p, nullptr);
        EXPECT_EQ(p->Entity, root);
    }
}

// The switch state of whichever of the two components the tagged entity carries.
static void ExpectComponentsEnabled(ECS::World& world, const char* tag, bool meshEnabled, bool probeEnabled)
{
    const ECS::EntityHandle e = FindByTag(world, tag);
    ASSERT_TRUE(e.IsValid()) << tag;
    const ECS::Entity entity(&world, e);
    if (world.HasComponent<Components::MeshRenderer>(e))
    {
        EXPECT_EQ(entity.IsEnabled<Components::MeshRenderer>(), meshEnabled) << tag;
    }
    if (world.HasComponent<Components::ReflectionProbe>(e))
    {
        EXPECT_EQ(entity.IsEnabled<Components::ReflectionProbe>(), probeEnabled) << tag;
    }
}

// The switch line reads case-insensitively ("MeshRenderer.enabled", "ReflectionProbe.Enabled")
// and "= true" leaves the component on. The writer emits the line only for a component that is
// off.
TEST(SceneIO, SaveThenLoad_ComponentSwitchLinesReadEitherSpellingAndSaveOnlyOff)
{
    const auto scenePath = MakeTempPath("component_enabled.scene");
    const std::string src =
        "[scene name=\"ComponentEnabled\" version=1]\n"
        "\n"
        "[entity id=\"meshOff\"]\n"
        "MeshRenderer.enabled = false\n"
        "\n"
        "[entity id=\"meshOn\"]\n"
        "MeshRenderer.enabled = true\n"
        "\n"
        "[entity id=\"probeOff\"]\n"
        "ReflectionProbe.Enabled = false\n"
        "\n"
        "[entity id=\"probeOn\"]\n"
        "ReflectionProbe.CaptureResolution = 128\n";
    ASSERT_TRUE(WriteFile(scenePath, src));

    ECS::World w1;
    const auto readResult = Scene::ReadSceneInto(w1, scenePath, Scene::SceneReadOptions{});
    ASSERT_TRUE(readResult)
        << readResult.Error->message;

    ExpectComponentsEnabled(w1, "meshOff", false, true);
    ExpectComponentsEnabled(w1, "meshOn", true, true);
    ExpectComponentsEnabled(w1, "probeOff", true, false);
    ExpectComponentsEnabled(w1, "probeOn", true, true);
    EXPECT_EQ(w1.Query<ECS::Read<Components::MeshRenderer>>().Count(), 1u)
        << "the switched-off renderer is not visited";

    ASSERT_TRUE(Scene::WriteSceneFile(w1, scenePath, Scene::SceneWriteOptions{}));
    std::string saved;
    ASSERT_TRUE(ReadFile(scenePath, saved));
    EXPECT_NE(saved.find("MeshRenderer.enabled = false"), std::string::npos) << saved;
    EXPECT_NE(saved.find("ReflectionProbe.enabled = false"), std::string::npos) << saved;
    EXPECT_EQ(saved.find("MeshRenderer.enabled = true"), std::string::npos)
        << "a component that is on writes no switch line\n" << saved;
    EXPECT_EQ(saved.find("ReflectionProbe.enabled = true"), std::string::npos) << saved;
    EXPECT_EQ(saved.find("ComponentDisabled"), std::string::npos)
        << "the switch is written as the component's own line, never as a component of its own\n" << saved;

    ECS::World w2;
    const auto readResult2 = Scene::ReadSceneInto(w2, scenePath, Scene::SceneReadOptions{});
    ASSERT_TRUE(readResult2)
        << readResult2.Error->message;
    ExpectComponentsEnabled(w2, "meshOff", false, true);
    ExpectComponentsEnabled(w2, "meshOn", true, true);
    ExpectComponentsEnabled(w2, "probeOff", true, false);
    ExpectComponentsEnabled(w2, "probeOn", true, true);
}

// A save writes a component's switch line just before the first line of that component.
TEST(SceneIO, TheSwitchLineGoesBeforeTheFirstLineOfItsComponent)
{
    const auto scenePath = MakeTempPath("switch_line_place.scene");
    ASSERT_TRUE(WriteFile(scenePath, "[scene name=\"SwitchLinePlace\" version=1]\n"
                                     "\n"
                                     "[entity id=\"lamp\"]\n"
                                     "Transform.position = (1, 2, 3)\n"
                                     "Light.intensity = 2\n"
                                     "Light.enabled = false\n"));
    ECS::World world;
    const auto readResult = Scene::ReadSceneInto(world, scenePath, Scene::SceneReadOptions{});
    ASSERT_TRUE(readResult) << readResult.Error->message;

    ASSERT_TRUE(Scene::WriteSceneFile(world, scenePath, Scene::SceneWriteOptions{}));
    std::string saved;
    ASSERT_TRUE(ReadFile(scenePath, saved));
    constexpr std::string_view kSwitchLine = "Light.enabled = false\n";
    const std::size_t at = saved.find(kSwitchLine);
    ASSERT_NE(at, std::string::npos) << saved;
    EXPECT_EQ(saved.find("Light.", at + kSwitchLine.size()), at + kSwitchLine.size()) << saved;
    EXPECT_EQ(saved.find("Light."), at) << saved;
}

namespace
{
// A schema that writes one line, "<linePrefix>.value = 1", for its component. The prefix can differ from the token
// in letter case, as the lines of a schema from outside the engine can.
class SwitchLineProbeSchema final : public Scene::ISceneComponentSchema
{
  public:
    SwitchLineProbeSchema(ECS::ComponentTypeId typeId, std::string token, std::string linePrefix)
        : m_TypeId(typeId), m_Token(std::move(token)), m_LinePrefix(std::move(linePrefix))
    {
    }

    std::string_view GetComponentName() const override { return m_Token; }
    ECS::ComponentTypeId GetOwnedComponentType() const override { return m_TypeId; }

    void Serialize(const ECS::World& world, ECS::EntityHandle entity, const Scene::SceneWriteContext&,
                   std::vector<std::string>& outLines) const override
    {
        if (world.HasComponent(entity, m_TypeId))
            outLines.push_back(m_LinePrefix + ".value = 1");
    }

    // The component has no field a scene line sets.
    bool ApplyProperty(ECS::World&, ECS::EntityHandle, const Scene::SceneReadContext& ctx, std::string_view property,
                       std::string_view, std::string* outError) const override
    {
        return Scene::ReportUnknownField(ctx, GetComponentName(), property, outError);
    }

  private:
    ECS::ComponentTypeId m_TypeId = 0;
    std::string m_Token;
    std::string m_LinePrefix;
};

// Joins the switch line probes to the registries that a save reads. The registries are process-wide.
bool JoinSwitchLineProbes()
{
    const ECS::ComponentTypeId probeType = ECS::GetComponentTypeId<SwitchLineProbe>();
    ECS::ComponentFieldRegistry::Register(probeType, ECS::Reflection<SwitchLineProbe>::Fields,
                                          ECS::ComponentTypeName<SwitchLineProbe>());
    ECS::ComponentRegistry::RegisterComponent<SwitchLineProbe>(std::string(ECS::ComponentTypeName<SwitchLineProbe>()));
    ECS::ComponentRegistry::RegisterComponent<SwitchLineCaseProbe>(
        std::string(ECS::ComponentTypeName<SwitchLineCaseProbe>()));
    Scene::SceneSchemaRegistry::Register(std::make_unique<SwitchLineProbeSchema>(
        ECS::GetComponentTypeId<SwitchLineProbeTail>(), "SwitchLineProbeTail", "SwitchLineProbeTail"));
    Scene::SceneSchemaRegistry::Register(std::make_unique<SwitchLineProbeSchema>(
        ECS::GetComponentTypeId<SwitchLineCaseProbe>(), "SwitchLineCaseProbe", "SWITCHLINECASEPROBE"));
    return true;
}

void EnsureSwitchLineProbesJoined()
{
    static const bool joined = JoinSwitchLineProbes();
    ASSERT_TRUE(joined);
}

// The text that a save of `world` writes.
std::string SavedSceneText(ECS::World& world, const char* fileName)
{
    const auto scenePath = MakeTempPath(fileName);
    EXPECT_TRUE(Scene::WriteSceneFile(world, scenePath, Scene::SceneWriteOptions{}));
    std::string saved;
    EXPECT_TRUE(ReadFile(scenePath, saved));
    return saved;
}
} // namespace

// The switch line goes before its own component's first line, not before an earlier line of a component whose token
// starts with its token.
TEST(SceneIO, TheSwitchLineSkipsALineOfALongerTokenThatStartsWithItsToken)
{
    EnsureSwitchLineProbesJoined();
    ECS::World world;
    const ECS::EntityHandle entity = world.CreateEntity();
    world.AddComponentImmediate(entity, Components::MakeSceneEntityTag("pair"));
    world.AddComponentImmediate(entity, SwitchLineProbeTail{});
    world.AddComponentImmediate(entity, SwitchLineProbe{5});
    ASSERT_TRUE(world.SetComponentEnabledImmediate(entity, ECS::GetComponentTypeId<SwitchLineProbe>(), false));

    const std::string saved = SavedSceneText(world, "switch_line_token_prefix.scene");
    const std::size_t longerLine = saved.find("SwitchLineProbeTail.value = 1\n");
    const std::size_t ownLine = saved.find("SwitchLineProbe.Value = 5\n");
    ASSERT_NE(longerLine, std::string::npos) << saved;
    ASSERT_NE(ownLine, std::string::npos) << saved;
    ASSERT_LT(longerLine, ownLine) << "the line of the longer token must come first\n" << saved;
    constexpr std::string_view kSwitchLine = "SwitchLineProbe.enabled = false\n";
    EXPECT_EQ(saved.find(kSwitchLine), ownLine - kSwitchLine.size()) << saved;
}

// The switch line goes before its component's first line also when the schema writes its lines in another letter
// case than its token, as the reader accepts.
TEST(SceneIO, TheSwitchLineFindsLinesWrittenInAnotherLetterCase)
{
    EnsureSwitchLineProbesJoined();
    ECS::World world;
    const ECS::EntityHandle entity = world.CreateEntity();
    world.AddComponentImmediate(entity, Components::MakeSceneEntityTag("case"));
    world.AddComponentImmediate(entity, SwitchLineCaseProbe{});
    ASSERT_TRUE(world.SetComponentEnabledImmediate(entity, ECS::GetComponentTypeId<SwitchLineCaseProbe>(), false));

    const std::string saved = SavedSceneText(world, "switch_line_letter_case.scene");
    const std::size_t ownLine = saved.find("SWITCHLINECASEPROBE.value = 1\n");
    ASSERT_NE(ownLine, std::string::npos) << saved;
    constexpr std::string_view kSwitchLine = "SwitchLineCaseProbe.enabled = false\n";
    EXPECT_EQ(saved.find(kSwitchLine), ownLine - kSwitchLine.size()) << saved;
}

namespace
{
Components::Name MakeName(std::string_view text)
{
    Components::Name name{};
    std::snprintf(name.value, sizeof(name.value), "%.*s", static_cast<int>(text.size()), text.data());
    return name;
}

// Whether a token names one of the types the save machinery treats as scene structure rather
// than as a component of an entity: a subscene or prefab instance root becomes its own file
// section, and Name is the entity's own label the probes below are found by.
bool IsStructuralToken(std::string_view token)
{
    return token == "SceneSubsceneInstance" || token == "PrefabInstance" || token == "Name";
}

struct SwitchProbe
{
    std::string Token;
    ECS::ComponentTypeId TypeId = 0;
};

// Adds one entity named after the token, carrying a default component of the type, switched
// off. A type that does not switch through its tag, or is scene structure, adds nothing; one
// that neither its schema nor the component factory default-constructs goes to `notCreatable`.
void AddSwitchedOffProbe(ECS::World& world, std::string_view tokenView, ECS::ComponentTypeId typeId,
                         const Scene::ISceneComponentSchema* schema, std::vector<SwitchProbe>& probes,
                         std::vector<std::string>& notCreatable)
{
    const std::string token(tokenView);
    if (IsStructuralToken(token) || !ECS::ComponentRegistry::SwitchesThroughDisabledTag(typeId))
        return;
    const ECS::EntityHandle e = world.CreateEntity();
    world.AddComponentImmediate(e, MakeName(token));
    std::string err;
    const bool created =
        (schema && schema->AddDefault(world, e, &err)) || ECS::ComponentFactory::Create(world, e, typeId);
    if (!created)
    {
        notCreatable.push_back(token);
        world.DestroyEntityImmediate(e);
        return;
    }
    ASSERT_TRUE(world.SetComponentEnabledImmediate(e, typeId, false)) << token;
    probes.push_back({token, typeId});
}
} // namespace

// Every component that switches through its ECS::ComponentDisabled tag
// (ComponentRegistry::SwitchesThroughDisabledTag) keeps a switch-off across save and load,
// whatever writes it: the scene writer emits "Token.enabled = false" for a switched-off component
// of any type and the loader applies it after the block, so no hand-written schema has to know
// about the switch. One entity per registered type, default-constructed through its schema or
// the component factory, all switched off, saved once and loaded once. A type that keeps its own
// Enabled field (a terrain effect) is not in the set: its field is its own line.
TEST(SceneIO, EverySwitchableComponentKeepsItsSwitchOffAcrossSaveAndLoad)
{
    ECS::World w1;
    std::vector<SwitchProbe> probes;
    std::vector<std::string> notCreatable;
    for (const Scene::ISceneComponentSchema* schema : Scene::SceneSchemaRegistry::GetAllSorted())
        AddSwitchedOffProbe(w1, schema->GetComponentName(),
                            schema->GetOwnedComponentType(), schema, probes,
                            notCreatable);
    for (const ECS::ComponentTypeId typeId : ECS::ComponentFactory::DefaultByteTypes())
        if (const Scene::ISceneComponentSchema* fallback =
                Scene::SceneSchemaRegistry::ReflectionSchemaForUnhandledType(typeId))
            AddSwitchedOffProbe(w1, fallback->GetComponentName(), typeId, nullptr, probes, notCreatable);
    ASSERT_FALSE(probes.empty());

    // The known red cases and their controls are in the set, so a broken enumeration cannot
    // pass silently; a terrain effect keeps its own field and is not.
    const auto covered = [&](std::string_view token) {
        return std::any_of(probes.begin(), probes.end(), [&](const SwitchProbe& p) { return p.Token == token; });
    };
    for (const char* seed : {"AmbientLight", "LODGroup", "Light", "ReflectionProbe", "MeshRenderer", "PhysicsBody"})
        EXPECT_TRUE(covered(seed)) << seed;
    EXPECT_FALSE(covered("TerrainFlattenEffect"));
    EXPECT_FALSE(ECS::ComponentRegistry::SwitchesThroughDisabledTag(
        ECS::GetComponentTypeId<Components::TerrainFlattenEffect>()));
    for (const std::string& token : notCreatable)
        std::printf("[SceneIO] no schema or factory default-constructs %s; it is not round-tripped here\n",
                    token.c_str());

    const auto scenePath = MakeTempPath("every_switch_off.scene");
    const auto writeResult = Scene::WriteSceneFile(w1, scenePath, Scene::SceneWriteOptions{});
    ASSERT_TRUE(writeResult) << writeResult.Error->message;
    std::string saved;
    ASSERT_TRUE(ReadFile(scenePath, saved));
    EXPECT_EQ(saved.find("ComponentDisabled"), std::string::npos)
        << "the switch is the component's own line, never a component of its own";
    for (const SwitchProbe& p : probes)
        EXPECT_NE(saved.find(p.Token + ".enabled = false"), std::string::npos) << p.Token << " wrote no switch line";

    ECS::World w2;
    const auto readResult = Scene::ReadSceneInto(w2, scenePath, Scene::SceneReadOptions{});
    ASSERT_TRUE(readResult)
        << readResult.Error->message;
    std::unordered_map<std::string, ECS::EntityHandle> byName;
    auto names = w2.Query<ECS::Read<Components::Name>>();
    names.IncludeDisabled();
    names.Each([&](ECS::EntityHandle h, const Components::Name& name) { byName[std::string(name.value)] = h; });
    for (const SwitchProbe& p : probes)
    {
        const auto it = byName.find(p.Token);
        ASSERT_NE(it, byName.end()) << p.Token;
        EXPECT_TRUE(w2.HasComponent(it->second, p.TypeId)) << p.Token << " did not load";
        EXPECT_FALSE(w2.IsComponentEnabled(it->second, p.TypeId)) << p.Token << " lost its switch-off";
    }
}

TEST(SceneIO, SaveThenLoad_OceanPresetFieldIdentities)
{
    const auto scenePath = MakeTempPath("ocean_preset_fields.scene");
    ECS::World originalWorld;
    const auto entity = originalWorld.CreateEntity();
    originalWorld.AddComponentImmediate(entity, Components::MakeSceneEntityTag("ocean"));
    Components::OceanPresetBinding binding{};
    binding.Overrides[0].FieldIdentifier = HashStringId("Surface.FoamRoughness");
    binding.Overrides[2].FieldIdentifier = HashStringId("Renderer.GravityMultiplier");
    binding.Overrides[511].FieldIdentifier = HashStringId("Spectrum.Multiplier");
    originalWorld.AddComponentImmediate(entity, binding);
    ASSERT_TRUE(Scene::WriteSceneFile(originalWorld, scenePath, Scene::SceneWriteOptions{}));

    ECS::World loadedWorld;
    ASSERT_TRUE(Scene::ReadSceneInto(loadedWorld, scenePath,
                                     Scene::SceneReadOptions{}));
    const auto loadedEntity = FindByTag(loadedWorld, "ocean");
    ASSERT_TRUE(loadedEntity.IsValid());
    const auto* loaded = loadedWorld.GetComponent<Components::OceanPresetBinding>(loadedEntity);
    ASSERT_NE(loaded, nullptr);
    for (size_t index = 0; index < std::size(binding.Overrides); ++index)
        EXPECT_EQ(loaded->Overrides[index].FieldIdentifier, binding.Overrides[index].FieldIdentifier);
}

// A ground streaming source is authored data: its radius survives a save and a load.
TEST(SceneIO, SaveThenLoad_GroundStreamingSourceRadius)
{
    const auto scenePath = MakeTempPath("ground_streaming_source.scene");
    ECS::World originalWorld;
    const auto entity = originalWorld.CreateEntity();
    originalWorld.AddComponentImmediate(entity, Components::MakeSceneEntityTag("spawn"));
    originalWorld.AddComponentImmediate(entity, Components::GroundStreamingSource{50.0f});
    ASSERT_TRUE(Scene::WriteSceneFile(originalWorld, scenePath, Scene::SceneWriteOptions{}));

    ECS::World loadedWorld;
    ASSERT_TRUE(Scene::ReadSceneInto(loadedWorld, scenePath, Scene::SceneReadOptions{}));
    const auto loadedEntity = FindByTag(loadedWorld, "spawn");
    ASSERT_TRUE(loadedEntity.IsValid());
    const auto* loaded = loadedWorld.GetComponent<Components::GroundStreamingSource>(loadedEntity);
    ASSERT_NE(loaded, nullptr) << "the scene did not keep the source";
    EXPECT_EQ(loaded->Radius, 50.0f);
}

// A bone socket saves and loads every authored field; its status is derived each session and is not saved.
TEST(SceneIO, SaveThenLoad_BoneSocketKeepsItsFieldsAndNotItsStatus)
{
    const auto scenePath = MakeTempPath("bone_socket.scene");
    ECS::World originalWorld;
    const auto entity = originalWorld.CreateEntity();
    originalWorld.AddComponentImmediate(entity, Components::MakeSceneEntityTag("hand"));
    Components::BoneSocket socket{};
    socket.HumanBone = Animation::HumanBone::RightHand;
    socket.SetBoneName("hand_r");
    socket.PositionOffset = {0.05f, -0.02f, 0.1f};
    socket.RotationOffset = Mathematics::Quaternion::FromAxisAngle({0.0f, 1.0f, 0.0f}, 0.5f);
    socket.InheritBoneScale = true;
    originalWorld.AddComponentImmediate(entity, socket);
    originalWorld.AddComponentImmediate(entity, Components::BoneSocketStatus{Components::BoneSocketState::Attached});
    const auto writeResult = Scene::WriteSceneFile(originalWorld, scenePath, Scene::SceneWriteOptions{});
    ASSERT_TRUE(writeResult) << writeResult.Error->message;

    std::string saved;
    ASSERT_TRUE(ReadFile(scenePath, saved));
    EXPECT_NE(saved.find("BoneSocket.BoneName"), std::string::npos);
    EXPECT_EQ(saved.find("BoneSocketStatus"), std::string::npos) << "the derived status was saved";

    ECS::World loadedWorld;
    const auto readResult = Scene::ReadSceneInto(loadedWorld, scenePath, Scene::SceneReadOptions{});
    ASSERT_TRUE(readResult) << readResult.Error->message;
    const auto loadedEntity = FindByTag(loadedWorld, "hand");
    ASSERT_TRUE(loadedEntity.IsValid());
    const auto* loaded = loadedWorld.GetComponent<Components::BoneSocket>(loadedEntity);
    ASSERT_NE(loaded, nullptr) << "the scene did not keep the socket";
    EXPECT_EQ(loaded->HumanBone, Animation::HumanBone::RightHand);
    EXPECT_EQ(loaded->BoneNameView(), "hand_r");
    EXPECT_FLOAT_EQ(loaded->PositionOffset.x, 0.05f);
    EXPECT_FLOAT_EQ(loaded->PositionOffset.y, -0.02f);
    EXPECT_FLOAT_EQ(loaded->PositionOffset.z, 0.1f);
    EXPECT_NEAR(loaded->RotationOffset.GetGLM().w, socket.RotationOffset.GetGLM().w, 1e-6f);
    EXPECT_NEAR(loaded->RotationOffset.GetGLM().y, socket.RotationOffset.GetGLM().y, 1e-6f);
    EXPECT_TRUE(loaded->InheritBoneScale);
    const auto* status = loadedWorld.GetComponent<Components::BoneSocketStatus>(loadedEntity);
    ASSERT_NE(status, nullptr) << "a socket holds its status from creation";
    EXPECT_EQ(status->State, Components::BoneSocketState::Pending) << "the status starts again in each session";
}

// The ocean's shallow clarity window saves and loads as authored values, and a
// scene written without the two lines loads the defaults the shader used as
// literals (8 m of path, floor 0.22).
TEST(SceneIO, SaveThenLoad_OceanShallowClarityWindow)
{
    const auto scenePath = MakeTempPath("ocean_shallow_clarity.scene");
    ECS::World originalWorld;
    const auto entity = originalWorld.CreateEntity();
    originalWorld.AddComponentImmediate(entity, Components::MakeSceneEntityTag("ocean"));
    Components::OceanSurface surface{};
    surface.ShallowClarityDistance = 2.5f;
    surface.ShallowClarityFloor = 0.05f;
    originalWorld.AddComponentImmediate(entity, surface);
    const auto writeResult = Scene::WriteSceneFile(originalWorld, scenePath, Scene::SceneWriteOptions{});
    ASSERT_TRUE(writeResult)
        << writeResult.Error->message;

    std::string saved;
    ASSERT_TRUE(ReadFile(scenePath, saved));
    EXPECT_NE(saved.find("OceanSurface.ShallowClarityDistance"), std::string::npos);
    EXPECT_NE(saved.find("OceanSurface.ShallowClarityFloor"), std::string::npos);

    ECS::World loadedWorld;
    const auto readResult = Scene::ReadSceneInto(loadedWorld, scenePath,
                                     Scene::SceneReadOptions{});
    ASSERT_TRUE(readResult)
        << readResult.Error->message;
    const auto loadedEntity = FindByTag(loadedWorld, "ocean");
    ASSERT_TRUE(loadedEntity.IsValid());
    const auto* loaded = loadedWorld.GetComponent<Components::OceanSurface>(loadedEntity);
    ASSERT_NE(loaded, nullptr);
    EXPECT_FLOAT_EQ(loaded->ShallowClarityDistance, 2.5f);
    EXPECT_FLOAT_EQ(loaded->ShallowClarityFloor, 0.05f);

    std::istringstream lines(saved);
    std::string withoutWindow;
    for (std::string line; std::getline(lines, line);)
    {
        if (line.find("ShallowClarity") == std::string::npos)
            withoutWindow += line + "\n";
    }
    const auto unauthoredPath = MakeTempPath("ocean_shallow_clarity_unauthored.scene");
    ASSERT_TRUE(WriteFile(unauthoredPath, withoutWindow));
    ECS::World unauthoredWorld;
    const auto readResult2 = Scene::ReadSceneInto(unauthoredWorld, unauthoredPath,
                                     Scene::SceneReadOptions{});
    ASSERT_TRUE(readResult2)
        << readResult2.Error->message;
    const auto unauthoredEntity = FindByTag(unauthoredWorld, "ocean");
    ASSERT_TRUE(unauthoredEntity.IsValid());
    const auto* unauthored = unauthoredWorld.GetComponent<Components::OceanSurface>(unauthoredEntity);
    ASSERT_NE(unauthored, nullptr);
    EXPECT_FLOAT_EQ(unauthored->ShallowClarityDistance, 8.0f);
    EXPECT_FLOAT_EQ(unauthored->ShallowClarityFloor, 0.22f);
}

TEST(SceneIO, SaveThenLoad_RoundTripCoreComponents)
{
    const auto scenePath = MakeTempPath("roundtrip.scene");

    ECS::World w1;
    const ECS::EntityHandle root = w1.CreateEntity();
    const ECS::EntityHandle child = w1.CreateEntity();
    ASSERT_TRUE(root.IsValid());
    ASSERT_TRUE(child.IsValid());

    w1.AddComponentImmediate(root, Components::MakeSceneEntityTag("root"));
    w1.AddComponentImmediate(child, Components::MakeSceneEntityTag("child"));

    Components::Name rn{};
    std::memset(rn.value, 0, sizeof(rn.value));
    std::memcpy(rn.value, "Root", 4);
    w1.AddComponentImmediate(root, rn);

    Components::Parent cp{};
    cp.Entity = root;
    w1.AddComponentImmediate(child, cp);

    Components::Transform rt = Components::Transform::FromTRS(
        Mathematics::WorldPosition{3.0, 4.0, 5.0},
        Mathematics::Quaternion{},
        Mathematics::Vector3{1, 1, 1});
    w1.AddComponentImmediate(root, rt);

    Scene::SceneWriteOptions so{};
    ASSERT_TRUE(Scene::WriteSceneFile(w1, scenePath, so));

    ECS::World w2;
    ASSERT_TRUE(Scene::ReadSceneInto(w2, scenePath, Scene::SceneReadOptions{}));

    auto r2 = FindByTag(w2, "root");
    auto c2 = FindByTag(w2, "child");
    ASSERT_TRUE(r2.IsValid());
    ASSERT_TRUE(c2.IsValid());

    auto* p2 = w2.GetComponent<Components::Parent>(c2);
    ASSERT_NE(p2, nullptr);
    EXPECT_EQ(p2->Entity, r2);
}

// The scene text keeps the position's doubles: an entity at 300 km reloads at the same bits, where a
// float would move it by up to 15.6 mm.
TEST(SceneIO, SaveThenLoad_FarPositionRoundTripsExactly)
{
    const auto scenePath = MakeTempPath("far-position.scene");
    const Mathematics::WorldPosition far{300132.0001, -1200.0003, -299876.5432};

    ECS::World w1;
    const ECS::EntityHandle e = w1.CreateEntity();
    w1.AddComponentImmediate(e, Components::MakeSceneEntityTag("far"));
    w1.AddComponentImmediate(e, Components::Transform::FromTRS(far, Mathematics::Quaternion{}, Mathematics::Vector3{1, 1, 1}));
    ASSERT_TRUE(Scene::WriteSceneFile(w1, scenePath, Scene::SceneWriteOptions{}));

    ECS::World w2;
    ASSERT_TRUE(Scene::ReadSceneInto(w2, scenePath, Scene::SceneReadOptions{}));
    const auto* t = w2.GetComponent<Components::Transform>(FindByTag(w2, "far"));
    ASSERT_NE(t, nullptr);
    EXPECT_EQ(0, std::memcmp(&t->Position, &far, sizeof(far)))
        << std::format("({}, {}, {})", t->Position.X, t->Position.Y, t->Position.Z);
}

// The size of an obstacle loads back at the same bits: six digits are not enough for each float.
TEST(SceneIO, SaveThenLoad_NavigationObstacleKeepsItsSizeExactly)
{
    const auto scenePath = MakeTempPath("navigation-obstacle.scene");
    const Components::NavigationObstacle authored{1234.5678f, 0.12345678f, true};
    ECS::World w1;
    const ECS::EntityHandle rock = w1.CreateEntity();
    w1.AddComponentImmediate(rock, Components::MakeSceneEntityTag("rock"));
    w1.AddComponentImmediate(rock, authored);
    ASSERT_TRUE(Scene::WriteSceneFile(w1, scenePath, Scene::SceneWriteOptions{}));

    ECS::World w2;
    ASSERT_TRUE(Scene::ReadSceneInto(w2, scenePath, Scene::SceneReadOptions{}));
    const auto* loaded = w2.GetComponent<Components::NavigationObstacle>(FindByTag(w2, "rock"));
    ASSERT_NE(loaded, nullptr);
    EXPECT_EQ(loaded->Radius, authored.Radius);
    EXPECT_EQ(loaded->Height, authored.Height);
}

// A navigation agent saves the surface it walks as the surface entity's scene id and loads it back as
// that entity in the loaded world.
TEST(SceneIO, SaveThenLoad_NavigationAgentSurfaceIsAnEntityReference)
{
    const auto scenePath = MakeTempPath("navigation-agent.scene");

    ECS::World w1;
    const ECS::EntityHandle surface = w1.CreateEntity();
    const ECS::EntityHandle agent = w1.CreateEntity();
    w1.AddComponentImmediate(surface, Components::MakeSceneEntityTag("ground"));
    w1.AddComponentImmediate(agent, Components::MakeSceneEntityTag("unit"));
    w1.AddComponentImmediate(surface, Components::NavigationSurface{});
    Components::NavigationAgent authored{};
    authored.Surface = surface;
    authored.Speed = 5.0f;
    w1.AddComponentImmediate(agent, authored);

    ASSERT_TRUE(Scene::WriteSceneFile(w1, scenePath, Scene::SceneWriteOptions{}));

    ECS::World w2;
    ASSERT_TRUE(Scene::ReadSceneInto(w2, scenePath, Scene::SceneReadOptions{}));
    const ECS::EntityHandle loadedSurface = FindByTag(w2, "ground");
    const ECS::EntityHandle loadedAgent = FindByTag(w2, "unit");
    ASSERT_TRUE(loadedSurface.IsValid());
    ASSERT_TRUE(loadedAgent.IsValid());
    const auto* loaded = w2.GetComponent<Components::NavigationAgent>(loadedAgent);
    ASSERT_NE(loaded, nullptr);
    EXPECT_EQ(loaded->Surface, loadedSurface);
    EXPECT_FLOAT_EQ(loaded->Speed, 5.0f);
}

namespace
{
// A Transform stores a float basis: a save decomposes it and a load composes it again. A float
// basis cannot carry the low bits of a small quaternion component, so scale may settle within an
// ulp and each rotation component within 2^-23 of an earlier save, but must not walk further.
constexpr float kRoundTripScaleUlps = 2.0f;
constexpr float kRoundTripRotationBound = 0x1p-23f;

float UlpOf(float value)
{
    const float magnitude = std::fabs(value);
    return std::nextafter(magnitude, std::numeric_limits<float>::infinity()) - magnitude;
}

void ExpectSameTransformWithinRoundTripBound(const Components::Transform& actual,
                                             const Components::Transform& expected)
{
    EXPECT_EQ(actual.Position.X, expected.Position.X);
    EXPECT_EQ(actual.Position.Y, expected.Position.Y);
    EXPECT_EQ(actual.Position.Z, expected.Position.Z);

    const Mathematics::Vector3 actualScale = actual.GetScale();
    const Mathematics::Vector3 expectedScale = expected.GetScale();
    EXPECT_NEAR(actualScale.x, expectedScale.x, kRoundTripScaleUlps * UlpOf(expectedScale.x));
    EXPECT_NEAR(actualScale.y, expectedScale.y, kRoundTripScaleUlps * UlpOf(expectedScale.y));
    EXPECT_NEAR(actualScale.z, expectedScale.z, kRoundTripScaleUlps * UlpOf(expectedScale.z));

    // Componentwise, sign included: q and -q are the same rotation, but a save that flips the sign
    // rewrites every rotation line.
    const auto a = actual.GetRotation().GetGLM();
    const auto e = expected.GetRotation().GetGLM();
    EXPECT_NEAR(a.x, e.x, kRoundTripRotationBound);
    EXPECT_NEAR(a.y, e.y, kRoundTripRotationBound);
    EXPECT_NEAR(a.z, e.z, kRoundTripRotationBound);
    EXPECT_NEAR(a.w, e.w, kRoundTripRotationBound);
}
} // namespace

// Saving a loaded scene again must reproduce the first save. Both poses have a non-uniform scale. The
// first has a rotation near a half-turn, where a decomposition that is not the inverse of the
// composition moves the scale furthest from one cycle to the next. The second leaves the bound when
// only the composition evaluates in double and the decomposition stays in float.
TEST(SceneIO, SaveThenLoad_RepeatedRoundTripsKeepNonUnitScaleAndRotation)
{
    struct Pose
    {
        Mathematics::Vector3 position;
        Mathematics::Quaternion rotation; // (w, x, y, z)
        Mathematics::Vector3 scale;
    };
    const Pose poses[] = {
        {{-99.48147f, -50.564533f, -21.628498f},
         {-0.50013775f, -0.4000374f, -0.5477298f, 0.5383534f},
         {1.383391f, 17.767937f, 13.4303055f}},
        {{77.1688614f, 8.67422867f, -90.5138245f},
         {0.267857671f, -0.593588769f, 0.57331115f, -0.497211158f},
         {5.69263887f, 19.9550362f, 7.46109962f}},
    };

    for (size_t poseIndex = 0; poseIndex < std::size(poses); ++poseIndex)
    {
        SCOPED_TRACE(testing::Message() << "pose " << poseIndex);
        const Pose& pose = poses[poseIndex];
        const auto scenePath = MakeTempPath("roundtrip_transform.scene");
        {
            ECS::World authored;
            const ECS::EntityHandle e = authored.CreateEntity();
            ASSERT_TRUE(e.IsValid());
            authored.AddComponentImmediate(e, Components::MakeSceneEntityTag("posed"));
            authored.AddComponentImmediate(
                e, Components::Transform::FromTRS(Mathematics::WorldPosition::FromVector3(pose.position),
                                                  pose.rotation, pose.scale));
            ASSERT_TRUE(Scene::WriteSceneFile(authored, scenePath, Scene::SceneWriteOptions{}));
        }

        constexpr int kTrips = 100;
        Components::Transform firstLoad{};
        for (int trip = 1; trip <= kTrips; ++trip)
        {
            SCOPED_TRACE(trip);
            ECS::World world;
            ASSERT_TRUE(Scene::ReadSceneInto(world, scenePath, Scene::SceneReadOptions{}));
            const auto e = FindByTag(world, "posed");
            ASSERT_TRUE(e.IsValid());
            const auto* loaded = world.GetComponent<Components::Transform>(e);
            ASSERT_NE(loaded, nullptr);
            if (trip == 1)
                firstLoad = *loaded;
            else
                ExpectSameTransformWithinRoundTripBound(*loaded, firstLoad);
            ASSERT_TRUE(Scene::WriteSceneFile(world, scenePath, Scene::SceneWriteOptions{}));
        }
    }
}

// An authored rotation that is not unit length is a rotation by q / |q|: its norm must not leak into
// the scale. The quaternion below is the unit quaternion (-0.4000374, -0.5477298, 0.5383534,
// -0.50013775) scaled by 1.0513.
TEST(SceneIO, Load_NonUnitQuaternionRotatesWithoutScaling)
{
    const auto scenePath = MakeTempPath("non_unit_quaternion.scene");
    const std::string src =
        "[scene name=\"NonUnitQuaternion\" version=1]\n"
        "\n"
        "[entity id=\"posed\"]\n"
        "Transform.position = (-99.48147, -50.564533, -21.628498)\n"
        "Transform.rotation = (-0.42055935, -0.5758284, 0.56597096, -0.52579486)\n"
        "Transform.scale = (1.383391, 17.767937, 13.4303055)\n";
    ASSERT_TRUE(WriteFile(scenePath, src));

    ECS::World world;
    ASSERT_TRUE(Scene::ReadSceneInto(world, scenePath, Scene::SceneReadOptions{}));
    const auto e = FindByTag(world, "posed");
    ASSERT_TRUE(e.IsValid());
    const auto* loaded = world.GetComponent<Components::Transform>(e);
    ASSERT_NE(loaded, nullptr);

    const Components::Transform unit = Components::Transform::FromTRS(
        Mathematics::WorldPosition{-99.48147, -50.564533, -21.628498},
        Mathematics::Quaternion{-0.50013775f, -0.4000374f, -0.5477298f, 0.5383534f},
        Mathematics::Vector3{1.383391f, 17.767937f, 13.4303055f});
    ExpectSameTransformWithinRoundTripBound(*loaded, unit);
}

namespace
{
// The load-report message of a line of the second basis form in a Transform block.
constexpr const char* kBothBasisFormsMessage =
    "Transform.basis and Transform.rotation or Transform.scale cannot be in one block: keep Transform.basis for a "
    "transform with a shear, or Transform.rotation and Transform.scale for one without, and delete the other lines";

// Expects one load-report row on the Transform block of entity `entityId`, at the line of `field`, with `message`.
void ExpectTransformRow(const Scene::SceneDegradation& report, const std::filesystem::path& path,
                        const std::string& entityId, const std::string& field, int line, const std::string& message)
{
    const auto row = std::find_if(report.skips.begin(), report.skips.end(),
                                  [&entityId, &field](const Scene::SceneDegradation::Skip& skip)
                                  { return skip.entityId == entityId && skip.field == field; });
    ASSERT_NE(row, report.skips.end()) << entityId << "." << field << " is not in the load report";
    EXPECT_EQ(row->component, "Transform") << entityId;
    EXPECT_EQ(row->file, path) << entityId;
    EXPECT_EQ(row->line, line) << entityId;
    EXPECT_EQ(row->message, message) << entityId;
}

// The section of entity `entityId` in the scene text `text`: its header line and its lines up to the next header.
std::string EntitySection(const std::string& text, const std::string& entityId)
{
    const std::size_t begin = text.find("[entity id=\"" + entityId + "\"");
    if (begin == std::string::npos)
        return std::string();
    const std::size_t end = text.find("\n[", begin);
    return text.substr(begin, end == std::string::npos ? std::string::npos : end - begin);
}
} // namespace

// A basis with a shear saves as one basis line in place of the rotation and scale lines, and loads with the same bits.
TEST(SceneIO, SaveThenLoad_AShearedBasisRoundTripsExactly)
{
    const auto scenePath = MakeTempPath("sheared-basis.scene");
    Components::Transform sheared;
    sheared.Position = Mathematics::WorldPosition{1.0, 1.0, 0.0};
    sheared.Basis = Testing::ShearedNodeBasis();

    ECS::World w1;
    const ECS::EntityHandle e = w1.CreateEntity();
    w1.AddComponentImmediate(e, Components::MakeSceneEntityTag("shear"));
    w1.AddComponentImmediate(e, sheared);
    ASSERT_TRUE(Scene::WriteSceneFile(w1, scenePath, Scene::SceneWriteOptions{}));
    std::string text;
    ASSERT_TRUE(ReadFile(scenePath, text));
    EXPECT_NE(text.find("Transform.basis = "), std::string::npos) << text;
    EXPECT_EQ(text.find("Transform.rotation"), std::string::npos) << text;
    EXPECT_EQ(text.find("Transform.scale"), std::string::npos) << text;

    ECS::World w2;
    ASSERT_TRUE(Scene::ReadSceneInto(w2, scenePath, Scene::SceneReadOptions{}));
    const auto* loaded = w2.GetComponent<Components::Transform>(FindByTag(w2, "shear"));
    ASSERT_NE(loaded, nullptr);
    EXPECT_EQ(0, std::memcmp(&loaded->Position, &sheared.Position, sizeof(sheared.Position)));
    for (int element = 0; element < 9; ++element)
        EXPECT_EQ(loaded->Basis.Data()[element], sheared.Basis.Data()[element]) << "basis element " << element;
}

// A rotation times an unequal scale keeps the rotation and scale lines at several angles, at large scales and at
// small ones: float rounding does not make a basis line.
TEST(SceneIO, Save_ARotationTimesAnUnequalScaleWritesRotationAndScale)
{
    const Mathematics::Vector3 axes[] = {{0.0f, 0.0f, 1.0f}, {1.0f, 0.0f, 0.0f}, {0.26726124f, 0.53452248f, 0.80178373f}};
    const float anglesDegrees[] = {17.0f, 45.0f, 90.0f, 133.0f};
    const Mathematics::Vector3 scales[] = {{3.0f, 0.5f, 1.25f}, {4000.0f, 0.002f, 25.0f}, {0.003f, 0.0005f, 0.02f}};
    const auto scenePath = MakeTempPath("rotation-times-scale.scene");
    for (const Mathematics::Vector3& axis : axes)
    {
        for (const float angle : anglesDegrees)
        {
            for (const Mathematics::Vector3& scale : scales)
            {
                SCOPED_TRACE(testing::Message() << "axis (" << axis.x << ", " << axis.y << ", " << axis.z << "), "
                                                << angle << " degrees, scale (" << scale.x << ", " << scale.y << ", "
                                                << scale.z << ")");
                ECS::World world;
                const ECS::EntityHandle e = world.CreateEntity();
                world.AddComponentImmediate(e, Components::MakeSceneEntityTag("plain"));
                world.AddComponentImmediate(
                    e, Components::Transform::FromTRS(Mathematics::WorldPosition{2.0, -3.0, 5.0},
                                                      Mathematics::Quaternion::FromAxisAngle(axis, Mathematics::ToRadians(angle)),
                                                      scale));
                ASSERT_TRUE(Scene::WriteSceneFile(world, scenePath, Scene::SceneWriteOptions{}));
                std::string text;
                ASSERT_TRUE(ReadFile(scenePath, text));
                EXPECT_NE(text.find("Transform.rotation = "), std::string::npos) << text;
                EXPECT_NE(text.find("Transform.scale = "), std::string::npos) << text;
                EXPECT_EQ(text.find("Transform.basis"), std::string::npos) << text;
            }
        }
    }
}

// A Transform block holds one form: a basis line beside a rotation or a scale line is refused at the line where the
// block stops being one form, and the load report names the entity and the fix. The refused line does not apply, so
// the entity keeps the first form of its block, and a save writes that form alone.
TEST(SceneIO, Load_ABasisLineBesideARotationOrScaleLineIsRefused)
{
    const auto scenePath = MakeTempPath("basis-beside-rotation.scene");
    const std::string src =
        "[scene name=\"BothForms\" version=1]\n"
        "\n"
        "[entity id=\"turned\"]\n"
        "Transform.position = (1, 2, 3)\n"
        "Transform.rotation = (0, 0, 0.38268343, 0.9238795)\n"
        "Transform.basis = (1.4142135, 0.70710677, 0, -1.4142135, 0.70710677, 0, 0, 0, 1)\n"
        "\n"
        "[entity id=\"scaled\"]\n"
        "Transform.basis = (1.4142135, 0.70710677, 0, -1.4142135, 0.70710677, 0, 0, 0, 1)\n"
        "Transform.scale = (1, 2, 1)\n";

    ECS::World world;
    const Scene::SceneDegradation report = LoadSceneTextWithReport(world, scenePath, src);
    EXPECT_EQ(report.skips.size(), 2u);
    ExpectTransformRow(report, scenePath, "turned", "basis", 6, kBothBasisFormsMessage);
    ExpectTransformRow(report, scenePath, "scaled", "scale", 10, kBothBasisFormsMessage);

    const Components::Transform turnedExpected = Components::Transform::FromTRS(
        Mathematics::WorldPosition{1.0, 2.0, 3.0}, Mathematics::Quaternion{0.9238795f, 0.0f, 0.0f, 0.38268343f},
        Mathematics::Vector3{1.0f, 1.0f, 1.0f});
    const Mathematics::Matrix3x3 scaledExpected = Testing::ShearedNodeBasis();
    const auto* turned = world.GetComponent<Components::Transform>(FindByTag(world, "turned"));
    const auto* scaled = world.GetComponent<Components::Transform>(FindByTag(world, "scaled"));
    ASSERT_NE(turned, nullptr);
    ASSERT_NE(scaled, nullptr);
    EXPECT_EQ(0, std::memcmp(&turned->Position, &turnedExpected.Position, sizeof(turnedExpected.Position)));
    for (int element = 0; element < 9; ++element)
    {
        EXPECT_EQ(turned->Basis.Data()[element], turnedExpected.Basis.Data()[element]) << "turned, basis element " << element;
        EXPECT_EQ(scaled->Basis.Data()[element], scaledExpected.Data()[element]) << "scaled, basis element " << element;
    }

    const auto savedPath = MakeTempPath("basis-beside-rotation-saved.scene");
    ASSERT_TRUE(Scene::WriteSceneFile(world, savedPath, Scene::SceneWriteOptions{}));
    std::string saved;
    ASSERT_TRUE(ReadFile(savedPath, saved));
    const std::string turnedSection = EntitySection(saved, "turned");
    const std::string scaledSection = EntitySection(saved, "scaled");
    EXPECT_NE(turnedSection.find("Transform.rotation = "), std::string::npos) << saved;
    EXPECT_NE(turnedSection.find("Transform.scale = "), std::string::npos) << saved;
    EXPECT_EQ(turnedSection.find("Transform.basis"), std::string::npos) << saved;
    EXPECT_NE(scaledSection.find("Transform.basis = "), std::string::npos) << saved;
    EXPECT_EQ(scaledSection.find("Transform.rotation"), std::string::npos) << saved;
    EXPECT_EQ(scaledSection.find("Transform.scale"), std::string::npos) << saved;
}

// A block with both forms keeps the form of its first form key beside a malformed position line or a malformed later
// line of that form. Each line of the other form and each malformed line has a row. A save writes the kept form, and
// the text of each malformed line.
TEST(SceneIO, Load_BothBasisFormsBesideAMalformedLineKeepTheFirstForm)
{
    const auto scenePath = MakeTempPath("both-forms-beside-a-malformed-line.scene");
    const std::string src =
        "[scene name=\"BothFormsAndAMalformedLine\" version=1]\n"
        "\n"
        "[entity id=\"turned\"]\n"
        "Transform.position = (1, 2, 3)\n"
        "Transform.rotation = (0, 0, 0.38268343, 0.9238795)\n"
        "Transform.basis = (1.4142135, 0.70710677, 0, -1.4142135, 0.70710677, 0, 0, 0, 1)\n"
        "Transform.scale = (1, oops, 1)\n"
        "\n"
        "[entity id=\"moved\"]\n"
        "Transform.position = (1, oops, 3)\n"
        "Transform.rotation = (0, 0, 0.38268343, 0.9238795)\n"
        "Transform.basis = (1.4142135, 0.70710677, 0, -1.4142135, 0.70710677, 0, 0, 0, 1)\n"
        "\n"
        "[entity id=\"kept\"]\n"
        "Transform.position = (4, 5, 6)\n"
        "Transform.rotation = (0, 0, 0.38268343, 0.9238795)\n"
        "Transform.scale = (1, oops, 1)\n"
        "Transform.basis = (1.4142135, 0.70710677, 0, -1.4142135, 0.70710677, 0, 0, 0, 1)\n";
    const std::string malformedScale = "Transform.scale must be (x, y, z)";

    ECS::World world;
    const Scene::SceneDegradation report = LoadSceneTextWithReport(world, scenePath, src);
    EXPECT_EQ(report.skips.size(), 6u);
    ExpectTransformRow(report, scenePath, "turned", "basis", 6, kBothBasisFormsMessage);
    ExpectTransformRow(report, scenePath, "turned", "scale", 7, malformedScale);
    ExpectTransformRow(report, scenePath, "moved", "position", 10, "Transform.position must be (x, y, z)");
    ExpectTransformRow(report, scenePath, "moved", "basis", 12, kBothBasisFormsMessage);
    ExpectTransformRow(report, scenePath, "kept", "scale", 17, malformedScale);
    ExpectTransformRow(report, scenePath, "kept", "basis", 18, kBothBasisFormsMessage);

    struct Case
    {
        const char* EntityId;
        Mathematics::WorldPosition Position;
        const char* FailedField;
        const char* FailedLine;
    };
    const Case cases[] = {{"turned", {1.0, 2.0, 3.0}, "scale", "Transform.scale = (1, oops, 1)"},
                          {"moved", {}, "position", "Transform.position = (1, oops, 3)"},
                          {"kept", {4.0, 5.0, 6.0}, "scale", "Transform.scale = (1, oops, 1)"}};
    const auto savedPath = MakeTempPath("both-forms-beside-a-malformed-line-saved.scene");
    ASSERT_TRUE(Scene::WriteSceneFile(world, savedPath, Scene::SceneWriteOptions{}));
    std::string saved;
    ASSERT_TRUE(ReadFile(savedPath, saved));
    for (const Case& block : cases)
    {
        const Components::Transform expected = Components::Transform::FromTRS(
            block.Position, Mathematics::Quaternion{0.9238795f, 0.0f, 0.0f, 0.38268343f}, Mathematics::Vector3{1.0f, 1.0f, 1.0f});
        const auto* loaded = world.GetComponent<Components::Transform>(FindByTag(world, block.EntityId));
        ASSERT_NE(loaded, nullptr) << block.EntityId;
        EXPECT_EQ(0, std::memcmp(&loaded->Position, &expected.Position, sizeof(expected.Position))) << block.EntityId;
        for (int element = 0; element < 9; ++element)
            EXPECT_EQ(loaded->Basis.Data()[element], expected.Basis.Data()[element]) << block.EntityId << ", basis element " << element;

        const auto row = std::find_if(report.skips.begin(), report.skips.end(),
                                      [&block](const Scene::SceneDegradation::Skip& skip)
                                      { return skip.entityId == block.EntityId && skip.field == block.FailedField; });
        ASSERT_NE(row, report.skips.end()) << block.EntityId;
        EXPECT_TRUE(row->preserved) << block.EntityId;
        const std::string section = EntitySection(saved, block.EntityId);
        EXPECT_NE(section.find(block.FailedLine), std::string::npos) << saved;
        EXPECT_NE(section.find("Transform.rotation = "), std::string::npos) << saved;
        EXPECT_NE(section.find("Transform.scale = "), std::string::npos) << saved;
        EXPECT_EQ(section.find("Transform.basis"), std::string::npos) << saved;
    }
}

namespace
{
// The form lines of a Transform block in the matrix of the two basis forms, and a malformed copy of each.
constexpr const char* kRotationLine = "Transform.rotation = (0, 0, 0.38268343, 0.9238795)";
constexpr const char* kMalformedRotationLine = "Transform.rotation = (0, 0, oops, 0.9238795)";
constexpr const char* kScaleLine = "Transform.scale = (1, 2, 1)";
constexpr const char* kMalformedScaleLine = "Transform.scale = (1, oops, 1)";
constexpr const char* kBasisLine = "Transform.basis = (1.4142135, 0.70710677, 0, -1.4142135, 0.70710677, 0, 0, 0, 1)";
constexpr const char* kMalformedBasisLine =
    "Transform.basis = (1.4142135, oops, 0, -1.4142135, 0.70710677, 0, 0, 0, 1)";
constexpr const char* kMalformedRotation = "Transform.rotation must be (x, y, z, w)";
constexpr const char* kMalformedScale = "Transform.scale must be (x, y, z)";
constexpr const char* kMalformedBasis =
    "Transform.basis must be nine numbers, column by column: (x0, y0, z0, x1, y1, z1, x2, y2, z2)";

// The basis that a block of the matrix loads.
enum class LoadedBasis
{
    Sheared,         // the basis line: ShearedNodeBasis
    TurnedAndScaled, // the rotation line times the scale line
    Turned,          // the rotation line times the scale (1, 1, 1)
    Scaled,          // no rotation times the scale line
    Identity,        // no form line applies
};

// A load-report row of the block: its field, its line in the file, its message, and whether a save writes its text
// back.
struct BlockRow
{
    const char* Field;
    int Line;
    const char* Message;
    bool Preserved;
};

// One cell of the matrix. The form lines follow the position line (line 4), so the first form line is line 5. Each
// saved line is a Transform line that a save writes, in order: a key alone for a value that the save computes, or a
// whole line for the authored text of a refused line that the save writes back.
struct TransformBlockCell
{
    const char* Name;
    std::vector<const char*> FormLines;
    LoadedBasis Basis;
    std::vector<BlockRow> Rows;
    std::vector<const char*> SavedLines;
};

void PrintTo(const TransformBlockCell& cell, std::ostream* out)
{
    *out << cell.Name;
}

std::string TransformBlockCellName(const testing::TestParamInfo<TransformBlockCell>& info)
{
    return info.param.Name;
}

Mathematics::Matrix3x3 ExpectedBasis(LoadedBasis basis)
{
    const Mathematics::WorldPosition position{1.0, 2.0, 3.0};
    const Mathematics::Quaternion turn{0.9238795f, 0.0f, 0.0f, 0.38268343f};
    const Mathematics::Vector3 scale{1.0f, 2.0f, 1.0f};
    const Mathematics::Vector3 unit{1.0f, 1.0f, 1.0f};
    switch (basis)
    {
    case LoadedBasis::Sheared:
        return Testing::ShearedNodeBasis();
    case LoadedBasis::TurnedAndScaled:
        return Components::Transform::FromTRS(position, turn, scale).Basis;
    case LoadedBasis::Turned:
        return Components::Transform::FromTRS(position, turn, unit).Basis;
    case LoadedBasis::Scaled:
        return Components::Transform::FromTRS(position, Mathematics::Quaternion{}, scale).Basis;
    case LoadedBasis::Identity:
        break;
    }
    return Components::Transform::FromTRS(position, Mathematics::Quaternion{}, unit).Basis;
}

// The lines of `section` that start with "Transform.".
std::vector<std::string> TransformLinesOf(const std::string& section)
{
    std::vector<std::string> lines;
    for (const std::string_view line : Split(section, '\n'))
    {
        if (line.starts_with("Transform."))
            lines.emplace_back(line);
    }
    return lines;
}

// The forms that the keys of a block name, times the malformed line. The basis form has one line, so a cell with a
// malformed later line of a dropped basis form does not exist.
const TransformBlockCell kTransformBlockCells[] = {
    {"RotationAndScale_NoMalformedLine", {kRotationLine, kScaleLine}, LoadedBasis::TurnedAndScaled, {},
     {"Transform.position", "Transform.rotation", "Transform.scale"}},
    {"RotationAndScale_MalformedFirstLineOfTheKeptForm", {kMalformedRotationLine, kScaleLine}, LoadedBasis::Scaled,
     {{"rotation", 5, kMalformedRotation, true}}, {"Transform.position", kMalformedRotationLine, "Transform.scale"}},

    {"BasisOnly_NoMalformedLine", {kBasisLine}, LoadedBasis::Sheared, {}, {"Transform.position", "Transform.basis"}},
    {"BasisOnly_MalformedFirstLineOfTheKeptForm", {kMalformedBasisLine}, LoadedBasis::Identity,
     {{"basis", 5, kMalformedBasis, false}}, {"Transform.position", "Transform.rotation", "Transform.scale"}},

    {"BasisFirst_NoMalformedLine", {kBasisLine, kRotationLine, kScaleLine}, LoadedBasis::Sheared,
     {{"rotation", 6, kBothBasisFormsMessage, false}, {"scale", 7, kBothBasisFormsMessage, false}},
     {"Transform.position", "Transform.basis"}},
    {"BasisFirst_MalformedFirstLineOfTheKeptForm", {kMalformedBasisLine, kRotationLine, kScaleLine},
     LoadedBasis::Identity,
     {{"basis", 5, kMalformedBasis, false},
      {"rotation", 6, kBothBasisFormsMessage, true},
      {"scale", 7, kBothBasisFormsMessage, true}},
     {"Transform.position", kRotationLine, kScaleLine}},
    {"BasisFirst_MalformedFirstLineOfTheDroppedForm", {kBasisLine, kMalformedRotationLine, kScaleLine},
     LoadedBasis::Sheared,
     {{"rotation", 6, kBothBasisFormsMessage, false}, {"scale", 7, kBothBasisFormsMessage, false}},
     {"Transform.position", "Transform.basis"}},
    {"BasisFirst_MalformedLaterLineOfTheDroppedForm", {kBasisLine, kRotationLine, kMalformedScaleLine},
     LoadedBasis::Sheared,
     {{"rotation", 6, kBothBasisFormsMessage, false}, {"scale", 7, kBothBasisFormsMessage, false}},
     {"Transform.position", "Transform.basis"}},
    {"BasisFirst_MalformedLineOfEachForm", {kMalformedBasisLine, kMalformedRotationLine, kScaleLine},
     LoadedBasis::Identity,
     {{"basis", 5, kMalformedBasis, false},
      {"rotation", 6, kBothBasisFormsMessage, true},
      {"scale", 7, kBothBasisFormsMessage, true}},
     {"Transform.position", kMalformedRotationLine, kScaleLine}},

    {"RotationFirst_NoMalformedLine", {kRotationLine, kScaleLine, kBasisLine}, LoadedBasis::TurnedAndScaled,
     {{"basis", 7, kBothBasisFormsMessage, false}}, {"Transform.position", "Transform.rotation", "Transform.scale"}},
    {"RotationFirst_MalformedFirstLineOfTheKeptForm", {kMalformedRotationLine, kScaleLine, kBasisLine},
     LoadedBasis::Scaled, {{"rotation", 5, kMalformedRotation, true}, {"basis", 7, kBothBasisFormsMessage, false}},
     {"Transform.position", kMalformedRotationLine, "Transform.scale"}},
    {"RotationFirst_MalformedFirstLineOfTheDroppedForm", {kRotationLine, kScaleLine, kMalformedBasisLine},
     LoadedBasis::TurnedAndScaled, {{"basis", 7, kBothBasisFormsMessage, false}},
     {"Transform.position", "Transform.rotation", "Transform.scale"}},
    {"RotationFirst_MalformedLineOfEachForm", {kMalformedRotationLine, kScaleLine, kMalformedBasisLine},
     LoadedBasis::Scaled, {{"rotation", 5, kMalformedRotation, true}, {"basis", 7, kBothBasisFormsMessage, false}},
     {"Transform.position", kMalformedRotationLine, "Transform.scale"}},

    {"ScaleFirst_NoMalformedLine", {kScaleLine, kRotationLine, kBasisLine}, LoadedBasis::TurnedAndScaled,
     {{"basis", 7, kBothBasisFormsMessage, false}}, {"Transform.position", "Transform.rotation", "Transform.scale"}},
    {"ScaleFirst_MalformedFirstLineOfTheKeptForm", {kMalformedScaleLine, kRotationLine, kBasisLine},
     LoadedBasis::Turned, {{"scale", 5, kMalformedScale, true}, {"basis", 7, kBothBasisFormsMessage, false}},
     {"Transform.position", "Transform.rotation", kMalformedScaleLine}},
    {"ScaleFirst_MalformedFirstLineOfTheDroppedForm", {kScaleLine, kRotationLine, kMalformedBasisLine},
     LoadedBasis::TurnedAndScaled, {{"basis", 7, kBothBasisFormsMessage, false}},
     {"Transform.position", "Transform.rotation", "Transform.scale"}},
    {"ScaleFirst_MalformedLineOfEachForm", {kMalformedScaleLine, kRotationLine, kMalformedBasisLine},
     LoadedBasis::Turned, {{"scale", 5, kMalformedScale, true}, {"basis", 7, kBothBasisFormsMessage, false}},
     {"Transform.position", "Transform.rotation", kMalformedScaleLine}},

    {"Interleaved_NoMalformedLine", {kRotationLine, kBasisLine, kScaleLine}, LoadedBasis::TurnedAndScaled,
     {{"basis", 6, kBothBasisFormsMessage, false}}, {"Transform.position", "Transform.rotation", "Transform.scale"}},
    {"Interleaved_MalformedFirstLineOfTheKeptForm", {kMalformedRotationLine, kBasisLine, kScaleLine},
     LoadedBasis::Scaled, {{"rotation", 5, kMalformedRotation, true}, {"basis", 6, kBothBasisFormsMessage, false}},
     {"Transform.position", kMalformedRotationLine, "Transform.scale"}},
    {"Interleaved_MalformedFirstLineOfTheDroppedForm", {kRotationLine, kMalformedBasisLine, kScaleLine},
     LoadedBasis::TurnedAndScaled, {{"basis", 6, kBothBasisFormsMessage, false}},
     {"Transform.position", "Transform.rotation", "Transform.scale"}},
    {"Interleaved_MalformedLineOfEachForm", {kMalformedRotationLine, kMalformedBasisLine, kScaleLine},
     LoadedBasis::Scaled, {{"rotation", 5, kMalformedRotation, true}, {"basis", 6, kBothBasisFormsMessage, false}},
     {"Transform.position", kMalformedRotationLine, "Transform.scale"}},
};

class SceneIOTransformBlock : public testing::TestWithParam<TransformBlockCell>
{
};
} // namespace

// The keys of a Transform block decide its form, whatever any value is: the first rotation, scale or basis key keeps
// its form, and each line of the other form is refused with the fix. The lines of the kept form apply as in a block
// with one form. A save writes the form of the loaded basis, with the text of each refused line whose field it writes.
TEST_P(SceneIOTransformBlock, Load_TheFirstFormKeyDecidesTheForm)
{
    const TransformBlockCell& cell = GetParam();
    std::string src = "[scene name=\"TransformBlock\" version=1]\n\n[entity id=\"block\"]\n"
                      "Transform.position = (1, 2, 3)\n";
    for (const char* line : cell.FormLines)
        src.append(line).append(1, '\n');
    const auto scenePath = MakeTempPath((std::string("transform-block-") + cell.Name + ".scene").c_str());

    ECS::World world;
    const Scene::SceneDegradation report = LoadSceneTextWithReport(world, scenePath, src);
    ASSERT_EQ(report.skips.size(), cell.Rows.size());
    for (std::size_t index = 0; index < cell.Rows.size(); ++index)
    {
        const BlockRow& expected = cell.Rows[index];
        const Scene::SceneDegradation::Skip& row = report.skips[index];
        EXPECT_EQ(row.entityId, "block");
        EXPECT_EQ(row.component, "Transform");
        EXPECT_EQ(row.field, expected.Field);
        EXPECT_EQ(row.file, scenePath);
        EXPECT_EQ(row.line, expected.Line) << expected.Field;
        EXPECT_EQ(row.message, expected.Message) << expected.Field;
        EXPECT_EQ(row.preserved, expected.Preserved) << expected.Field;
    }

    const auto* loaded = world.GetComponent<Components::Transform>(FindByTag(world, "block"));
    ASSERT_NE(loaded, nullptr);
    const Mathematics::WorldPosition position{1.0, 2.0, 3.0};
    EXPECT_EQ(0, std::memcmp(&loaded->Position, &position, sizeof(position)));
    const Mathematics::Matrix3x3 basis = ExpectedBasis(cell.Basis);
    for (int element = 0; element < 9; ++element)
        EXPECT_EQ(loaded->Basis.Data()[element], basis.Data()[element]) << "basis element " << element;

    const auto savedPath = MakeTempPath((std::string("transform-block-") + cell.Name + "-saved.scene").c_str());
    ASSERT_TRUE(Scene::WriteSceneFile(world, savedPath, Scene::SceneWriteOptions{}));
    std::string saved;
    ASSERT_TRUE(ReadFile(savedPath, saved));
    const std::vector<std::string> savedLines = TransformLinesOf(EntitySection(saved, "block"));
    ASSERT_EQ(savedLines.size(), cell.SavedLines.size()) << saved;
    for (std::size_t index = 0; index < savedLines.size(); ++index)
    {
        const std::string_view expected = cell.SavedLines[index];
        const std::string_view line = savedLines[index];
        const bool keyAlone = expected.find(" = ") == std::string_view::npos;
        EXPECT_EQ(keyAlone ? line.substr(0, line.find(" = ")) : line, expected) << saved;
    }
}

INSTANTIATE_TEST_SUITE_P(BasisForms, SceneIOTransformBlock, testing::ValuesIn(kTransformBlockCells),
                         TransformBlockCellName);

// A basis line that is a rotation times a scale is refused with the fix, as is a basis line that does not hold nine
// numbers or that holds a value that is not finite.
TEST(SceneIO, Load_ABasisLineThatIsARotationTimesAScaleOrNotNineFiniteNumbersIsRefused)
{
    const auto scenePath = MakeTempPath("basis-without-shear.scene");
    const std::string src =
        "[scene name=\"BasisLines\" version=1]\n"
        "\n"
        "[entity id=\"plain\"]\n"
        "Transform.basis = (0, 2, 0, -3, 0, 0, 0, 0, 1)\n"
        "\n"
        "[entity id=\"short\"]\n"
        "Transform.basis = (1, 0, 0, 0, 1, 0, 0, 0)\n"
        "\n"
        "[entity id=\"unbounded\"]\n"
        "Transform.basis = (1, 0, 0, 0.5, 1, 0, 0, 0, inf)\n";

    ECS::World world;
    const Scene::SceneDegradation report = LoadSceneTextWithReport(world, scenePath, src);
    EXPECT_EQ(report.skips.size(), 3u);
    ExpectTransformRow(report, scenePath, "plain", "basis", 4,
                       "Transform.basis holds a rotation times a scale: write Transform.rotation and Transform.scale in "
                       "its place");
    ExpectTransformRow(report, scenePath, "short", "basis", 7,
                       "Transform.basis must be nine numbers, column by column: (x0, y0, z0, x1, y1, z1, x2, y2, z2)");
    ExpectTransformRow(report, scenePath, "unbounded", "basis", 10,
                       "Transform.basis must be nine finite numbers, column by column: (x0, y0, z0, x1, y1, z1, x2, y2, "
                       "z2)");
}

namespace
{
// A distinct, non-null ModelRef per ordinal for SplinePlacement pool contents.
Components::ModelRef PoolTestRef(std::uint8_t ordinal)
{
    GUID::Data data{};
    data[0] = ordinal;
    data[15] = 0x5A;
    return Components::ModelRef(GUID(data));
}

// The same, for the recipes' single (non-array) override-material slot.
Components::MaterialRef MaterialTestRef(std::uint8_t ordinal)
{
    GUID::Data data{};
    data[0] = ordinal;
    data[15] = 0x6B;
    return Components::MaterialRef(GUID(data));
}
} // namespace

// SplinePlacement is the first component whose recipe carries AssetGuid ARRAY
// fields (the piece pools). The reflection schema serializes them as one
// "<Name><index>" line per non-null element; this pins that a fully non-default
// recipe — pools included — survives a real file round-trip byte-exact.
TEST(SceneIO, SaveThenLoad_RoundTripSplinePlacementPools)
{
    const auto scenePath = MakeTempPath("roundtrip_spline_placement.scene");

    ECS::World w1;
    const ECS::EntityHandle e = w1.CreateEntity();
    ASSERT_TRUE(e.IsValid());
    w1.AddComponentImmediate(e, Components::MakeSceneEntityTag("recipe"));

    Components::SplinePlacement authored{};
    authored.StraightPool[0] = PoolTestRef(1);
    authored.StraightPool[1] = PoolTestRef(2);
    authored.StraightPool[2] = PoolTestRef(3);
    authored.CurvePool[0] = PoolTestRef(4);
    authored.ScatterPool[0] = PoolTestRef(5);
    authored.ScatterPool[1] = PoolTestRef(6);
    authored.Spacing = 3.25f;
    authored.Fit = Components::SplinePlacementFit::FixedPitch;
    authored.ConformMode = Components::SplinePlacementConform::Height;
    authored.LateralOffset = -0.75f;
    authored.SlopeBlend = 0.25f;
    authored.MaxTiltDegrees = 52.5f;
    authored.Seed = 77u;
    authored.SeamShearMaxDegrees = 4.5f;
    // Every per-station variation knob carries a non-default here. The
    // memberwise compare below only catches a field that fails to serialize if
    // that field DIFFERS from its default — otherwise a recipe would reload as
    // an evenly-spaced strip and this test would still be green.
    authored.ConformTarget = Components::SplineConformTarget::TerrainOnly;
    authored.PlantMode = Components::SplinePlantMode::PivotPlane;
    authored.SpacingJitterMetres = 0.45f;
    authored.YawJitterDegrees = 6.5f;
    authored.LateralJitterMetres = 0.15f;
    authored.DropoutChance = 0.125f;
    authored.EndTaperMetres = 3.5f;
    authored.OverrideMaterial = MaterialTestRef(9);
    w1.AddComponentImmediate(e, authored);

    ASSERT_TRUE(Scene::WriteSceneFile(w1, scenePath, Scene::SceneWriteOptions{}));

    ECS::World w2;
    ASSERT_TRUE(Scene::ReadSceneInto(w2, scenePath, Scene::SceneReadOptions{}));

    const auto e2 = FindByTag(w2, "recipe");
    ASSERT_TRUE(e2.IsValid());
    const auto* loaded = w2.GetComponent<Components::SplinePlacement>(e2);
    ASSERT_NE(loaded, nullptr);

    // Targeted slot checks first for a readable failure...
    for (std::uint32_t i = 0; i < Components::kSplinePoolCapacity; ++i)
    {
        EXPECT_EQ(loaded->StraightPool[i], authored.StraightPool[i]) << "StraightPool[" << i << "]";
        EXPECT_EQ(loaded->CurvePool[i], authored.CurvePool[i]) << "CurvePool[" << i << "]";
        EXPECT_EQ(loaded->ScatterPool[i], authored.ScatterPool[i]) << "ScatterPool[" << i << "]";
    }
    EXPECT_EQ(loaded->OverrideMaterial, authored.OverrideMaterial);
    EXPECT_EQ(loaded->PlantMode, authored.PlantMode)
        << "a path authored pivot-planted loads back base-anchored, which lifts every tile by its "
           "pivot depth — the whole slab thickness on the measured kits";
    // ...then the whole recipe (memberwise ==), which also covers every scalar.
    EXPECT_TRUE(*loaded == authored);
}

// The load-path half of "the default is the old behaviour": every scene authored
// before PlantMode existed has no PlantMode line at all, and must come back
// base-anchored. A default flipped in the header would re-bed every authored path
// in the project on next open, silently and with no diff to point at.
//
// The absence is produced rather than assumed: the field is authored non-default,
// saved, and its line then deleted from the file — so a serializer that stopped
// writing the key would fail the ASSERT below rather than make this test vacuous.
TEST(SceneIO, Load_SplinePlacementWithoutPlantModeKeyStaysBaseAnchored)
{
    const auto scenePath = MakeTempPath("spline_placement_plantmode_absent.scene");

    ECS::World w1;
    const ECS::EntityHandle e = w1.CreateEntity();
    ASSERT_TRUE(e.IsValid());
    w1.AddComponentImmediate(e, Components::MakeSceneEntityTag("plnt"));

    Components::SplinePlacement authored{};
    authored.StraightPool[0] = PoolTestRef(1);
    authored.Spacing = 3.25f;
    authored.Seed = 77u;
    authored.PlantMode = Components::SplinePlantMode::PivotPlane;
    w1.AddComponentImmediate(e, authored);
    ASSERT_TRUE(Scene::WriteSceneFile(w1, scenePath, Scene::SceneWriteOptions{}));

    std::string text;
    {
        std::ifstream in(scenePath, std::ios::binary);
        text.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
    }
    // Matched by KEY, not by the whole line: reflected enums serialize by
    // enumerator name ("SplinePlacement.Fit = FitToLength"), and pinning the
    // spelling of the value here would make this test fail for the wrong reason
    // the day an enumerator is renamed.
    const std::string plantKey = "SplinePlacement.PlantMode";
    const auto pos = text.find(plantKey);
    ASSERT_NE(pos, std::string::npos)
        << "PlantMode does not serialize at all, so this test cannot tell an absent key from an "
           "unwritten one; the file reads:\n"
        << text;

    const auto lineEnd = text.find('\n', pos);
    text.erase(pos, lineEnd == std::string::npos ? std::string::npos : lineEnd - pos);
    {
        std::ofstream out(scenePath, std::ios::binary | std::ios::trunc);
        out << text;
    }

    ECS::World w2;
    ASSERT_TRUE(Scene::ReadSceneInto(w2, scenePath, Scene::SceneReadOptions{}));
    const auto e2 = FindByTag(w2, "plnt");
    ASSERT_TRUE(e2.IsValid());
    const auto* loaded = w2.GetComponent<Components::SplinePlacement>(e2);
    ASSERT_NE(loaded, nullptr);

    EXPECT_EQ(loaded->PlantMode, Components::SplinePlantMode::BoundsMin)
        << "a pre-PlantMode scene loads pivot-planted, so every authored path in the project sinks "
           "by its pivot depth the moment it is opened";
    // The rest of the recipe is untouched by the deletion: this pins that the
    // absent key resolves to the default, not that the load bailed out early.
    EXPECT_EQ(loaded->StraightPool[0], authored.StraightPool[0]);
    EXPECT_FLOAT_EQ(loaded->Spacing, authored.Spacing);
    EXPECT_EQ(loaded->Seed, authored.Seed);
}

// A hole (valid, empty, valid) must round-trip slot-exact: null elements omit
// their line and load back as empty, so the serializer preserves the authored
// layout — the ACTIVE-prefix rule that ignores post-hole entries lives in
// selection/validation, never in the file format.
TEST(SceneIO, SaveThenLoad_SplinePlacementPoolHoleSurvives)
{
    const auto scenePath = MakeTempPath("roundtrip_spline_placement_hole.scene");

    ECS::World w1;
    const ECS::EntityHandle e = w1.CreateEntity();
    ASSERT_TRUE(e.IsValid());
    w1.AddComponentImmediate(e, Components::MakeSceneEntityTag("holey"));

    Components::SplinePlacement authored{};
    authored.StraightPool[0] = PoolTestRef(1);
    // StraightPool[1] deliberately empty.
    authored.StraightPool[2] = PoolTestRef(3);
    w1.AddComponentImmediate(e, authored);

    ASSERT_TRUE(Scene::WriteSceneFile(w1, scenePath, Scene::SceneWriteOptions{}));

    ECS::World w2;
    ASSERT_TRUE(Scene::ReadSceneInto(w2, scenePath, Scene::SceneReadOptions{}));

    const auto e2 = FindByTag(w2, "holey");
    ASSERT_TRUE(e2.IsValid());
    const auto* loaded = w2.GetComponent<Components::SplinePlacement>(e2);
    ASSERT_NE(loaded, nullptr);
    EXPECT_EQ(loaded->StraightPool[0], authored.StraightPool[0]);
    EXPECT_TRUE(loaded->StraightPool[1].IsNull());
    EXPECT_EQ(loaded->StraightPool[2], authored.StraightPool[2]);
}

// Element-key dialect of the AssetGuid-array reflection path: a valid
// "<name><index>" key applies to that slot; an out-of-range index and the
// retired pre-pool "MeshGuid" key are tolerated skips (warn + keep defaults),
// never load failures — the migration behavior a pre-P1 scene gets.
TEST(SceneIO, ReflectionSchema_SplinePlacementElementKeys)
{
    const ECS::ComponentTypeId typeId = ECS::ComponentFieldRegistry::FindByName("SplinePlacement");
    ASSERT_NE(typeId, 0u);
    const Scene::ReflectionSceneSchema schema(typeId, "SplinePlacement");

    ECS::World w;
    const ECS::EntityHandle e = w.CreateEntity();
    ASSERT_TRUE(e.IsValid());

    Scene::SceneReadContext loadCtx{};
    std::string err;

    // Valid element key (parser-lowercased form) applies to slot 1.
    ASSERT_TRUE(schema.ApplyProperty(
        w, e, loadCtx, "straightpool1",
        "[guid=\"000000aa-0000-0000-0000-000000000001\"]", &err)) << err;
    const auto* comp = w.GetComponent<Components::SplinePlacement>(e);
    ASSERT_NE(comp, nullptr);
    EXPECT_TRUE(comp->StraightPool[0].IsNull());
    EXPECT_FALSE(comp->StraightPool[1].IsNull());

    // Out-of-range index: tolerated skip, nothing written.
    ASSERT_TRUE(schema.ApplyProperty(
        w, e, loadCtx, "straightpool9",
        "[guid=\"000000aa-0000-0000-0000-000000000002\"]", &err)) << err;
    comp = w.GetComponent<Components::SplinePlacement>(e);
    ASSERT_NE(comp, nullptr);
    for (std::uint32_t i = 0; i < Components::kSplinePoolCapacity; ++i)
    {
        if (i != 1u)
        {
            EXPECT_TRUE(comp->StraightPool[i].IsNull()) << "slot " << i;
        }
    }

    // The pre-pool single-slot key from a pre-P1 scene: tolerated skip.
    ASSERT_TRUE(schema.ApplyProperty(
        w, e, loadCtx, "meshguid",
        "[guid=\"000000aa-0000-0000-0000-000000000003\"]", &err)) << err;
}

// A key names a reflected field in any case of its ASCII letters: a field, an element of an array field, the
// reflected name of a renamed field, one channel of a split color, and a sub-field of a struct-array element.
// A byte over 127 matches no letter: "l\xC1teraloffset" names no field, and the field keeps its value.
TEST(SceneIO, ReflectionSchema_AKeyMatchesItsFieldInAnyAsciiLetterCase)
{
    Scene::SceneReadContext loadCtx{};
    std::string err;
    {
        const ECS::ComponentTypeId typeId = ECS::ComponentFieldRegistry::FindByName("SplinePlacement");
        ASSERT_NE(typeId, 0u);
        const Scene::ReflectionSceneSchema schema(typeId, "SplinePlacement");
        ECS::World w;
        const ECS::EntityHandle e = w.CreateEntity();

        ASSERT_TRUE(schema.ApplyProperty(w, e, loadCtx, "lateraloffset", "1.5", &err)) << err;
        EXPECT_EQ(w.GetComponent<Components::SplinePlacement>(e)->LateralOffset, 1.5f);
        ASSERT_TRUE(schema.ApplyProperty(w, e, loadCtx, "LATERALOFFSET", "2.5", &err)) << err;
        EXPECT_EQ(w.GetComponent<Components::SplinePlacement>(e)->LateralOffset, 2.5f);
        ASSERT_TRUE(schema.ApplyProperty(w, e, loadCtx, "l\xC1teraloffset", "9", &err)) << err;
        EXPECT_EQ(w.GetComponent<Components::SplinePlacement>(e)->LateralOffset, 2.5f);

        ASSERT_TRUE(schema.ApplyProperty(w, e, loadCtx, "STRAIGHTPOOL2",
                                         "[guid=\"000000aa-0000-0000-0000-000000000004\"]", &err))
            << err;
        EXPECT_FALSE(w.GetComponent<Components::SplinePlacement>(e)->StraightPool[2].IsNull());
    }
    {
        // LongitudinalIntensity saves as "longitudinal" and still reads by its reflected name.
        const ECS::ComponentTypeId typeId = ECS::ComponentFieldRegistry::FindByName("ChromaticAberrationEffect");
        ASSERT_NE(typeId, 0u);
        const Scene::ReflectionSceneSchema schema(typeId, "ChromaticAberrationEffect");
        ECS::World w;
        const ECS::EntityHandle e = w.CreateEntity();
        ASSERT_TRUE(schema.ApplyProperty(w, e, loadCtx, "LONGITUDINALINTENSITY", "2.5", &err)) << err;
        EXPECT_EQ(w.GetComponent<Components::ChromaticAberrationEffect>(e)->LongitudinalIntensity, 2.5f);
    }
    {
        // Color is split into one line for each channel: "colorR", "colorG", "colorB".
        const ECS::ComponentTypeId typeId = ECS::ComponentFieldRegistry::FindByName("ColorFilterEffect");
        ASSERT_NE(typeId, 0u);
        const Scene::ReflectionSceneSchema schema(typeId, "ColorFilterEffect");
        ECS::World w;
        const ECS::EntityHandle e = w.CreateEntity();
        ASSERT_TRUE(schema.ApplyProperty(w, e, loadCtx, "COLORG", "0.25", &err)) << err;
        EXPECT_EQ(w.GetComponent<Components::ColorFilterEffect>(e)->Color[1], 0.25f);
    }
    {
        const ECS::ComponentTypeId typeId = ECS::ComponentFieldRegistry::FindByName("WindVolume");
        ASSERT_NE(typeId, 0u);
        const Scene::ReflectionSceneSchema schema(typeId, "WindVolume");
        ECS::World w;
        const ECS::EntityHandle e = w.CreateEntity();
        ASSERT_TRUE(schema.ApplyProperty(w, e, loadCtx, "LAYERS1.SPEED", "17", &err)) << err;
        EXPECT_EQ(w.GetComponent<Components::WindVolume>(e)->Layers[1].Speed, 17.0f);
    }
}

// SplineFence carries its parts list, the span-override table AND the enum fields
// the fence recipe needs. Every authored value below differs from its default,
// so a field that failed to serialize would load back as its default and fail
// the comparison.
TEST(SceneIO, SaveThenLoad_RoundTripSplineFence)
{
    const auto scenePath = MakeTempPath("roundtrip_spline_fence.scene");

    ECS::World w1;
    const ECS::EntityHandle e = w1.CreateEntity();
    ASSERT_TRUE(e.IsValid());
    w1.AddComponentImmediate(e, Components::MakeSceneEntityTag("fence"));

    Components::SplineFence authored{};
    using Components::SplineFencePartKind;
    authored.Parts[0] = {PoolTestRef(11), SplineFencePartKind::Post};
    authored.Parts[1] = {PoolTestRef(21), SplineFencePartKind::Span};
    authored.Parts[2] = {PoolTestRef(22), SplineFencePartKind::Span};
    authored.Parts[3] = {PoolTestRef(31), SplineFencePartKind::Gate};
    authored.Parts[4] = {PoolTestRef(41), SplineFencePartKind::Crest};
    authored.Parts[5] = {{}, SplineFencePartKind::Cap};
    authored.Parts[Components::kSplineFenceMaxParts - 1] = {PoolTestRef(52), SplineFencePartKind::Cap};
    authored.PostPitch = 3.125f;
    authored.CrestPitch = 2.75f;
    authored.ConformMode = Components::SplinePlacementConform::Height;
    authored.ConformTarget = Components::SplineConformTarget::TerrainOnly;
    authored.SlopeBlend = 0.375f;
    authored.SpanMaxStretch = 1.5f;
    authored.PlantMode = Components::SplinePlantMode::BoundsMin;
    authored.SpanGrade = Components::SplineSpanGrade::Stepped;
    authored.Seed = 4242u;
    authored.OverrideMaterial = MaterialTestRef(19);
    // A gate and a pinned piece, in slots that are not the first, with an empty
    // slot between them: the table must come back slot-exact.
    authored.Overrides[1] = {3u, 2u, Components::SplineSpanOverrideKind::Gate, 1u};
    authored.Overrides[Components::kSplineFenceMaxSpanOverrides - 1u] = {
        7u, 0u, Components::SplineSpanOverrideKind::ExplicitPart, 4u};
    w1.AddComponentImmediate(e, authored);

    ASSERT_TRUE(Scene::WriteSceneFile(w1, scenePath, Scene::SceneWriteOptions{}));

    ECS::World w2;
    ASSERT_TRUE(Scene::ReadSceneInto(w2, scenePath, Scene::SceneReadOptions{}));

    const auto e2 = FindByTag(w2, "fence");
    ASSERT_TRUE(e2.IsValid());
    const auto* loaded = w2.GetComponent<Components::SplineFence>(e2);
    ASSERT_NE(loaded, nullptr);

    // Targeted checks first for a readable failure...
    for (std::uint32_t i = 0; i < Components::kSplineFenceMaxParts; ++i)
        EXPECT_EQ(loaded->Parts[i], authored.Parts[i]) << "Parts[" << i << "]";
    EXPECT_FLOAT_EQ(loaded->PostPitch, authored.PostPitch);
    EXPECT_FLOAT_EQ(loaded->CrestPitch, authored.CrestPitch);
    EXPECT_FLOAT_EQ(loaded->SlopeBlend, authored.SlopeBlend);
    EXPECT_FLOAT_EQ(loaded->SpanMaxStretch, authored.SpanMaxStretch);
    EXPECT_EQ(loaded->ConformMode, authored.ConformMode);
    EXPECT_EQ(loaded->ConformTarget, authored.ConformTarget)
        << "a fence authored terrain-only loads back conforming to the whole scene, so the "
           "stations would re-place onto whatever scenery overhangs the run";
    EXPECT_EQ(loaded->PlantMode, authored.PlantMode);
    EXPECT_EQ(loaded->SpanGrade, authored.SpanGrade);
    EXPECT_EQ(loaded->Seed, authored.Seed);
    EXPECT_EQ(loaded->OverrideMaterial, authored.OverrideMaterial);
    for (std::uint32_t i = 0; i < Components::kSplineFenceMaxSpanOverrides; ++i)
        EXPECT_EQ(loaded->Overrides[i], authored.Overrides[i]) << "Overrides[" << i << "]";
    // ...then the whole recipe (memberwise ==).
    EXPECT_TRUE(*loaded == authored);
}

// Every span grade round-trips, not just the one the test above happens to
// author. The name table an enum field serializes through is emitted by the
// component scanner off the header, so an enumerator it failed to pick up would
// not fail to build or to save — the scene would write a name the loader cannot
// match and the fence would come back at the DEFAULT grade, which is a
// different fence in a screenshot and nothing anywhere else.
TEST(SceneIO, SaveThenLoad_RoundTripEverySpanGrade)
{
    for (const Components::SplineSpanGrade grade :
         {Components::SplineSpanGrade::Racked, Components::SplineSpanGrade::Stepped,
          Components::SplineSpanGrade::Sheared})
    {
        const auto scenePath = MakeTempPath("roundtrip_span_grade.scene");

        ECS::World w1;
        const ECS::EntityHandle e = w1.CreateEntity();
        ASSERT_TRUE(e.IsValid());
        w1.AddComponentImmediate(e, Components::MakeSceneEntityTag("fence"));
        Components::SplineFence authored{};
        authored.SpanGrade = grade;
        w1.AddComponentImmediate(e, authored);

        ASSERT_TRUE(Scene::WriteSceneFile(w1, scenePath, Scene::SceneWriteOptions{}));

        ECS::World w2;
        ASSERT_TRUE(
            Scene::ReadSceneInto(w2, scenePath, Scene::SceneReadOptions{}));
        const auto e2 = FindByTag(w2, "fence");
        ASSERT_TRUE(e2.IsValid());
        const auto* loaded = w2.GetComponent<Components::SplineFence>(e2);
        ASSERT_NE(loaded, nullptr);
        EXPECT_EQ(loaded->SpanGrade, grade)
            << "grade " << static_cast<int>(grade) << " did not survive the scene file";
    }
}

// SplineExtrude's ring shape answers to three authored controls beyond the
// profile — which source sizes a ring (WidthMode), how far the measured search
// may reach (MaxHalfWidth), and how its open ends stop (EndTaperMetres) — and a
// recipe that renders from a measurement is only reproducible if all of them
// survive the file. Every value below differs from its default, so a field that
// failed to serialize would load back as its default and fail here rather than
// silently reverting a scene to channel widths and square ends on next open.
TEST(SceneIO, SaveThenLoad_RoundTripSplineExtrude)
{
    const auto scenePath = MakeTempPath("roundtrip_spline_extrude.scene");

    ECS::World w1;
    const ECS::EntityHandle e = w1.CreateEntity();
    ASSERT_TRUE(e.IsValid());
    w1.AddComponentImmediate(e, Components::MakeSceneEntityTag("extr"));

    Components::SplineExtrude authored{};
    authored.Profile = Components::SplineExtrudeProfile::Crown;
    authored.Width = 4.5f;
    authored.EdgeDrop = 0.4f;
    authored.EdgeInset = 0.55f;
    authored.CrownRise = 0.31f;
    authored.ShoulderWidth = 1.4f;
    authored.ShoulderDrop = 0.62f;
    authored.WidthScale = Components::SplineExtrudeWidthScale::Uniform;
    authored.WidthMode = Components::SplineExtrudeWidthMode::FitToBanks;
    authored.MaxHalfWidth = 21.5f;
    authored.FloorHeight = -12.5f;
    authored.EndTaperMetres = 6.25f;
    authored.ConformMode = Components::SplinePlacementConform::None;
    authored.ConformTarget = Components::SplineConformTarget::TerrainOnly;
    authored.LateralOffset = -1.75f;
    authored.VerticalOffset = 0.08f;
    authored.TilesPerMetreU = 0.35f;
    authored.TilesPerMetreV = 2.5f;
    authored.Material = MaterialTestRef(19);
    authored.CastShadows = false;
    authored.ReceiveShadows = false;
    w1.AddComponentImmediate(e, authored);

    ASSERT_TRUE(Scene::WriteSceneFile(w1, scenePath, Scene::SceneWriteOptions{}));

    ECS::World w2;
    ASSERT_TRUE(Scene::ReadSceneInto(w2, scenePath, Scene::SceneReadOptions{}));

    const auto e2 = FindByTag(w2, "extr");
    ASSERT_TRUE(e2.IsValid());
    const auto* loaded = w2.GetComponent<Components::SplineExtrude>(e2);
    ASSERT_NE(loaded, nullptr);

    // The ring-shape controls first, so a readable failure names the field
    // rather than pointing at a memberwise ==.
    EXPECT_EQ(loaded->WidthMode, authored.WidthMode)
        << "WidthMode must survive, or a fitted river silently reverts to channel widths";
    EXPECT_FLOAT_EQ(loaded->MaxHalfWidth, authored.MaxHalfWidth);
    EXPECT_FLOAT_EQ(loaded->EndTaperMetres, authored.EndTaperMetres)
        << "EndTaperMetres must survive, or a tapered run reloads with square ends";

    EXPECT_EQ(loaded->Profile, authored.Profile);
    EXPECT_EQ(loaded->WidthScale, authored.WidthScale);
    EXPECT_EQ(loaded->ConformMode, authored.ConformMode);
    EXPECT_EQ(loaded->ConformTarget, authored.ConformTarget);
    EXPECT_FLOAT_EQ(loaded->Width, authored.Width);
    EXPECT_FLOAT_EQ(loaded->EdgeDrop, authored.EdgeDrop);
    EXPECT_FLOAT_EQ(loaded->EdgeInset, authored.EdgeInset);
    EXPECT_FLOAT_EQ(loaded->CrownRise, authored.CrownRise);
    EXPECT_FLOAT_EQ(loaded->ShoulderWidth, authored.ShoulderWidth);
    EXPECT_FLOAT_EQ(loaded->ShoulderDrop, authored.ShoulderDrop);
    EXPECT_FLOAT_EQ(loaded->LateralOffset, authored.LateralOffset);
    EXPECT_FLOAT_EQ(loaded->VerticalOffset, authored.VerticalOffset);
    EXPECT_FLOAT_EQ(loaded->TilesPerMetreU, authored.TilesPerMetreU);
    EXPECT_FLOAT_EQ(loaded->TilesPerMetreV, authored.TilesPerMetreV);
    EXPECT_EQ(loaded->Material, authored.Material);
    EXPECT_FALSE(loaded->CastShadows);
    EXPECT_FALSE(loaded->ReceiveShadows);
    // ...then the whole recipe (memberwise ==).
    EXPECT_TRUE(*loaded == authored);
}

// Every SplineWall field survives the scene file. Each value differs from its
// default, so a field that failed to serialize would load back as its default
// and fail here rather than silently rebuilding a different wall on next open.
TEST(SceneIO, SaveThenLoad_RoundTripSplineWall)
{
    const auto scenePath = MakeTempPath("roundtrip_spline_wall.scene");

    ECS::World w1;
    const ECS::EntityHandle e = w1.CreateEntity();
    ASSERT_TRUE(e.IsValid());
    w1.AddComponentImmediate(e, Components::MakeSceneEntityTag("wall"));

    Components::SplineWall authored{};
    authored.Thickness = 1.35f;
    authored.Height = 4.75f;
    authored.Grade = Components::SplineWallGrade::Stepped;
    authored.Corner = Components::SplineWallCorner::Round;
    authored.Material = MaterialTestRef(23);
    authored.ConformMode = Components::SplinePlacementConform::None;
    authored.ConformTarget = Components::SplineConformTarget::TerrainOnly;
    authored.CastShadows = false;
    authored.ReceiveShadows = false;
    w1.AddComponentImmediate(e, authored);

    ASSERT_TRUE(Scene::WriteSceneFile(w1, scenePath, Scene::SceneWriteOptions{}));

    ECS::World w2;
    ASSERT_TRUE(Scene::ReadSceneInto(w2, scenePath, Scene::SceneReadOptions{}));

    const auto e2 = FindByTag(w2, "wall");
    ASSERT_TRUE(e2.IsValid());
    const auto* loaded = w2.GetComponent<Components::SplineWall>(e2);
    ASSERT_NE(loaded, nullptr);
    EXPECT_FLOAT_EQ(loaded->Thickness, authored.Thickness);
    EXPECT_FLOAT_EQ(loaded->Height, authored.Height);
    EXPECT_EQ(loaded->Grade, authored.Grade);
    EXPECT_EQ(loaded->Corner, authored.Corner);
    EXPECT_EQ(loaded->Material, authored.Material);
    EXPECT_EQ(loaded->ConformMode, authored.ConformMode);
    EXPECT_EQ(loaded->ConformTarget, authored.ConformTarget);
    EXPECT_FALSE(loaded->CastShadows);
    EXPECT_FALSE(loaded->ReceiveShadows);
    EXPECT_TRUE(*loaded == authored);
}

// The override material is a SINGLE (non-array) AssetRef, unlike the pools —
// a different serializer path, so it gets its own pin at both ends of its
// domain. Unset is the load-bearing half: an empty GUID must come back empty
// rather than being written as a line the resolver then heals into some
// arbitrary asset, which would retexture every recipe that set no override.
TEST(SceneIO, SaveThenLoad_SplineRecipeOverrideMaterialSetAndUnset)
{
    const auto scenePath = MakeTempPath("roundtrip_spline_override_material.scene");

    ECS::World w1;
    const ECS::EntityHandle set = w1.CreateEntity();
    ASSERT_TRUE(set.IsValid());
    w1.AddComponentImmediate(set, Components::MakeSceneEntityTag("set"));
    Components::SplinePlacement placementSet{};
    placementSet.StraightPool[0] = PoolTestRef(1);
    placementSet.OverrideMaterial = MaterialTestRef(41);
    w1.AddComponentImmediate(set, placementSet);
    Components::SplineFence fenceSet{};
    fenceSet.Parts[0].Mesh = PoolTestRef(2);
    fenceSet.OverrideMaterial = MaterialTestRef(42);
    w1.AddComponentImmediate(set, fenceSet);

    const ECS::EntityHandle unset = w1.CreateEntity();
    ASSERT_TRUE(unset.IsValid());
    w1.AddComponentImmediate(unset, Components::MakeSceneEntityTag("unset"));
    Components::SplinePlacement placementUnset{};
    placementUnset.StraightPool[0] = PoolTestRef(3);
    w1.AddComponentImmediate(unset, placementUnset);
    Components::SplineFence fenceUnset{};
    fenceUnset.Parts[0].Mesh = PoolTestRef(4);
    w1.AddComponentImmediate(unset, fenceUnset);

    ASSERT_TRUE(Scene::WriteSceneFile(w1, scenePath, Scene::SceneWriteOptions{}));

    ECS::World w2;
    ASSERT_TRUE(Scene::ReadSceneInto(w2, scenePath, Scene::SceneReadOptions{}));

    const auto setLoaded = FindByTag(w2, "set");
    ASSERT_TRUE(setLoaded.IsValid());
    const auto* placementBack = w2.GetComponent<Components::SplinePlacement>(setLoaded);
    ASSERT_NE(placementBack, nullptr);
    EXPECT_EQ(placementBack->OverrideMaterial, MaterialTestRef(41));
    const auto* fenceBack = w2.GetComponent<Components::SplineFence>(setLoaded);
    ASSERT_NE(fenceBack, nullptr);
    EXPECT_EQ(fenceBack->OverrideMaterial, MaterialTestRef(42));

    const auto unsetLoaded = FindByTag(w2, "unset");
    ASSERT_TRUE(unsetLoaded.IsValid());
    const auto* placementNone = w2.GetComponent<Components::SplinePlacement>(unsetLoaded);
    ASSERT_NE(placementNone, nullptr);
    EXPECT_TRUE(placementNone->OverrideMaterial.IsNull());
    const auto* fenceNone = w2.GetComponent<Components::SplineFence>(unsetLoaded);
    ASSERT_NE(fenceNone, nullptr);
    EXPECT_TRUE(fenceNone->OverrideMaterial.IsNull());
}

// A gate is written as one line per member of its override slot, and an
// untouched table writes nothing: a fence with no override saves exactly the
// lines it saved before the table serialized.
TEST(SceneIO, SaveThenLoad_SplineFenceOverrideLinesAndUntouchedTable)
{
    const auto scenePath = MakeTempPath("roundtrip_spline_fence_overrides.scene");

    ECS::World w1;
    const ECS::EntityHandle gated = w1.CreateEntity();
    ASSERT_TRUE(gated.IsValid());
    w1.AddComponentImmediate(gated, Components::MakeSceneEntityTag("ovr"));
    Components::SplineFence withGate{};
    withGate.Parts[0].Mesh = PoolTestRef(51);
    withGate.Overrides[0] = {2u, 1u, Components::SplineSpanOverrideKind::Gate, 0u};
    w1.AddComponentImmediate(gated, withGate);

    const ECS::EntityHandle plain = w1.CreateEntity();
    ASSERT_TRUE(plain.IsValid());
    w1.AddComponentImmediate(plain, Components::MakeSceneEntityTag("pln"));
    Components::SplineFence withoutOverrides{};
    withoutOverrides.Parts[0].Mesh = PoolTestRef(52);
    w1.AddComponentImmediate(plain, withoutOverrides);

    ASSERT_TRUE(Scene::WriteSceneFile(w1, scenePath, Scene::SceneWriteOptions{}));
    std::ifstream file(scenePath);
    const std::string text{std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
    EXPECT_NE(text.find("SplineFence.Overrides0.PointIndex = 2"), std::string::npos) << text;
    EXPECT_NE(text.find("SplineFence.Overrides0.SpanOrdinal = 1"), std::string::npos) << text;
    EXPECT_NE(text.find("SplineFence.Overrides0.Kind = Gate"), std::string::npos) << text;
    EXPECT_NE(text.find("SplineFence.Overrides0.PoolSlot = 0"), std::string::npos) << text;
    std::size_t overrideLines = 0;
    for (std::size_t at = text.find("SplineFence.Overrides"); at != std::string::npos;
         at = text.find("SplineFence.Overrides", at + 1))
        ++overrideLines;
    EXPECT_EQ(overrideLines, 4u) << "only the gated fence's one filled slot writes lines:\n" << text;

    ECS::World w2;
    ASSERT_TRUE(Scene::ReadSceneInto(w2, scenePath, Scene::SceneReadOptions{}));
    const auto* loadedGate = w2.GetComponent<Components::SplineFence>(FindByTag(w2, "ovr"));
    const auto* loadedPlain = w2.GetComponent<Components::SplineFence>(FindByTag(w2, "pln"));
    ASSERT_NE(loadedGate, nullptr);
    ASSERT_NE(loadedPlain, nullptr);
    EXPECT_TRUE(*loadedGate == withGate);
    EXPECT_TRUE(*loadedPlain == withoutOverrides);
}

// The parts list round-trips slot-exact: a fence whose first part was removed
// loads without it rather than with a new fence's default Span part, and an
// empty slot before a part stays empty.
TEST(SceneIO, SaveThenLoad_SplineFenceEmptyPartSlotsSurvive)
{
    const auto scenePath = MakeTempPath("roundtrip_spline_fence_hole.scene");

    ECS::World w1;
    const ECS::EntityHandle e = w1.CreateEntity();
    ASSERT_TRUE(e.IsValid());
    w1.AddComponentImmediate(e, Components::MakeSceneEntityTag("holed"));

    Components::SplineFence authored{};
    authored.Parts[0] = {};
    authored.Parts[2] = {PoolTestRef(43), Components::SplineFencePartKind::Crest};
    w1.AddComponentImmediate(e, authored);

    ASSERT_TRUE(Scene::WriteSceneFile(w1, scenePath, Scene::SceneWriteOptions{}));

    ECS::World w2;
    ASSERT_TRUE(Scene::ReadSceneInto(w2, scenePath, Scene::SceneReadOptions{}));

    const auto e2 = FindByTag(w2, "holed");
    ASSERT_TRUE(e2.IsValid());
    const auto* loaded = w2.GetComponent<Components::SplineFence>(e2);
    ASSERT_NE(loaded, nullptr);
    EXPECT_EQ(loaded->Parts[0].Kind, Components::SplineFencePartKind::None);
    EXPECT_EQ(loaded->Parts[1].Kind, Components::SplineFencePartKind::None);
    EXPECT_EQ(loaded->Parts[2], authored.Parts[2]);
}

// A RuntimeOnlyEntity-tagged entity (e.g. an HLOD proxy) is engine-created runtime state:
// WriteSceneFile must drop the whole entity, mirroring the prefab-instance exclusion,
// while untagged entities round-trip untouched.
TEST(SceneIO, SaveThenLoad_RuntimeOnlyEntityExcludedFromScene)
{
    const auto scenePath = MakeTempPath("runtime_only_excluded.scene");

    ECS::World w1;
    const ECS::EntityHandle keeper = w1.CreateEntity();
    const ECS::EntityHandle proxy = w1.CreateEntity();
    ASSERT_TRUE(keeper.IsValid());
    ASSERT_TRUE(proxy.IsValid());

    w1.AddComponentImmediate(keeper, Components::MakeSceneEntityTag("keeper"));
    w1.AddComponentImmediate(keeper, Components::Transform::FromTRS(
        Mathematics::WorldPosition{1.0, 2.0, 3.0}, Mathematics::Quaternion{}, Mathematics::Vector3{1, 1, 1}));

    w1.AddComponentImmediate(proxy, Components::MakeSceneEntityTag("hlod_proxy"));
    w1.AddComponentImmediate(proxy, Components::RuntimeOnlyEntity{});
    w1.AddComponentImmediate(proxy, Components::Transform::FromTRS(
        Mathematics::WorldPosition{9.0, 9.0, 9.0}, Mathematics::Quaternion{}, Mathematics::Vector3{1, 1, 1}));

    ASSERT_TRUE(Scene::WriteSceneFile(w1, scenePath, Scene::SceneWriteOptions{}));

    ECS::World w2;
    ASSERT_TRUE(Scene::ReadSceneInto(w2, scenePath, Scene::SceneReadOptions{}));

    // The untagged (normal) entity survives the round-trip intact...
    const ECS::EntityHandle keeper2 = FindByTag(w2, "keeper");
    ASSERT_TRUE(keeper2.IsValid());
    // ...and the runtime-only entity is entirely absent from the reloaded scene.
    EXPECT_FALSE(FindByTag(w2, "hlod_proxy").IsValid());

    int runtimeOnlyCount = 0;
    for (auto* arch : w2.GetAllArchetypes())
    {
        if (!arch)
            continue;
        for (const auto& h : arch->CollectEntities())
        {
            if (h.IsValid() && w2.IsValid(h) && w2.HasComponent<Components::RuntimeOnlyEntity>(h))
                ++runtimeOnlyCount;
        }
    }
    EXPECT_EQ(runtimeOnlyCount, 0);
}

// The runtime-only entity's scene id and the RuntimeOnlyEntity component name must never
// appear in the serialized text, while the normal entity's id must.
TEST(SceneIO, Save_RuntimeOnlyEntityAndTagAbsentFromOutput)
{
    const auto scenePath = MakeTempPath("runtime_only_output.scene");

    ECS::World w1;
    const ECS::EntityHandle keeper = w1.CreateEntity();
    const ECS::EntityHandle proxy = w1.CreateEntity();
    ASSERT_TRUE(keeper.IsValid());
    ASSERT_TRUE(proxy.IsValid());

    w1.AddComponentImmediate(keeper, Components::MakeSceneEntityTag("keeper"));
    w1.AddComponentImmediate(proxy, Components::MakeSceneEntityTag("hlod_proxy"));
    w1.AddComponentImmediate(proxy, Components::RuntimeOnlyEntity{});

    ASSERT_TRUE(Scene::WriteSceneFile(w1, scenePath, Scene::SceneWriteOptions{}));

    std::string text;
    ASSERT_TRUE(ReadFile(scenePath, text));

    EXPECT_NE(text.find("keeper"), std::string::npos);
    EXPECT_EQ(text.find("hlod_proxy"), std::string::npos);
    EXPECT_EQ(text.find("RuntimeOnlyEntity"), std::string::npos);
}

// A tag has no field, so it saves as a line with its bare name, and the load adds it back.
TEST(SceneIO, SaveThenLoad_TagComponentKeepsItsPresence)
{
    const auto scenePath = MakeTempPath("tag_component.scene");

    ECS::World w1;
    const ECS::EntityHandle ground = w1.CreateEntity();
    const ECS::EntityHandle other = w1.CreateEntity();
    w1.AddComponentImmediate(ground, Components::MakeSceneEntityTag("ground"));
    w1.AddComponentImmediate(ground, Components::TemplateGroundPlaceholder{});
    w1.AddComponentImmediate(other, Components::MakeSceneEntityTag("other"));
    ASSERT_TRUE(Scene::WriteSceneFile(w1, scenePath, Scene::SceneWriteOptions{}));

    std::string text;
    ASSERT_TRUE(ReadFile(scenePath, text));
    EXPECT_NE(text.find("\nTemplateGroundPlaceholder\n"), std::string::npos) << text;

    ECS::World w2;
    ASSERT_TRUE(Scene::ReadSceneInto(w2, scenePath, Scene::SceneReadOptions{}));
    EXPECT_TRUE(w2.HasComponent<Components::TemplateGroundPlaceholder>(FindByTag(w2, "ground")));
    EXPECT_FALSE(w2.HasComponent<Components::TemplateGroundPlaceholder>(FindByTag(w2, "other")));
}

// A bare name that no type registers loads as a kept component, and the save writes the same line back.
TEST(SceneIO, SaveThenLoad_AnUnregisteredBareNameIsKept)
{
    const auto scenePath = MakeTempPath("unregistered_bare_name.scene");
    const std::string src = "[scene name=\"UnregisteredBareName\" version=1]\n"
                            "\n"
                            "[entity id=\"tagged\"]\n"
                            "NoModuleRegistersThisTag\n"
                            "Name.value = \"Tagged\"\n";

    ECS::World w;
    const Scene::SceneDegradation report = LoadSceneTextWithReport(w, scenePath, src);
    EXPECT_TRUE(report.skips.empty());
    const ECS::EntityHandle tagged = FindByTag(w, "tagged");
    ASSERT_EQ(w.GetUnresolvedComponents().Map().count(tagged), 1u);
    EXPECT_EQ(w.GetUnresolvedComponents().Map().at(tagged).front().Name, "NoModuleRegistersThisTag");

    const auto savedPath = MakeTempPath("unregistered_bare_name_saved.scene");
    ASSERT_TRUE(Scene::WriteSceneFile(w, savedPath, Scene::SceneWriteOptions{}));
    std::string text;
    ASSERT_TRUE(ReadFile(savedPath, text));
    EXPECT_NE(text.find("\nNoModuleRegistersThisTag\n"), std::string::npos) << text;
}

// A registered type that the ECS cannot hold (an element struct, which lives only in its owner's
// table) is not on the entity after the load, and the load report says the component was not created.
TEST(SceneIO, Load_AComponentThatCannotBeAddedIsReportedAsNotCreated)
{
    const auto scenePath = MakeTempPath("component_not_created.scene");
    const std::string src = "[scene name=\"ComponentNotCreated\" version=1]\n"
                            "\n"
                            "[entity id=\"bare\"]\n"
                            "SplinePavingMember\n"
                            "\n"
                            "[entity id=\"keyed\"]\n"
                            "SplinePavingMember.Mode = 1\n";

    ECS::World w;
    const Scene::SceneDegradation report = LoadSceneTextWithReport(w, scenePath, src);
    const ECS::ComponentTypeId member = ECS::ComponentFieldRegistry::FindByName("SplinePavingMember");
    ASSERT_NE(member, 0u);
    ASSERT_EQ(report.skips.size(), 2u);
    for (const char* entityId : {"bare", "keyed"})
    {
        const ECS::EntityHandle entity = FindByTag(w, entityId);
        ASSERT_TRUE(entity.IsValid()) << entityId;
        EXPECT_FALSE(w.HasComponent(entity, member)) << entityId;
        const auto skip = std::find_if(report.skips.begin(), report.skips.end(),
                                       [entityId](const Scene::SceneDegradation::Skip& s)
                                       { return s.entityId == entityId; });
        ASSERT_NE(skip, report.skips.end()) << entityId << " is not in the load report";
        EXPECT_EQ(skip->component, "SplinePavingMember") << entityId;
        EXPECT_NE(skip->message.find("cannot create component"), std::string::npos) << skip->message;
    }
}

// Duplicating a tagged entity keeps the tag, so a cloned proxy stays runtime-only (and
// stays out of saves). CloneEntityBytes is the primitive under editor duplicate/undo.
TEST(SceneIO, CloneEntity_KeepsRuntimeOnlyTag)
{
    ECS::World world;
    const ECS::EntityHandle src = world.CreateEntity();
    ASSERT_TRUE(src.IsValid());
    world.AddComponentImmediate(src, Components::RuntimeOnlyEntity{});

    const ECS::EntityHandle clone = world.CloneEntityBytes(src);
    ASSERT_TRUE(clone.IsValid());
    EXPECT_NE(clone, src);
    EXPECT_TRUE(world.HasComponent<Components::RuntimeOnlyEntity>(clone));
}

namespace
{
// A placer that IS saved, carrying runtime-only children that are not — the shape
// the spline placement and fence controllers build (recipe entity + generated
// pieces parented under it).
struct PlacerWithGeneratedChildren
{
    ECS::EntityHandle placer{};
    std::vector<ECS::EntityHandle> pieces;
};

PlacerWithGeneratedChildren MakePlacerWithGeneratedChildren(ECS::World& world, int pieceCount)
{
    PlacerWithGeneratedChildren out;
    out.placer = world.CreateEntity();
    world.AddComponentImmediate(out.placer, Components::MakeSceneEntityTag("placer"));
    world.AddComponentImmediate(out.placer, Components::Transform::FromTRS(
        Mathematics::WorldPosition{4.0, 0.0, 6.0}, Mathematics::Quaternion{}, Mathematics::Vector3{1, 1, 1}));

    for (int i = 0; i < pieceCount; ++i)
    {
        const ECS::EntityHandle piece = world.CreateEntity();
        world.AddComponentImmediate(piece, Components::MakeSceneEntityTag("piece_" + std::to_string(i)));
        world.AddComponentImmediate(piece, Components::RuntimeOnlyEntity{});
        world.AddComponentImmediate(piece, Components::Parent{out.placer});
        world.AddComponentImmediate(piece, Components::Transform::FromTRS(
            Mathematics::WorldPosition{static_cast<double>(i), 0.0, 0.0}, Mathematics::Quaternion{},
            Mathematics::Vector3{1, 1, 1}));
        out.pieces.push_back(piece);
    }
    return out;
}

int CountRuntimeOnlyEntities(ECS::World& world)
{
    int count = 0;
    for (auto* arch : world.GetAllArchetypes())
    {
        if (!arch)
            continue;
        for (const auto& h : arch->CollectEntities())
        {
            if (h.IsValid() && world.IsValid(h) && world.HasComponent<Components::RuntimeOnlyEntity>(h))
                ++count;
        }
    }
    return count;
}
} // namespace

// Generated pieces are CHILDREN of an entity that is itself saved. The exclusion has to
// survive that: the placer must round-trip, every piece must be absent, and the file must
// carry no reference to a piece — the parent link lives on the child, so an excluded child
// takes its own reference with it and the placer never names one.
TEST(SceneIO, SaveThenLoad_RuntimeOnlyChildrenOfSavedParentExcluded)
{
    const auto scenePath = MakeTempPath("runtime_only_children.scene");

    ECS::World w1;
    const auto built = MakePlacerWithGeneratedChildren(w1, 3);
    ASSERT_TRUE(built.placer.IsValid());

    ASSERT_TRUE(Scene::WriteSceneFile(w1, scenePath, Scene::SceneWriteOptions{}));

    std::string text;
    ASSERT_TRUE(ReadFile(scenePath, text));
    EXPECT_NE(text.find("placer"), std::string::npos) << text;
    EXPECT_EQ(text.find("piece_"), std::string::npos) << text;
    EXPECT_EQ(text.find("RuntimeOnlyEntity"), std::string::npos) << text;
    // No entity block may claim a piece as its parent, and no piece may claim the placer.
    EXPECT_EQ(text.find("parent=\"piece_"), std::string::npos) << text;
    EXPECT_EQ(text.find("parent=\"placer\""), std::string::npos) << text;

    ECS::World w2;
    ASSERT_TRUE(Scene::ReadSceneInto(w2, scenePath, Scene::SceneReadOptions{}));

    const ECS::EntityHandle placer2 = FindByTag(w2, "placer");
    EXPECT_TRUE(placer2.IsValid());
    EXPECT_FALSE(FindByTag(w2, "piece_0").IsValid());
    EXPECT_FALSE(FindByTag(w2, "piece_1").IsValid());
    EXPECT_FALSE(FindByTag(w2, "piece_2").IsValid());
    EXPECT_EQ(CountRuntimeOnlyEntities(w2), 0);
}

// A saved child under a generated parent stops the save. The error names an unnamed parent by its text index:version.
TEST(SceneIO, Save_ChildOfUnnamedGeneratedParentNamesTheParentByIndexAndVersion)
{
    const auto scenePath = MakeTempPath("child_of_unnamed_generated.scene");

    ECS::World world;
    const ECS::EntityHandle parent = world.CreateEntity();
    world.AddComponentImmediate(parent, Components::RuntimeOnlyEntity{});
    const ECS::EntityHandle child = world.CreateEntity();
    world.AddComponentImmediate(child, Components::MakeSceneEntityTag("lamp"));
    world.AddComponentImmediate(child, Components::Parent{parent});

    const Scene::SceneIOResult result = Scene::WriteSceneFile(world, scenePath, Scene::SceneWriteOptions{});
    ASSERT_FALSE(result);
    EXPECT_NE(result.Error->message.find("generated entity 'entity " + parent.ToString() + "'"), std::string::npos)
        << result.Error->message;
}

// The exclusion is built unconditionally, so it must be APPLIED unconditionally. The
// flattening save arm (both preserve-* options off) writes entity blocks through a
// separate loop; a tagged entity must be dropped there too, or a caller that flattens
// prefabs silently bakes every generated piece into the file.
TEST(SceneIO, Save_RuntimeOnlyChildrenExcludedWhenPreserveOptionsAreOff)
{
    const auto scenePath = MakeTempPath("runtime_only_children_flat.scene");

    ECS::World w1;
    const auto built = MakePlacerWithGeneratedChildren(w1, 3);
    ASSERT_TRUE(built.placer.IsValid());

    Scene::SceneWriteOptions opts;
    opts.preservePrefabInstances = false;
    opts.preserveSubscenes = false;
    ASSERT_TRUE(Scene::WriteSceneFile(w1, scenePath, opts));

    std::string text;
    ASSERT_TRUE(ReadFile(scenePath, text));
    EXPECT_NE(text.find("placer"), std::string::npos) << text;
    EXPECT_EQ(text.find("piece_"), std::string::npos) << text;
    EXPECT_EQ(text.find("RuntimeOnlyEntity"), std::string::npos) << text;
    EXPECT_EQ(text.find("parent=\"placer\""), std::string::npos) << text;

    ECS::World w2;
    ASSERT_TRUE(Scene::ReadSceneInto(w2, scenePath, Scene::SceneReadOptions{}));
    EXPECT_TRUE(FindByTag(w2, "placer").IsValid());
    EXPECT_EQ(CountRuntimeOnlyEntities(w2), 0);
}

// An authored entity parented UNDER a generated one is the corruption case: the piece is
// excluded, so `parent=` would name no block in the file, and the loader rejects a missing
// parent — the scene stops opening, and the editor reports that silently. The save must
// refuse instead, in BOTH emission arms, whatever created the edge.
TEST(SceneIO, Save_RefusesAnAuthoredEntityParentedUnderAGeneratedOne)
{
    const auto scenePath = MakeTempPath("authored_under_generated.scene");

    ECS::World w1;
    const auto built = MakePlacerWithGeneratedChildren(w1, 2);
    const ECS::EntityHandle stray = w1.CreateEntity();
    w1.AddComponentImmediate(stray, Components::MakeSceneEntityTag("stray"));
    w1.AddComponentImmediate(stray, Components::Parent{built.pieces[0]});
    w1.AddComponentImmediate(stray, Components::Transform{});

    EXPECT_FALSE(Scene::WriteSceneFile(w1, scenePath, Scene::SceneWriteOptions{}));

    Scene::SceneWriteOptions flat;
    flat.preservePrefabInstances = false;
    flat.preserveSubscenes = false;
    EXPECT_FALSE(Scene::WriteSceneFile(w1, scenePath, flat));

    // Re-parenting the stray onto the placer — what the error message tells the user
    // to do — saves, and the file round-trips.
    w1.AddComponentImmediate(stray, Components::Parent{built.placer});
    ASSERT_TRUE(Scene::WriteSceneFile(w1, scenePath, Scene::SceneWriteOptions{}));

    ECS::World w2;
    ASSERT_TRUE(Scene::ReadSceneInto(w2, scenePath, Scene::SceneReadOptions{}));
    EXPECT_TRUE(FindByTag(w2, "stray").IsValid());
}

// A save numbers the siblings of each parent again. Runtime-only entities must not take part: they
// share a parent with authored siblings, so counting them gives an authored entity a place line that
// depends on how many pieces a generator happened to emit — the file churns on a change the user
// never made and cannot see.
TEST(SceneIO, Save_AuthoredSiblingOrderIsIndependentOfGeneratedPieceCount)
{
    const auto pathFew = MakeTempPath("sibling_order_few.scene");
    const auto pathMany = MakeTempPath("sibling_order_many.scene");

    const auto saveWithPieceCount = [](const std::filesystem::path& path, int pieceCount)
    {
        ECS::World w;
        const auto built = MakePlacerWithGeneratedChildren(w, pieceCount);
        const ECS::EntityHandle authored = w.CreateEntity();
        w.AddComponentImmediate(authored, Components::MakeSceneEntityTag("authored_child"));
        w.AddComponentImmediate(authored, Components::Parent{built.placer});
        w.AddComponentImmediate(authored, Components::Transform{});
        EXPECT_TRUE(Scene::WriteSceneFile(w, path, Scene::SceneWriteOptions{}));

        std::string text;
        EXPECT_TRUE(ReadFile(path, text));
        return text;
    };

    const std::string few = saveWithPieceCount(pathFew, 3);
    const std::string many = saveWithPieceCount(pathMany, 9);

    for (const std::string& text : {few, many})
    {
        EXPECT_NE(text.find("[entity id=\"authored_child\""), std::string::npos) << text;
        EXPECT_EQ(text.find("HierarchyOrder.order"), std::string::npos) << text;
    }
}

// Siblings with no HierarchyOrder keep the order of their handles, which is creation order in a new world.
// The tags sort by name in the reverse of creation order, so an order by tag name fails here.
TEST(SceneIO, Save_SiblingsWithNoHierarchyOrderAreWrittenInCreationOrder)
{
    const auto scenePath = MakeTempPath("sibling_creation_order.scene");

    ECS::World w;
    const ECS::EntityHandle parent = w.CreateEntity();
    w.AddComponentImmediate(parent, Components::MakeSceneEntityTag("parent"));
    w.AddComponentImmediate(parent, Components::Transform{});
    for (const char* tag : {"child_c", "child_b", "child_a"})
    {
        const ECS::EntityHandle child = w.CreateEntity();
        w.AddComponentImmediate(child, Components::MakeSceneEntityTag(tag));
        w.AddComponentImmediate(child, Components::Parent{parent});
        w.AddComponentImmediate(child, Components::Transform{});
    }
    ASSERT_TRUE(Scene::WriteSceneFile(w, scenePath, Scene::SceneWriteOptions{}));

    std::string text;
    ASSERT_TRUE(ReadFile(scenePath, text));
    const size_t first = text.find("[entity id=\"child_c\"");
    const size_t second = text.find("[entity id=\"child_b\"");
    const size_t third = text.find("[entity id=\"child_a\"");
    ASSERT_NE(third, std::string::npos) << text;
    EXPECT_LT(first, second) << text;
    EXPECT_LT(second, third) << text;
}

// The editor takes a snapshot at Play, and the load of another scene then clears the world. That scene is larger than
// the one of the snapshot, so its entities take slots that the world used before and new ones.
TEST(SceneIO, Save_ASceneOpenedAfterASnapshotKeepsTheOrderOfItsFile)
{
    const auto scenePath = MakeTempPath("order_after_snapshot.scene");
    std::string authored = "[scene name=\"Large\" version=1]\n";
    for (int i = 9; i >= 0; --i)
        authored += "\n[entity id=\"root_" + std::to_string(i) + "\"]\n";
    for (int i = 9; i >= 0; --i)
        authored += "\n[entity id=\"child_" + std::to_string(i) + "\" parent=\"root_9\"]\n";
    const auto openAndSave = [&](ECS::World& w)
    {
        std::string saved;
        EXPECT_TRUE(WriteFile(scenePath, authored));
        EXPECT_TRUE(Scene::ReadSceneInto(w, scenePath, Scene::SceneReadOptions{}));
        EXPECT_EQ(w.GetEntityCount(), 20u);
        EXPECT_TRUE(Scene::WriteSceneFile(w, scenePath, Scene::SceneWriteOptions{}));
        EXPECT_TRUE(ReadFile(scenePath, saved));
        return saved;
    };
    ECS::World fresh;
    const std::string expected = openAndSave(fresh);
    ASSERT_LT(expected.find("[entity id=\"child_9\""), expected.find("[entity id=\"child_0\"")) << expected;

    ECS::World played;
    for (int i = 0; i < 3; ++i)
        played.CreateEntity();
    const auto snapshot = played.SerializeWorld();
    EXPECT_EQ(openAndSave(played), expected) << "the game loaded the scene during Play";
    played.DeserializeWorld(snapshot);
    EXPECT_EQ(openAndSave(played), expected) << "the user opened the scene after Stop";
}

// Duplicating an entity copies its SceneEntityTag, so two live entities can share the same scene id.
// Saving must reassign the collision (EnsureTags) — otherwise the loader rejects the file with
// the lines of both entities and the scene won't open.
TEST(SceneIO, SaveThenLoad_DuplicateEntityTagsAreMadeUnique)
{
    const auto scenePath = MakeTempPath("duplicate_tags.scene");

    ECS::World w1;
    const ECS::EntityHandle a = w1.CreateEntity();
    const ECS::EntityHandle b = w1.CreateEntity();
    ASSERT_TRUE(a.IsValid());
    ASSERT_TRUE(b.IsValid());

    // Both entities carry the identical scene id, exactly as a clone of the original would.
    w1.AddComponentImmediate(a, Components::MakeSceneEntityTag("point_light"));
    w1.AddComponentImmediate(b, Components::MakeSceneEntityTag("point_light"));

    Components::Name na{};
    std::memset(na.value, 0, sizeof(na.value));
    std::memcpy(na.value, "Point Light", 11);
    w1.AddComponentImmediate(a, na);

    Components::Name nb{};
    std::memset(nb.value, 0, sizeof(nb.value));
    std::memcpy(nb.value, "Point Light (1)", 15);
    w1.AddComponentImmediate(b, nb);

    ASSERT_TRUE(Scene::WriteSceneFile(w1, scenePath, Scene::SceneWriteOptions{}));

    // The saved scene must pass validation and load both entities.
    ECS::World w2;
    ASSERT_TRUE(Scene::ReadSceneInto(w2, scenePath, Scene::SceneReadOptions{}));

    // One entity keeps "point_light"; the collision was reassigned a distinct id.
    EXPECT_TRUE(FindByTag(w2, "point_light").IsValid());

    int tagged = 0;
    std::string firstTag;
    std::string secondTag;
    for (auto* arch : w2.GetAllArchetypes())
    {
        if (!arch)
            continue;
        for (const auto& h : arch->CollectEntities())
        {
            if (!h.IsValid() || !w2.IsValid(h))
                continue;
            if (auto* t = w2.GetComponent<Components::SceneEntityTag>(h))
            {
                if (t->View().empty())
                    continue;
                if (tagged == 0)
                    firstTag = t->View();
                else if (tagged == 1)
                    secondTag = t->View();
                ++tagged;
            }
        }
    }
    EXPECT_EQ(tagged, 2);
    EXPECT_NE(firstTag, secondTag);
}

// The physical-light authoring fields (unit + colour temperature) must round-trip through a save/load
// so the inspector's choices persist; omitting them (pre-physical-units scenes) must default cleanly.
TEST(SceneIO, SaveThenLoad_RoundTripLightPhysicalUnits)
{
    const auto scenePath = MakeTempPath("light_physical.scene");

    ECS::World w1;
    const ECS::EntityHandle e = w1.CreateEntity();
    ASSERT_TRUE(e.IsValid());
    w1.AddComponentImmediate(e, Components::MakeSceneEntityTag("light"));

    Components::Light l{};
    l.Type = Components::LightType::Spot;
    l.Intensity = 1600.0f;
    l.IntensityUnit = Components::LightUnit::Lumen;
    l.UseColorTemperature = true;
    l.ColorTemperature = 5600.0f;
    w1.AddComponentImmediate(e, l);

    ASSERT_TRUE(Scene::WriteSceneFile(w1, scenePath, Scene::SceneWriteOptions{}));

    ECS::World w2;
    ASSERT_TRUE(Scene::ReadSceneInto(w2, scenePath, Scene::SceneReadOptions{}));
    auto e2 = FindByTag(w2, "light");
    ASSERT_TRUE(e2.IsValid());
    auto* l2 = w2.GetComponent<Components::Light>(e2);
    ASSERT_NE(l2, nullptr);
    EXPECT_EQ(l2->IntensityUnit, Components::LightUnit::Lumen);
    EXPECT_TRUE(l2->UseColorTemperature);
    EXPECT_FLOAT_EQ(l2->ColorTemperature, 5600.0f);
    EXPECT_FLOAT_EQ(l2->Intensity, 1600.0f);
}

// The directional light's angular diameter drives PCSS penumbra width, so an
// authored value that silently reverted to the solar default on load would
// change every soft shadow in the scene.
TEST(SceneIO, SaveThenLoad_RoundTripLightAngularDiameter)
{
    const auto scenePath = MakeTempPath("light_angular_diameter.scene");

    ECS::World w1;
    const ECS::EntityHandle e = w1.CreateEntity();
    ASSERT_TRUE(e.IsValid());
    w1.AddComponentImmediate(e, Components::MakeSceneEntityTag("light"));

    Components::Light l{};
    l.Type = Components::LightType::Directional;
    l.ShadowAngularDiameter = 4.25f;
    w1.AddComponentImmediate(e, l);

    ASSERT_TRUE(Scene::WriteSceneFile(w1, scenePath, Scene::SceneWriteOptions{}));

    ECS::World w2;
    ASSERT_TRUE(Scene::ReadSceneInto(w2, scenePath, Scene::SceneReadOptions{}));
    auto e2 = FindByTag(w2, "light");
    ASSERT_TRUE(e2.IsValid());
    auto* l2 = w2.GetComponent<Components::Light>(e2);
    ASSERT_NE(l2, nullptr);
    EXPECT_FLOAT_EQ(l2->ShadowAngularDiameter, 4.25f);
}

// Scenes authored before the field existed carry no value and must land on the
// physical solar disc, not on zero (a legal but very different look: perfectly
// collimated, hard shadows). Softer suns are an authored opt-in, never the
// default.
TEST(SceneIO, LightAngularDiameterDefaultsToSolarDisc)
{
    Components::Light l{};
    EXPECT_FLOAT_EQ(l.ShadowAngularDiameter, 0.53f);
}

// An audio emitter's distance falloff decides how loud every spatialized sound
// is, so an authored curve that reverted on load would change the mix of the
// whole scene. The default maximum distance (max float, "no limit") must come
// back exactly too.
TEST(SceneIO, SaveThenLoad_RoundTripAudioEmitterFalloff)
{
    const auto scenePath = MakeTempPath("audio_emitter_falloff.scene");

    ECS::World w1;
    const ECS::EntityHandle authoredEntity = w1.CreateEntity();
    const ECS::EntityHandle defaultEntity = w1.CreateEntity();
    ASSERT_TRUE(authoredEntity.IsValid());
    ASSERT_TRUE(defaultEntity.IsValid());
    w1.AddComponentImmediate(authoredEntity, Components::MakeSceneEntityTag("auth"));
    w1.AddComponentImmediate(defaultEntity, Components::MakeSceneEntityTag("def"));

    Components::AudioEmitter authored{};
    authored.attenuation = Components::AudioEmitterAttenuation::Linear;
    authored.minDistance = 50.0f;
    authored.maxDistance = 2000.0f;
    authored.rolloff = 0.75f;
    w1.AddComponentImmediate(authoredEntity, authored);
    w1.AddComponentImmediate(defaultEntity, Components::AudioEmitter{});

    ASSERT_TRUE(Scene::WriteSceneFile(w1, scenePath, Scene::SceneWriteOptions{}));

    ECS::World w2;
    ASSERT_TRUE(Scene::ReadSceneInto(w2, scenePath, Scene::SceneReadOptions{}));
    const auto* a2 = w2.GetComponent<Components::AudioEmitter>(FindByTag(w2, "auth"));
    const auto* d2 = w2.GetComponent<Components::AudioEmitter>(FindByTag(w2, "def"));
    ASSERT_NE(a2, nullptr);
    ASSERT_NE(d2, nullptr);
    EXPECT_EQ(a2->attenuation, Components::AudioEmitterAttenuation::Linear);
    EXPECT_EQ(a2->minDistance, 50.0f);
    EXPECT_EQ(a2->maxDistance, 2000.0f);
    EXPECT_EQ(a2->rolloff, 0.75f);
    EXPECT_EQ(d2->attenuation, Components::AudioEmitterAttenuation::Inverse);
    EXPECT_EQ(d2->minDistance, 1.0f);
    EXPECT_EQ(d2->maxDistance, 10000.0f);
    EXPECT_EQ(d2->rolloff, 1.0f);
}

// AnimatedSprite2D has no hand-written schema: the reflection fallback saves and loads every field,
// the sprite frames reference by its GUID.
TEST(SceneIO, SaveThenLoad_RoundTripAnimatedSprite2D)
{
    const auto scenePath = MakeTempPath("animated_sprite_2d.scene");

    ECS::World w1;
    const ECS::EntityHandle entity = w1.CreateEntity();
    ASSERT_TRUE(entity.IsValid());
    w1.AddComponentImmediate(entity, Components::MakeSceneEntityTag("spr"));
    Components::AnimatedSprite2D authored{};
    authored.spriteFramesGuid.Set(GUID("1a2b3c4d-5e6f-7081-9203-a4b5c6d7e8f9"));
    authored.SetAnimationName("run");
    authored.timeSeconds = 0.25f;
    authored.speedScale = 1.5f;
    authored.playing = false;
    authored.loop = false;
    w1.AddComponentImmediate(entity, authored);

    ASSERT_TRUE(Scene::WriteSceneFile(w1, scenePath, Scene::SceneWriteOptions{}));

    ECS::World w2;
    ASSERT_TRUE(Scene::ReadSceneInto(w2, scenePath, Scene::SceneReadOptions{}));
    const auto* loaded = w2.GetComponent<Components::AnimatedSprite2D>(FindByTag(w2, "spr"));
    ASSERT_NE(loaded, nullptr);
    EXPECT_EQ(loaded->spriteFramesGuid, authored.spriteFramesGuid);
    EXPECT_EQ(loaded->AnimationName(), "run");
    EXPECT_EQ(loaded->timeSeconds, 0.25f);
    EXPECT_EQ(loaded->speedScale, 1.5f);
    EXPECT_FALSE(loaded->playing);
    EXPECT_FALSE(loaded->loop);
}

// HumanoidRetargeterComponent is runtime playback state the animation system adds and rebuilds
// every session: a scene never saves it.
TEST(SceneIO, HumanoidRetargeterComponentIsNeverSaved)
{
    const auto scenePath = MakeTempPath("humanoid_retargeter.scene");

    ECS::World w1;
    const ECS::EntityHandle entity = w1.CreateEntity();
    ASSERT_TRUE(entity.IsValid());
    w1.AddComponentImmediate(entity, Components::MakeSceneEntityTag("rtg"));
    Components::HumanoidRetargeterComponent retargeter{};
    retargeter.SourceClipIndex = 3;
    w1.AddComponentImmediate(entity, retargeter);

    ASSERT_TRUE(Scene::WriteSceneFile(w1, scenePath, Scene::SceneWriteOptions{}));

    ECS::World w2;
    ASSERT_TRUE(Scene::ReadSceneInto(w2, scenePath, Scene::SceneReadOptions{}));
    const ECS::EntityHandle loaded = FindByTag(w2, "rtg");
    ASSERT_TRUE(loaded.IsValid());
    EXPECT_EQ(w2.GetComponent<Components::HumanoidRetargeterComponent>(loaded), nullptr);
}

// Exposure lives on the Camera (the sensor). The exposure-control fields (mode + Manual EV100 +
// compensation + the physical sensor knobs) must persist so a physically-exposed look survives
// save/load.
TEST(SceneIO, SaveThenLoad_RoundTripCameraExposure)
{
    const auto scenePath = MakeTempPath("camera_exposure.scene");

    ECS::World w1;
    const ECS::EntityHandle e = w1.CreateEntity();
    ASSERT_TRUE(e.IsValid());
    w1.AddComponentImmediate(e, Components::MakeSceneEntityTag("cam"));
    Components::Camera c{};
    c.ExposureControl = Components::ExposureMode::Physical;
    c.ManualExposureEV = 12.5f;
    c.ExposureCompensation = -1.5f;
    c.Aperture = 2.8f;
    c.ApertureBladeCount = 9;
    c.ApertureRoundness = 0.35f;
    c.ApertureRotation = 27.5f;
    c.AnamorphicSqueeze = 2.0f;
    c.FocusDebugMode = 1;
    c.FocusDebugAlpha = 0.7f;
    c.ShutterTime = 0.004f;
    c.Iso = 400.0f;
    w1.AddComponentImmediate(e, c);
    ASSERT_TRUE(Scene::WriteSceneFile(w1, scenePath, Scene::SceneWriteOptions{}));

    ECS::World w2;
    ASSERT_TRUE(Scene::ReadSceneInto(w2, scenePath, Scene::SceneReadOptions{}));
    auto e2 = FindByTag(w2, "cam");
    ASSERT_TRUE(e2.IsValid());
    auto* c2 = w2.GetComponent<Components::Camera>(e2);
    ASSERT_NE(c2, nullptr);
    EXPECT_EQ(c2->ExposureControl, Components::ExposureMode::Physical);
    EXPECT_FLOAT_EQ(c2->ManualExposureEV, 12.5f);
    EXPECT_FLOAT_EQ(c2->ExposureCompensation, -1.5f);
    EXPECT_FLOAT_EQ(c2->Aperture, 2.8f);
    EXPECT_EQ(c2->ApertureBladeCount, 9u);
    EXPECT_FLOAT_EQ(c2->ApertureRoundness, 0.35f);
    EXPECT_FLOAT_EQ(c2->ApertureRotation, 27.5f);
    EXPECT_FLOAT_EQ(c2->AnamorphicSqueeze, 2.0f);
    EXPECT_EQ(c2->FocusDebugMode, 1);
    EXPECT_FLOAT_EQ(c2->FocusDebugAlpha, 0.7f);
    EXPECT_FLOAT_EQ(c2->ShutterTime, 0.004f);
    EXPECT_FLOAT_EQ(c2->Iso, 400.0f);
}

TEST(SceneIO, Load_CameraSensorPresetAlsoSetsSensorHeight)
{
    const auto scenePath = MakeTempPath("camera_sensor_preset.scene");
    const auto preset = Components::CameraSensorPreset::Super8;
    const std::string src =
        "[scene name=\"CameraPreset\" version=1]\n\n"
        "[entity id=\"cam\"]\n"
        "Camera.sensorPreset = " + std::to_string(static_cast<uint32>(preset)) + "\n";
    ASSERT_TRUE(WriteFile(scenePath, src));

    ECS::World world;
    ASSERT_TRUE(Scene::ReadSceneInto(
        world, scenePath, Scene::SceneReadOptions{}));
    const auto entity = FindByTag(world, "cam");
    ASSERT_TRUE(entity.IsValid());
    const auto* camera = world.GetComponent<Components::Camera>(entity);
    ASSERT_NE(camera, nullptr);
    EXPECT_EQ(camera->SensorPreset, preset);
    EXPECT_FLOAT_EQ(camera->SensorHeightMm,
                    Components::CameraSensorPresetHeightMm(preset));
}

// Auto exposure keys the metered average to 18 % grey and moves it only through exposure
// compensation: the camera has no separate key field, so a save never writes one and a scene that
// still names it loads with that one property skipped (delete the line to fix the scene).
TEST(SceneIO, CameraHasNoAutoExposureKeyProperty)
{
    const auto savedPath = MakeTempPath("camera_no_key_saved.scene");
    ECS::World w1;
    const ECS::EntityHandle e = w1.CreateEntity();
    ASSERT_TRUE(e.IsValid());
    w1.AddComponentImmediate(e, Components::MakeSceneEntityTag("cam"));
    w1.AddComponentImmediate(e, Components::Camera{});
    ASSERT_TRUE(Scene::WriteSceneFile(w1, savedPath, Scene::SceneWriteOptions{}));
    std::string saved;
    ASSERT_TRUE(ReadFile(savedPath, saved));
    EXPECT_NE(saved.find("Camera.autoExposureMinEv"), std::string::npos) << saved;
    EXPECT_EQ(saved.find("autoExposureKey"), std::string::npos) << saved;

    const auto authoredPath = MakeTempPath("camera_no_key_authored.scene");
    ASSERT_TRUE(WriteFile(authoredPath,
                          "[scene name=\"CameraKey\" version=1]\n\n"
                          "[entity id=\"cam\"]\n"
                          "Camera.autoExposureMaxEv = 16\n"
                          "Camera.autoExposureKey = 0.18\n"));
    ECS::World w2;
    Scene::SceneReadOptions opts{};
    const Scene::SceneInstantiateResult readResult = Scene::ReadSceneInto(w2, authoredPath, opts);
    ASSERT_TRUE(readResult);
    const Scene::SceneDegradation& degradation = readResult.Degradation;
    ASSERT_EQ(degradation.skips.size(), 1u);
    EXPECT_EQ(degradation.skips[0].component, "Camera");
    EXPECT_EQ(degradation.skips[0].field, "autoExposureKey");
    const auto cam = FindByTag(w2, "cam");
    ASSERT_TRUE(cam.IsValid());
    const auto* camera = w2.GetComponent<Components::Camera>(cam);
    ASSERT_NE(camera, nullptr) << "the other Camera fields still apply";
    EXPECT_FLOAT_EQ(camera->AutoExposureMaxEv, 16.0f);
}

// The camera's Auto meter is saved by name and read back; a camera that never set it meters the
// picture.
TEST(SceneIO, SaveThenLoad_RoundTripCameraAutoExposureMeterByName)
{
    const auto scenePath = MakeTempPath("camera_meter.scene");
    ECS::World w1;
    const ECS::EntityHandle e = w1.CreateEntity();
    ASSERT_TRUE(e.IsValid());
    w1.AddComponentImmediate(e, Components::MakeSceneEntityTag("cam"));
    Components::Camera lights{};
    lights.AutoExposureMeter = Components::ExposureMeter::Lights;
    w1.AddComponentImmediate(e, lights);
    ASSERT_TRUE(Scene::WriteSceneFile(w1, scenePath, Scene::SceneWriteOptions{}));
    std::string saved;
    ASSERT_TRUE(ReadFile(scenePath, saved));
    EXPECT_NE(saved.find("Camera.autoExposureMeter = lights"), std::string::npos) << saved;

    ECS::World w2;
    ASSERT_TRUE(Scene::ReadSceneInto(w2, scenePath, Scene::SceneReadOptions{}));
    const auto cam = FindByTag(w2, "cam");
    ASSERT_TRUE(cam.IsValid());
    const auto* camera = w2.GetComponent<Components::Camera>(cam);
    ASSERT_NE(camera, nullptr);
    EXPECT_EQ(camera->AutoExposureMeter, Components::ExposureMeter::Lights);

    const auto authoredPath = MakeTempPath("camera_meter_picture.scene");
    ASSERT_TRUE(WriteFile(authoredPath,
                          "[scene name=\"CameraMeter\" version=1]\n\n"
                          "[entity id=\"cam\"]\n"
                          "Camera.autoExposureMeter = picture\n"));
    ECS::World w3;
    ASSERT_TRUE(Scene::ReadSceneInto(w3, authoredPath, Scene::SceneReadOptions{}));
    const auto* picture = w3.GetComponent<Components::Camera>(FindByTag(w3, "cam"));
    ASSERT_NE(picture, nullptr);
    EXPECT_EQ(picture->AutoExposureMeter, Components::ExposureMeter::Picture);
}

// A meter that is neither name is refused with the fix in the message; the camera's other fields
// still apply and the meter keeps its default.
TEST(SceneIO, Load_CameraAutoExposureMeterRefusesAnUnknownName)
{
    const auto authoredPath = MakeTempPath("camera_meter_unknown.scene");
    ASSERT_TRUE(WriteFile(authoredPath,
                          "[scene name=\"CameraMeter\" version=1]\n\n"
                          "[entity id=\"cam\"]\n"
                          "Camera.autoExposureMaxEv = 16\n"
                          "Camera.autoExposureMeter = scenelight\n"));
    ECS::World world;
    Scene::SceneReadOptions opts{};
    const Scene::SceneInstantiateResult readResult = Scene::ReadSceneInto(world, authoredPath, opts);
    ASSERT_TRUE(readResult);
    const Scene::SceneDegradation& degradation = readResult.Degradation;
    ASSERT_EQ(degradation.skips.size(), 1u);
    EXPECT_EQ(degradation.skips[0].field, "autoExposureMeter");
    EXPECT_NE(degradation.skips[0].message.find("expected picture or lights"), std::string::npos)
        << degradation.skips[0].message;
    const auto* camera = world.GetComponent<Components::Camera>(FindByTag(world, "cam"));
    ASSERT_NE(camera, nullptr);
    EXPECT_FLOAT_EQ(camera->AutoExposureMaxEv, 16.0f);
    EXPECT_EQ(camera->AutoExposureMeter, Components::ExposureMeter::Picture);
}

// The ambient gradient tint (a 3-color diffuse-irradiance wash over the baked irradiance)
// must survive save/load so an authored Synty-style ambient look is not lost on scene reload.
TEST(SceneIO, SaveThenLoad_RoundTripSkyAmbientGradientTint)
{
    const auto scenePath = MakeTempPath("sky_ambient_tint.scene");

    ECS::World w1;
    const ECS::EntityHandle e = w1.CreateEntity();
    ASSERT_TRUE(e.IsValid());
    w1.AddComponentImmediate(e, Components::MakeSceneEntityTag("sky"));

    Components::SkyEnvironment s{};
    s.AmbientTintSky.r = 0.62f;    s.AmbientTintSky.g = 0.30f;    s.AmbientTintSky.b = 0.85f;    // purple
    s.AmbientTintEquator.r = 0.90f; s.AmbientTintEquator.g = 0.20f; s.AmbientTintEquator.b = 0.55f; // magenta
    s.AmbientTintGround.r = 0.10f;  s.AmbientTintGround.g = 0.70f;  s.AmbientTintGround.b = 0.80f;  // cyan
    w1.AddComponentImmediate(e, s);

    ASSERT_TRUE(Scene::WriteSceneFile(w1, scenePath, Scene::SceneWriteOptions{}));

    ECS::World w2;
    ASSERT_TRUE(Scene::ReadSceneInto(w2, scenePath, Scene::SceneReadOptions{}));
    auto e2 = FindByTag(w2, "sky");
    ASSERT_TRUE(e2.IsValid());
    auto* s2 = w2.GetComponent<Components::SkyEnvironment>(e2);
    ASSERT_NE(s2, nullptr);
    EXPECT_FLOAT_EQ(s2->AmbientTintSky.r, 0.62f);
    EXPECT_FLOAT_EQ(s2->AmbientTintSky.g, 0.30f);
    EXPECT_FLOAT_EQ(s2->AmbientTintSky.b, 0.85f);
    EXPECT_FLOAT_EQ(s2->AmbientTintEquator.r, 0.90f);
    EXPECT_FLOAT_EQ(s2->AmbientTintEquator.g, 0.20f);
    EXPECT_FLOAT_EQ(s2->AmbientTintEquator.b, 0.55f);
    EXPECT_FLOAT_EQ(s2->AmbientTintGround.r, 0.10f);
    EXPECT_FLOAT_EQ(s2->AmbientTintGround.g, 0.70f);
    EXPECT_FLOAT_EQ(s2->AmbientTintGround.b, 0.80f);
}

// The stylistic sun size must survive save/load, and the 2D-only size has to stay a SEPARATE
// value: they are different quantities (a solid angle vs an NDC screen fraction) and the scene
// text carries both, so a parser that folded one into the other would silently resize a sky.
TEST(SceneIO, SaveThenLoad_RoundTripSkySunSize)
{
    const auto scenePath = MakeTempPath("sky_sun_size.scene");

    ECS::World w1;
    const ECS::EntityHandle e = w1.CreateEntity();
    ASSERT_TRUE(e.IsValid());
    w1.AddComponentImmediate(e, Components::MakeSceneEntityTag("sun"));

    Components::SkyEnvironment s{};
    s.SunSize = 2.75f;
    s.SunSize2D = 0.6f;
    w1.AddComponentImmediate(e, s);

    ASSERT_TRUE(Scene::WriteSceneFile(w1, scenePath, Scene::SceneWriteOptions{}));

    ECS::World w2;
    ASSERT_TRUE(Scene::ReadSceneInto(w2, scenePath, Scene::SceneReadOptions{}));
    auto e2 = FindByTag(w2, "sun");
    ASSERT_TRUE(e2.IsValid());
    auto* s2 = w2.GetComponent<Components::SkyEnvironment>(e2);
    ASSERT_NE(s2, nullptr);
    EXPECT_FLOAT_EQ(s2->SunSize, 2.75f);
    EXPECT_FLOAT_EQ(s2->SunSize2D, 0.6f);
}

// A scene authored before the lever existed carries no SunSize line, and must load as the
// physical sun rather than as a zero-initialised (invisible) one. Every shipped scene is in
// exactly this state until it is next re-saved.
TEST(SceneIO, Load_SkyWithoutSunSizeKeepsThePhysicalSun)
{
    const auto scenePath = MakeTempPath("sky_sun_size_absent.scene");
    const std::string src =
        "[scene name=\"NoSunSize\" version=1]\n"
        "\n"
        "[entity id=\"sky\"]\n"
        "SkyEnvironment.Enabled = true\n"
        "SkyEnvironment.SunSize2D = 1\n";
    ASSERT_TRUE(WriteFile(scenePath, src));

    ECS::World w;
    ASSERT_TRUE(Scene::ReadSceneInto(w, scenePath, Scene::SceneReadOptions{}));
    const auto loadedEntity = FindByTag(w, "sky");
    ASSERT_TRUE(loadedEntity.IsValid());
    const auto* sky = w.GetComponent<Components::SkyEnvironment>(loadedEntity);
    ASSERT_NE(sky, nullptr);
    EXPECT_FLOAT_EQ(sky->SunSize, 1.0f);
}

// The parser bounds the value the same way the system and the inspector do, so hand-edited
// scene text cannot hand the renderer a radius outside the authoring range.
TEST(SceneIO, Load_SkySunSizeIsClampedToTheAuthoringRange)
{
    const auto scenePath = MakeTempPath("sky_sun_size_clamped.scene");
    const std::string src =
        "[scene name=\"HugeSun\" version=1]\n"
        "\n"
        "[entity id=\"sky\"]\n"
        "SkyEnvironment.Enabled = true\n"
        "SkyEnvironment.SunSize = 500\n";
    ASSERT_TRUE(WriteFile(scenePath, src));

    ECS::World w;
    ASSERT_TRUE(Scene::ReadSceneInto(w, scenePath, Scene::SceneReadOptions{}));
    const auto loadedEntity = FindByTag(w, "sky");
    ASSERT_TRUE(loadedEntity.IsValid());
    const auto* sky = w.GetComponent<Components::SkyEnvironment>(loadedEntity);
    ASSERT_NE(sky, nullptr);
    EXPECT_FLOAT_EQ(sky->SunSize, Components::kSunSizeMax);
}

// The sun path's site survives save and load; a scene that does not author it loads at the
// default latitude on the March equinox; hand-edited values outside the meaningful range are
// brought back into it rather than handed to the solar maths; and a value that is not finite
// (1e39 overflows a float to infinity) falls back to the default latitude rather than being
// clamped to a pole.
TEST(SceneIO, SaveThenLoad_RoundTripSkySunPathAndSanitizes)
{
    const auto scenePath = MakeTempPath("sky_sun_path.scene");

    ECS::World w1;
    const ECS::EntityHandle e = w1.CreateEntity();
    ASSERT_TRUE(e.IsValid());
    w1.AddComponentImmediate(e, Components::MakeSceneEntityTag("sky"));
    Components::SkyEnvironment s{};
    s.Latitude = -33.9f;
    s.DayOfYear = 355;
    s.NorthHeading = 123.5f;
    w1.AddComponentImmediate(e, s);
    ASSERT_TRUE(Scene::WriteSceneFile(w1, scenePath, Scene::SceneWriteOptions{}));

    ECS::World w2;
    ASSERT_TRUE(Scene::ReadSceneInto(w2, scenePath, Scene::SceneReadOptions{}));
    const auto e2 = FindByTag(w2, "sky");
    ASSERT_TRUE(e2.IsValid());
    const auto* s2 = w2.GetComponent<Components::SkyEnvironment>(e2);
    ASSERT_NE(s2, nullptr);
    EXPECT_FLOAT_EQ(s2->Latitude, -33.9f);
    EXPECT_EQ(s2->DayOfYear, 355);
    EXPECT_FLOAT_EQ(s2->NorthHeading, 123.5f);

    struct Case
    {
        const char* Lines;
        float Latitude;
        int32_t Day;
        float North = 0.0f;
    };
    const float defaultLatitude = Components::SkyEnvironment{}.Latitude;
    for (const Case c : {Case{"", defaultLatitude, Rendering::kMarchEquinoxDay},
                         Case{"SkyEnvironment.Latitude = 200\nSkyEnvironment.DayOfYear = 0\n", 90.0f, 1},
                         Case{"SkyEnvironment.Latitude = -91.5\nSkyEnvironment.DayOfYear = 999\n", -90.0f, 365},
                         Case{"SkyEnvironment.Latitude = 1e39\n", defaultLatitude, Rendering::kMarchEquinoxDay},
                         Case{"SkyEnvironment.NorthHeading = -90\n", defaultLatitude, Rendering::kMarchEquinoxDay, 270.0f},
                         Case{"SkyEnvironment.NorthHeading = 720.5\n", defaultLatitude, Rendering::kMarchEquinoxDay, 0.5f},
                         Case{"SkyEnvironment.NorthHeading = 1e39\n", defaultLatitude, Rendering::kMarchEquinoxDay, 0.0f}})
    {
        const auto path = MakeTempPath("sky_sun_path_sanitised.scene");
        ASSERT_TRUE(WriteFile(path, std::string("[scene name=\"SunPath\" version=1]\n\n[entity id=\"sky\"]\n"
                                                "SkyEnvironment.Enabled = true\n") +
                                        c.Lines));
        ECS::World w;
        ASSERT_TRUE(Scene::ReadSceneInto(w, path, Scene::SceneReadOptions{})) << c.Lines;
        const auto* sky = w.GetComponent<Components::SkyEnvironment>(FindByTag(w, "sky"));
        ASSERT_NE(sky, nullptr) << c.Lines;
        EXPECT_FLOAT_EQ(sky->Latitude, c.Latitude) << c.Lines;
        EXPECT_EQ(sky->DayOfYear, c.Day) << c.Lines;
        EXPECT_FLOAT_EQ(sky->NorthHeading, c.North) << c.Lines;
    }
}

// The Sun path choice and the Custom path's fields survive save and load, and so do the Earth
// fields while Custom is chosen: switching is lossless across a save too. Hand-edited values are
// brought into range, and a SunPath token this build does not know loads as Earth rather than
// failing the scene.
TEST(SceneIO, SkyCustomSunPathRoundTripsAndSanitizes)
{
    const auto scenePath = MakeTempPath("sky_custom_sun_path.scene");

    ECS::World w1;
    const ECS::EntityHandle e = w1.CreateEntity();
    ASSERT_TRUE(e.IsValid());
    w1.AddComponentImmediate(e, Components::MakeSceneEntityTag("sky"));
    Components::SkyEnvironment s{};
    s.SunPath = Components::SkySunPathKind::Custom;
    s.Latitude = 51.5f;
    s.DayOfYear = 172;
    s.NorthHeading = 15.0f;
    s.CustomAxisHeading = 250.0f;
    s.CustomAxisAltitude = 70.0f;
    s.CustomNoonHeight = 25.0f;
    w1.AddComponentImmediate(e, s);
    ASSERT_TRUE(Scene::WriteSceneFile(w1, scenePath, Scene::SceneWriteOptions{}));

    ECS::World w2;
    ASSERT_TRUE(Scene::ReadSceneInto(w2, scenePath, Scene::SceneReadOptions{}));
    const auto* s2 = w2.GetComponent<Components::SkyEnvironment>(FindByTag(w2, "sky"));
    ASSERT_NE(s2, nullptr);
    EXPECT_EQ(s2->SunPath, Components::SkySunPathKind::Custom);
    EXPECT_FLOAT_EQ(s2->Latitude, 51.5f);
    EXPECT_EQ(s2->DayOfYear, 172);
    EXPECT_FLOAT_EQ(s2->NorthHeading, 15.0f);
    EXPECT_FLOAT_EQ(s2->CustomAxisHeading, 250.0f);
    EXPECT_FLOAT_EQ(s2->CustomAxisAltitude, 70.0f);
    EXPECT_FLOAT_EQ(s2->CustomNoonHeight, 25.0f);

    struct Case
    {
        const char* Lines;
        Components::SkySunPathKind Path;
        float AxisHeading;
        float AxisAltitude;
        float NoonHeight;
    };
    const Case cases[] = {
        {"", Components::SkySunPathKind::Earth, 0.0f, 0.0f, 90.0f},
        {"SkyEnvironment.SunPath = custom\n", Components::SkySunPathKind::Custom, 0.0f, 0.0f, 90.0f},
        {"SkyEnvironment.SunPath = \"Custom\"\n", Components::SkySunPathKind::Custom, 0.0f, 0.0f, 90.0f},
        {"SkyEnvironment.SunPath = Martian\n", Components::SkySunPathKind::Earth, 0.0f, 0.0f, 90.0f},
        // A noon height under the horizon is stored as written: the clamp that depends on the axis is
        // applied at use, and an axis tilted up reaches it.
        {"SkyEnvironment.CustomAxisHeading = -30\nSkyEnvironment.CustomAxisAltitude = 120\n"
         "SkyEnvironment.CustomNoonHeight = -5\n",
         Components::SkySunPathKind::Earth, 330.0f, 90.0f, -5.0f},
        {"SkyEnvironment.CustomAxisHeading = 1e39\nSkyEnvironment.CustomAxisAltitude = 1e39\n"
         "SkyEnvironment.CustomNoonHeight = 1e39\n",
         Components::SkySunPathKind::Earth, 0.0f, 0.0f, 90.0f},
        {"SkyEnvironment.CustomNoonHeight = 400\n", Components::SkySunPathKind::Earth, 0.0f, 0.0f, 270.0f},
        {"SkyEnvironment.CustomNoonHeight = -100\n", Components::SkySunPathKind::Earth, 0.0f, 0.0f, -90.0f},
    };
    for (const Case& c : cases)
    {
        const auto path = MakeTempPath("sky_custom_sun_path_sanitised.scene");
        ASSERT_TRUE(WriteFile(path, std::string("[scene name=\"SunPath\" version=1]\n\n[entity id=\"sky\"]\n"
                                                "SkyEnvironment.Enabled = true\n") +
                                        c.Lines));
        ECS::World w;
        ASSERT_TRUE(Scene::ReadSceneInto(w, path, Scene::SceneReadOptions{})) << c.Lines;
        const auto* sky = w.GetComponent<Components::SkyEnvironment>(FindByTag(w, "sky"));
        ASSERT_NE(sky, nullptr) << c.Lines;
        EXPECT_EQ(sky->SunPath, c.Path) << c.Lines;
        EXPECT_FLOAT_EQ(sky->CustomAxisHeading, c.AxisHeading) << c.Lines;
        EXPECT_FLOAT_EQ(sky->CustomAxisAltitude, c.AxisAltitude) << c.Lines;
        EXPECT_FLOAT_EQ(sky->CustomNoonHeight, c.NoonHeight) << c.Lines;
    }
}

TEST(SceneIO, SaveThenLoad_RoundTripSkyGradientMode)
{
    const auto scenePath = MakeTempPath("sky_gradient_mode.scene");

    ECS::World w1;
    const ECS::EntityHandle e = w1.CreateEntity();
    ASSERT_TRUE(e.IsValid());
    w1.AddComponentImmediate(e, Components::MakeSceneEntityTag("grad"));

    Components::SkyEnvironment s{};
    s.Mode = Components::SkyMode::Gradient;
    s.GradientSkyTopColor.r = 0.10f;    s.GradientSkyTopColor.g = 0.35f;    s.GradientSkyTopColor.b = 0.90f;
    s.GradientSkyHorizonColor.r = 0.85f; s.GradientSkyHorizonColor.g = 0.55f; s.GradientSkyHorizonColor.b = 0.40f;
    s.GradientSkyBottomColor.r = 0.05f;  s.GradientSkyBottomColor.g = 0.06f;  s.GradientSkyBottomColor.b = 0.08f;
    s.GradientSkyIntensity = 6500.0f;
    w1.AddComponentImmediate(e, s);

    ASSERT_TRUE(Scene::WriteSceneFile(w1, scenePath, Scene::SceneWriteOptions{}));

    ECS::World w2;
    ASSERT_TRUE(Scene::ReadSceneInto(w2, scenePath, Scene::SceneReadOptions{}));
    auto e2 = FindByTag(w2, "grad");
    ASSERT_TRUE(e2.IsValid());
    auto* s2 = w2.GetComponent<Components::SkyEnvironment>(e2);
    ASSERT_NE(s2, nullptr);
    EXPECT_EQ(s2->Mode, Components::SkyMode::Gradient);
    EXPECT_FLOAT_EQ(s2->GradientSkyTopColor.r, 0.10f);
    EXPECT_FLOAT_EQ(s2->GradientSkyTopColor.g, 0.35f);
    EXPECT_FLOAT_EQ(s2->GradientSkyTopColor.b, 0.90f);
    EXPECT_FLOAT_EQ(s2->GradientSkyHorizonColor.r, 0.85f);
    EXPECT_FLOAT_EQ(s2->GradientSkyHorizonColor.g, 0.55f);
    EXPECT_FLOAT_EQ(s2->GradientSkyHorizonColor.b, 0.40f);
    EXPECT_FLOAT_EQ(s2->GradientSkyBottomColor.r, 0.05f);
    EXPECT_FLOAT_EQ(s2->GradientSkyBottomColor.g, 0.06f);
    EXPECT_FLOAT_EQ(s2->GradientSkyBottomColor.b, 0.08f);
    EXPECT_FLOAT_EQ(s2->GradientSkyIntensity, 6500.0f);
}

// The gradient-sky colors and the ambient tints are colors in memory and three numbers in the
// scene text: a load and a save give back the authored lines unchanged.
TEST(SceneIO, SkyGradientColorsAndAmbientTintsResaveAsTheirAuthoredText)
{
    constexpr const char* kColorLines[] = {
        "SkyEnvironment.AmbientTintSky = (0.75, 0.5, 0.25)\n",
        "SkyEnvironment.AmbientTintEquator = (1, 0.5, 0.25)\n",
        "SkyEnvironment.AmbientTintGround = (0.25, 0.75, 1)\n",
        "SkyEnvironment.GradientSkyTopColor = (0.25, 0.5, 0.75)\n",
        "SkyEnvironment.GradientSkyHorizonColor = (0.125, 0.375, 0.625)\n",
        "SkyEnvironment.GradientSkyBottomColor = (0.5, 0.25, 0.125)\n",
    };
    std::string text = "[scene name=\"SkyColors\" version=1]\n\n[entity id=\"sky\"]\n";
    for (const char* line : kColorLines)
        text += line;
    const auto scenePath = MakeTempPath("sky_color_text.scene");
    ASSERT_TRUE(WriteFile(scenePath, text));
    ECS::World world;
    Scene::SceneReadOptions opts{};
    const Scene::SceneInstantiateResult readResult = Scene::ReadSceneInto(world, scenePath, opts);
    ASSERT_TRUE(readResult);
    const Scene::SceneDegradation& degradation = readResult.Degradation;
    EXPECT_TRUE(degradation.skips.empty()) << degradation.skips.size() << " skip(s)";

    const auto resavedPath = MakeTempPath("sky_color_text_resaved.scene");
    ASSERT_TRUE(Scene::WriteSceneFile(world, resavedPath, Scene::SceneWriteOptions{}));
    std::string saved;
    ASSERT_TRUE(ReadFile(resavedPath, saved));
    for (const char* line : kColorLines)
        EXPECT_NE(saved.find(line), std::string::npos) << line << saved;
}

// The opt-in AmbientLight floor (mode enum + flat/gradient colors + intensity + affect-specular)
// must survive save/load so an authored night-fill is not lost on reload.
TEST(SceneIO, SaveThenLoad_RoundTripAmbientLightGradient)
{
    const auto scenePath = MakeTempPath("ambient_light_gradient.scene");

    ECS::World w1;
    const ECS::EntityHandle e = w1.CreateEntity();
    ASSERT_TRUE(e.IsValid());
    w1.AddComponentImmediate(e, Components::MakeSceneEntityTag("amb"));

    Components::AmbientLight a{};
    a.Mode = Components::AmbientLightMode::Gradient;
    a.SkyColor[0] = 0.20f;     a.SkyColor[1] = 0.12f;     a.SkyColor[2] = 0.35f;   // purple
    a.EquatorColor[0] = 0.30f; a.EquatorColor[1] = 0.10f; a.EquatorColor[2] = 0.28f;
    a.GroundColor[0] = 0.04f;  a.GroundColor[1] = 0.03f;  a.GroundColor[2] = 0.06f;
    a.Intensity = 60.0f;
    a.AffectSpecular = true;
    w1.AddComponentImmediate(e, a);

    ASSERT_TRUE(Scene::WriteSceneFile(w1, scenePath, Scene::SceneWriteOptions{}));

    ECS::World w2;
    ASSERT_TRUE(Scene::ReadSceneInto(w2, scenePath, Scene::SceneReadOptions{}));
    auto e2 = FindByTag(w2, "amb");
    ASSERT_TRUE(e2.IsValid());
    auto* a2 = w2.GetComponent<Components::AmbientLight>(e2);
    ASSERT_NE(a2, nullptr);
    EXPECT_EQ(a2->Mode, Components::AmbientLightMode::Gradient);
    EXPECT_FLOAT_EQ(a2->SkyColor[0], 0.20f);
    EXPECT_FLOAT_EQ(a2->SkyColor[1], 0.12f);
    EXPECT_FLOAT_EQ(a2->SkyColor[2], 0.35f);
    EXPECT_FLOAT_EQ(a2->EquatorColor[0], 0.30f);
    EXPECT_FLOAT_EQ(a2->GroundColor[2], 0.06f);
    EXPECT_FLOAT_EQ(a2->Intensity, 60.0f);
    EXPECT_TRUE(a2->AffectSpecular);
}

// Flat mode + defaults for the fields the gradient test does not exercise.
TEST(SceneIO, SaveThenLoad_RoundTripAmbientLightFlat)
{
    const auto scenePath = MakeTempPath("ambient_light_flat.scene");

    ECS::World w1;
    const ECS::EntityHandle e = w1.CreateEntity();
    ASSERT_TRUE(e.IsValid());
    w1.AddComponentImmediate(e, Components::MakeSceneEntityTag("amf"));

    Components::AmbientLight a{};
    a.Mode = Components::AmbientLightMode::Flat;
    a.Color[0] = 0.5f; a.Color[1] = 0.4f; a.Color[2] = 0.7f;
    a.Intensity = 120.0f;
    a.AffectSpecular = false;
    w1.AddComponentImmediate(e, a);

    ASSERT_TRUE(Scene::WriteSceneFile(w1, scenePath, Scene::SceneWriteOptions{}));

    ECS::World w2;
    ASSERT_TRUE(Scene::ReadSceneInto(w2, scenePath, Scene::SceneReadOptions{}));
    auto e2 = FindByTag(w2, "amf");
    ASSERT_TRUE(e2.IsValid());
    auto* a2 = w2.GetComponent<Components::AmbientLight>(e2);
    ASSERT_NE(a2, nullptr);
    EXPECT_EQ(a2->Mode, Components::AmbientLightMode::Flat);
    EXPECT_FLOAT_EQ(a2->Color[0], 0.5f);
    EXPECT_FLOAT_EQ(a2->Color[1], 0.4f);
    EXPECT_FLOAT_EQ(a2->Color[2], 0.7f);
    EXPECT_FLOAT_EQ(a2->Intensity, 120.0f);
    EXPECT_FALSE(a2->AffectSpecular);
}

// Opt-in on the SAVE side too: a world with no AmbientLight writes ZERO AmbientLight lines, so
// untouched scenes cannot silently grow (or default-in) an ambient floor on resave.
TEST(SceneIO, Save_WithoutAmbientLight_EmitsNoAmbientLightLines)
{
    const auto scenePath = MakeTempPath("ambient_light_optin.scene");

    ECS::World w1;
    const ECS::EntityHandle e = w1.CreateEntity();
    ASSERT_TRUE(e.IsValid());
    w1.AddComponentImmediate(e, Components::MakeSceneEntityTag("amn"));
    w1.AddComponentImmediate(e, Components::Transform{});

    ASSERT_TRUE(Scene::WriteSceneFile(w1, scenePath, Scene::SceneWriteOptions{}));

    std::string text;
    ASSERT_TRUE(ReadFile(scenePath, text));
    EXPECT_EQ(text.find("AmbientLight."), std::string::npos)
        << "component-less scene must not serialize any AmbientLight properties";
}

// Volume exposure modifiers (ExposureAdjustmentEffect) stack on the camera instead of owning
// exposure; the authored compensation and opt-in narrow-only clamps must survive save/load.
TEST(SceneIO, SaveThenLoad_RoundTripExposureAdjustmentEffect)
{
    const auto scenePath = MakeTempPath("exposure_adjust.scene");

    ECS::World w1;
    const ECS::EntityHandle e = w1.CreateEntity();
    ASSERT_TRUE(e.IsValid());
    w1.AddComponentImmediate(e, Components::MakeSceneEntityTag("vol"));
    w1.AddComponentImmediate(e, Components::PostProcessVolume{});
    Components::ExposureAdjustmentEffect adjust{};
    adjust.Compensation = -1.5f;
    adjust.ClampMin = true;
    adjust.MinEv = 7.5f;
    adjust.ClampMax = true;
    adjust.MaxEv = 12.0f;
    w1.AddComponentImmediate(e, adjust);
    ASSERT_TRUE(Scene::WriteSceneFile(w1, scenePath, Scene::SceneWriteOptions{}));

    ECS::World w2;
    ASSERT_TRUE(Scene::ReadSceneInto(w2, scenePath, Scene::SceneReadOptions{}));
    auto e2 = FindByTag(w2, "vol");
    ASSERT_TRUE(e2.IsValid());
    auto* a2 = w2.GetComponent<Components::ExposureAdjustmentEffect>(e2);
    ASSERT_NE(a2, nullptr);
    EXPECT_TRUE(a2->Enabled);
    EXPECT_FLOAT_EQ(a2->Compensation, -1.5f);
    EXPECT_TRUE(a2->ClampMin);
    EXPECT_FLOAT_EQ(a2->MinEv, 7.5f);
    EXPECT_TRUE(a2->ClampMax);
    EXPECT_FLOAT_EQ(a2->MaxEv, 12.0f);
}

// The volume's look is stored by name, so reordering the enum cannot change what a saved scene
// means; every look round-trips.
TEST(SceneIO, PostProcessVolumeLookIsSavedAndLoadedByName)
{
    for (const Components::Look look : {Components::Look::Neutral, Components::Look::Filmic,
                                        Components::Look::Photographic})
    {
        const std::string name(Components::LookName(look));
        const auto scenePath = MakeTempPath(("volume_look_" + name + ".scene").c_str());
        ECS::World w1;
        const ECS::EntityHandle e = w1.CreateEntity();
        ASSERT_TRUE(e.IsValid());
        w1.AddComponentImmediate(e, Components::MakeSceneEntityTag("lok"));
        Components::PostProcessVolume volume{};
        volume.Look = look;
        w1.AddComponentImmediate(e, volume);
        ASSERT_TRUE(Scene::WriteSceneFile(w1, scenePath, Scene::SceneWriteOptions{}));

        std::string saved;
        ASSERT_TRUE(ReadFile(scenePath, saved));
        EXPECT_NE(saved.find("PostProcessVolume.look = " + name + "\n"), std::string::npos) << saved;
        EXPECT_EQ(saved.find("PostProcessVolume.tonemap"), std::string::npos) << saved;

        ECS::World w2;
        Scene::SceneReadOptions opts{};
        const Scene::SceneInstantiateResult readResult = Scene::ReadSceneInto(w2, scenePath, opts);
        ASSERT_TRUE(readResult);
        const Scene::SceneDegradation& degradation = readResult.Degradation;
        EXPECT_TRUE(degradation.skips.empty()) << name << ": " << degradation.skips.size() << " skip(s)";
        const auto e2 = FindByTag(w2, "lok");
        ASSERT_TRUE(e2.IsValid());
        const auto* loaded = w2.GetComponent<Components::PostProcessVolume>(e2);
        ASSERT_NE(loaded, nullptr);
        EXPECT_EQ(loaded->Look, look) << name;
    }
}

// A volume requires a Transform. A scene saved with a volume on an entity with no Transform loads with the
// identity Transform on that entity, and the next save writes it.
TEST(SceneIO, AVolumeSavedWithoutATransformLoadsWithTheIdentityTransform)
{
    const auto path = MakeTempPath("volume_without_transform.scene");
    ASSERT_TRUE(WriteFile(path,
                          "[scene name=\"VolumeWithoutTransform\" version=1]\n\n"
                          "[entity id=\"vol\"]\n"
                          "PostProcessVolume.isGlobal = true\n"));
    ECS::World world;
    ASSERT_TRUE(Scene::ReadSceneInto(world, path, Scene::SceneReadOptions{}));
    const ECS::EntityHandle volume = FindByTag(world, "vol");
    ASSERT_NE(world.GetComponent<Components::PostProcessVolume>(volume), nullptr);
    const auto* transform = world.GetComponent<Components::Transform>(volume);
    ASSERT_NE(transform, nullptr);
    const Components::Transform identity{};
    EXPECT_EQ(std::memcmp(transform, &identity, sizeof(identity)), 0);

    const auto resaved = MakeTempPath("volume_without_transform_resaved.scene");
    ASSERT_TRUE(Scene::WriteSceneFile(world, resaved, Scene::SceneWriteOptions{}));
    std::string saved;
    ASSERT_TRUE(ReadFile(resaved, saved));
    EXPECT_NE(saved.find("Transform.position"), std::string::npos) << saved;
}

// A look the engine does not have (Reinhard was an operator, never a look) keeps the default and
// records one skip whose message names the valid looks and the fix; the authored text is kept for
// the next save. The volume's other properties still apply.
TEST(SceneIO, PostProcessVolumeUnknownLookLoadsAsNeutralWithOneSkip)
{
    const auto scenePath = MakeTempPath("volume_look_unknown.scene");
    ASSERT_TRUE(WriteFile(scenePath,
                          "[scene name=\"UnknownLook\" version=1]\n\n"
                          "[entity id=\"ppv\"]\n"
                          "PostProcessVolume.priority = 3\n"
                          "PostProcessVolume.look = Reinhard\n"));
    ECS::World world;
    Scene::SceneReadOptions opts{};
    const Scene::SceneInstantiateResult loadResult = Scene::ReadSceneInto(world, scenePath, opts);
    ASSERT_TRUE(loadResult);
    const Scene::SceneDegradation& degradation = loadResult.Degradation;

    ASSERT_EQ(degradation.skips.size(), 1u);
    const Scene::SceneDegradation::Skip& skip = degradation.skips[0];
    EXPECT_EQ(skip.component, "PostProcessVolume");
    EXPECT_EQ(skip.field, "look");
    EXPECT_EQ(skip.message,
              "'Reinhard' is not a look; rendering Neutral. Valid looks: Neutral, Filmic (ACES 2), Photographic (AgX).");
    EXPECT_TRUE(skip.preserved) << "the authored line must survive a save";

    const auto e = FindByTag(world, "ppv");
    ASSERT_TRUE(e.IsValid());
    const auto* volume = world.GetComponent<Components::PostProcessVolume>(e);
    ASSERT_NE(volume, nullptr);
    EXPECT_EQ(volume->Look, Components::Look::Neutral);
    EXPECT_EQ(volume->Priority, 3);
}

// The star observer round-trips by name and the Core dial as StarCoreScale; a star key the sky does not
// have loads with the key skipped.
TEST(SceneIO, SkyEnvironmentStarObserverAndCoreScaleRoundTrip)
{
    const auto scenePath = MakeTempPath("sky_star_observer.scene");
    ASSERT_TRUE(WriteFile(scenePath,
                          "[scene name=\"StarObserver\" version=1]\n\n"
                          "[entity id=\"sky\"]\n"
                          "SkyEnvironment.StarCoreScale = 1.5\n"
                          "SkyEnvironment.StarObserver = Camera\n"
                          "SkyEnvironment.StarNotADial = 0.15\n"));
    ECS::World world;
    Scene::SceneReadOptions opts{};
    ASSERT_TRUE(Scene::ReadSceneInto(world, scenePath, opts));
    const auto* sky = world.GetComponent<Components::SkyEnvironment>(FindByTag(world, "sky"));
    ASSERT_NE(sky, nullptr);
    EXPECT_FLOAT_EQ(sky->StarCoreScale, 1.5f);
    EXPECT_EQ(sky->StarObserver, Components::StarObserverKind::Camera);

    const auto resavedPath = MakeTempPath("sky_star_observer_resaved.scene");
    ASSERT_TRUE(Scene::WriteSceneFile(world, resavedPath, Scene::SceneWriteOptions{}));
    std::string saved;
    ASSERT_TRUE(ReadFile(resavedPath, saved));
    EXPECT_NE(saved.find("SkyEnvironment.StarCoreScale = 1.5\n"), std::string::npos) << saved;
    EXPECT_NE(saved.find("SkyEnvironment.StarObserver = Camera\n"), std::string::npos) << saved;
    EXPECT_EQ(saved.find("StarNotADial"), std::string::npos) << saved;
}

// The falling star interval round-trips by name, loads clamped to its range, and a falling-star key
// the sky does not have is reported by name with the fix.
TEST(SceneIO, SkyEnvironmentFallingStarIntervalRoundTripsClampedAndAnUnknownKeyIsNamed)
{
    const auto scenePath = MakeTempPath("sky_falling_star_interval.scene");
    ASSERT_TRUE(WriteFile(scenePath,
                          "[scene name=\"FallingStars\" version=1]\n\n"
                          "[entity id=\"sky\"]\n"
                          "SkyEnvironment.FallingStarIntervalSeconds = 42\n"
                          "SkyEnvironment.FallingStarAmount = 0.3\n"));
    ECS::World world;
    Scene::SceneReadOptions opts{};
    const Scene::SceneInstantiateResult readResult = Scene::ReadSceneInto(world, scenePath, opts);
    const Scene::SceneDegradation& degradation = readResult.Degradation;
    ASSERT_TRUE(readResult) << readResult.Error->message;
    const auto* sky = world.GetComponent<Components::SkyEnvironment>(FindByTag(world, "sky"));
    ASSERT_NE(sky, nullptr);
    EXPECT_FLOAT_EQ(sky->FallingStarIntervalSeconds, 42.0f);
    ASSERT_EQ(degradation.skips.size(), 1u);
    EXPECT_EQ(degradation.skips[0].field, "FallingStarAmount");
    EXPECT_EQ(degradation.skips[0].message,
              "SkyEnvironment has no field named 'FallingStarAmount': delete the line or correct the spelling");

    const auto resavedPath = MakeTempPath("sky_falling_star_interval_resaved.scene");
    ASSERT_TRUE(Scene::WriteSceneFile(world, resavedPath, Scene::SceneWriteOptions{}));
    std::string saved;
    ASSERT_TRUE(ReadFile(resavedPath, saved));
    EXPECT_NE(saved.find("SkyEnvironment.FallingStarIntervalSeconds = 42\n"), std::string::npos) << saved;
    EXPECT_EQ(saved.find("FallingStarAmount"), std::string::npos) << saved;

    struct Case
    {
        const char* Authored;
        float Loaded;
    };
    for (const Case& c : {Case{"0.1", Components::kFallingStarIntervalMinSeconds},
                          Case{"1000", Components::kFallingStarIntervalMaxSeconds}})
    {
        const auto clampPath = MakeTempPath("sky_falling_star_interval_clamp.scene");
        ASSERT_TRUE(WriteFile(clampPath, std::string("[scene name=\"FallingStars\" version=1]\n\n"
                                                     "[entity id=\"sky\"]\n"
                                                     "SkyEnvironment.FallingStarIntervalSeconds = ") +
                                             c.Authored + "\n"));
        ECS::World clampWorld;
        ASSERT_TRUE(Scene::ReadSceneInto(clampWorld, clampPath, Scene::SceneReadOptions{}));
        const auto* clamped = clampWorld.GetComponent<Components::SkyEnvironment>(FindByTag(clampWorld, "sky"));
        ASSERT_NE(clamped, nullptr);
        EXPECT_FLOAT_EQ(clamped->FallingStarIntervalSeconds, c.Loaded) << c.Authored;
    }
}

// Scene lines with keys that the volume does not have (nightTintStrength, nightTintColor) take the loader's
// unknown-property skip; the rest of the volume applies, and a save writes neither line.
TEST(SceneIO, PostProcessVolumeNightTintLinesAreUnknownFields)
{
    const auto scenePath = MakeTempPath("volume_night_tint.scene");
    ASSERT_TRUE(WriteFile(scenePath,
                          "[scene name=\"NightTint\" version=1]\n\n"
                          "[entity id=\"ppv\"]\n"
                          "PostProcessVolume.priority = 3\n"
                          "PostProcessVolume.nightTintStrength = 0.5\n"
                          "PostProcessVolume.nightTintColor = (0.25, 0.5, 1)\n"));
    ECS::World world;
    Scene::SceneReadOptions opts{};
    const Scene::SceneInstantiateResult readResult = Scene::ReadSceneInto(world, scenePath, opts);
    ASSERT_TRUE(readResult);
    const Scene::SceneDegradation& degradation = readResult.Degradation;

    ASSERT_EQ(degradation.skips.size(), 2u);
    EXPECT_EQ(degradation.skips[0].component, "PostProcessVolume");
    EXPECT_EQ(degradation.skips[0].field, "nightTintStrength");
    EXPECT_EQ(degradation.skips[1].field, "nightTintColor");
    const auto* volume = world.GetComponent<Components::PostProcessVolume>(FindByTag(world, "ppv"));
    ASSERT_NE(volume, nullptr);
    EXPECT_EQ(volume->Priority, 3);

    const auto resavedPath = MakeTempPath("volume_night_tint_resaved.scene");
    ASSERT_TRUE(Scene::WriteSceneFile(world, resavedPath, Scene::SceneWriteOptions{}));
    std::string saved;
    ASSERT_TRUE(ReadFile(resavedPath, saved));
    EXPECT_NE(saved.find("PostProcessVolume.priority = 3\n"), std::string::npos) << saved;
    EXPECT_EQ(saved.find("nightTint"), std::string::npos) << saved;
}

// The numbered `tonemap` property no longer exists: a scene that still carries it takes the
// loader's ordinary unknown-property skip and renders with the default look.
TEST(SceneIO, PostProcessVolumeNumberedTonemapLoadsAsNeutralWithOneSkip)
{
    const auto scenePath = MakeTempPath("volume_numbered_tonemap.scene");
    ASSERT_TRUE(WriteFile(scenePath,
                          "[scene name=\"NumberedTonemap\" version=1]\n\n"
                          "[entity id=\"ppv\"]\n"
                          "PostProcessVolume.priority = 2\n"
                          "PostProcessVolume.tonemap = 0\n"));
    ECS::World world;
    Scene::SceneReadOptions opts{};
    const Scene::SceneInstantiateResult sceneRead = Scene::ReadSceneInto(world, scenePath, opts);
    ASSERT_TRUE(sceneRead);
    const Scene::SceneDegradation& degradation = sceneRead.Degradation;

    ASSERT_EQ(degradation.skips.size(), 1u);
    EXPECT_EQ(degradation.skips[0].component, "PostProcessVolume");
    EXPECT_EQ(degradation.skips[0].field, "tonemap");
    EXPECT_FALSE(degradation.skips[0].message.empty());
    EXPECT_FALSE(degradation.skips[0].preserved)
        << "no property is written for an unknown key, so the next save drops the line";

    const auto e = FindByTag(world, "ppv");
    ASSERT_TRUE(e.IsValid());
    const auto* volume = world.GetComponent<Components::PostProcessVolume>(e);
    ASSERT_NE(volume, nullptr);
    EXPECT_EQ(volume->Look, Components::Look::Neutral);
    EXPECT_EQ(volume->Priority, 2);
}

// Exposure belongs to the camera: the volume's old exposure keys are not properties of the
// volume, so each takes the ordinary skip instead of being accepted and dropped in silence.
TEST(SceneIO, PostProcessVolumeExposureKeysAreRecordedSkips)
{
    constexpr const char* kKeys[] = {"exposure",   "exposureControl", "manualExposureEV",
                                     "aperture",   "shutterTime",     "iso",
                                     "autoExposureSpeedUp", "autoExposureSpeedDown"};
    std::string text = "[scene name=\"VolumeExposureKeys\" version=1]\n\n[entity id=\"ppv\"]\n"
                       "PostProcessVolume.priority = 5\n";
    for (const char* key : kKeys)
        text += std::string("PostProcessVolume.") + key + " = 1\n";
    const auto scenePath = MakeTempPath("volume_exposure_keys.scene");
    ASSERT_TRUE(WriteFile(scenePath, text));

    ECS::World world;
    Scene::SceneReadOptions opts{};
    const Scene::SceneInstantiateResult readResult = Scene::ReadSceneInto(world, scenePath, opts);
    ASSERT_TRUE(readResult);
    const Scene::SceneDegradation& degradation = readResult.Degradation;

    ASSERT_EQ(degradation.skips.size(), std::size(kKeys));
    for (std::size_t i = 0; i < std::size(kKeys); ++i)
    {
        EXPECT_EQ(degradation.skips[i].component, "PostProcessVolume");
        EXPECT_EQ(degradation.skips[i].field, kKeys[i]);
    }
    const auto e = FindByTag(world, "ppv");
    ASSERT_TRUE(e.IsValid());
    const auto* volume = world.GetComponent<Components::PostProcessVolume>(e);
    ASSERT_NE(volume, nullptr);
    EXPECT_EQ(volume->Priority, 5) << "the volume's own properties still apply";
    EXPECT_EQ(world.GetComponent<Components::ExposureAdjustmentEffect>(e), nullptr)
        << "none of these keys authors an exposure adjustment";
}

// VignetteEffect round-trips every authored field.
TEST(SceneIO, SaveThenLoad_RoundTripVignetteEffect)
{
    const auto scenePath = MakeTempPath("vignette.scene");

    ECS::World w1;
    const ECS::EntityHandle e = w1.CreateEntity();
    ASSERT_TRUE(e.IsValid());
    w1.AddComponentImmediate(e, Components::MakeSceneEntityTag("vig"));
    w1.AddComponentImmediate(e, Components::PostProcessVolume{});
    Components::VignetteEffect vig{};
    vig.Intensity = 0.2f;
    vig.Smoothness = 0.2f;
    vig.Rounded = true;
    vig.StackOrder = 3;
    vig.Color.r = 0.1f;
    vig.Color.g = 0.0f;
    vig.Color.b = 0.2f;
    w1.AddComponentImmediate(e, vig);
    ASSERT_TRUE(Scene::WriteSceneFile(w1, scenePath, Scene::SceneWriteOptions{}));

    ECS::World w2;
    ASSERT_TRUE(Scene::ReadSceneInto(w2, scenePath, Scene::SceneReadOptions{}));
    auto e2 = FindByTag(w2, "vig");
    ASSERT_TRUE(e2.IsValid());
    auto* v2 = w2.GetComponent<Components::VignetteEffect>(e2);
    ASSERT_NE(v2, nullptr);
    EXPECT_TRUE(v2->Enabled);
    EXPECT_FLOAT_EQ(v2->Intensity, 0.2f);
    EXPECT_FLOAT_EQ(v2->Smoothness, 0.2f);
    EXPECT_TRUE(v2->Rounded);
    EXPECT_EQ(v2->StackOrder, 3);
    EXPECT_FLOAT_EQ(v2->Color.r, 0.1f);
    EXPECT_FLOAT_EQ(v2->Color.g, 0.0f);
    EXPECT_FLOAT_EQ(v2->Color.b, 0.2f);
}

TEST(SceneIO, ShadowDistanceFadeAuthoredRangeRoundTrips)
{
    const auto source = MakeTempPath("shadow_fade_authored.scene");
    const auto saved = MakeTempPath("shadow_fade_saved.scene");
    struct Case { const char* Input; const char* Expected; };
    const Case cases[] = {{"0", "0"}, {"0.25", "0.25"}, {"-0.5", "0"}, {"1.5", "0.5"}};
    for (const Case& test : cases)
    {
        SCOPED_TRACE(test.Input);
        ASSERT_TRUE(WriteFile(source,
            std::string("[scene name=\"Shadow Fade\" version=1]\n\n[entity id=\"shadow\"]\n") +
            "PostProcessVolume.isGlobal = true\nShadowSettingsEffect.enabled = true\n" +
            "ShadowSettingsEffect.distanceFadeFraction = " + test.Input + "\n"));
        ECS::World world;
        ASSERT_TRUE(Scene::ReadSceneInto(world, source, Scene::SceneReadOptions{}));
        ASSERT_TRUE(Scene::WriteSceneFile(world, saved, Scene::SceneWriteOptions{}));
        std::string text;
        ASSERT_TRUE(ReadFile(saved, text));
        EXPECT_NE(text.find(std::string("ShadowSettingsEffect.distanceFadeFraction = ") + test.Expected + "\n"),
                  std::string::npos) << text;
    }
}

// ShadowSettingsEffect round-trips its authored fields (per-volume directional shadow override);
// DistanceFadeFraction and its clamp are pinned by ShadowDistanceFadeAuthoredRangeRoundTrips.
TEST(SceneIO, SaveThenLoad_RoundTripShadowSettingsEffect)
{
    const auto scenePath = MakeTempPath("shadow_settings.scene");

    ECS::World w1;
    const ECS::EntityHandle e = w1.CreateEntity();
    ASSERT_TRUE(e.IsValid());
    w1.AddComponentImmediate(e, Components::MakeSceneEntityTag("shd"));
    w1.AddComponentImmediate(e, Components::PostProcessVolume{});
    Components::ShadowSettingsEffect shadow{};
    shadow.Enabled = true;
    shadow.Mode = Components::DirectionalShadowMode::RayTraced;
    shadow.RayTracedQuality = Components::RayTracedShadowQuality::Quality;
    shadow.Filter = Components::DirectionalShadowFilter::MSM4;
    shadow.MaxShadowDistance = 50.0f;
    shadow.SplitLambda = 0.45f;
    shadow.DepthBias = 0.0002f;
    shadow.NormalBias = 0.5f;
    shadow.ScreenSpaceShadows = true;
    shadow.ScreenSpaceShadowThickness = 0.012f;
    w1.AddComponentImmediate(e, shadow);
    ASSERT_TRUE(Scene::WriteSceneFile(w1, scenePath, Scene::SceneWriteOptions{}));

    ECS::World w2;
    ASSERT_TRUE(Scene::ReadSceneInto(w2, scenePath, Scene::SceneReadOptions{}));
    auto e2 = FindByTag(w2, "shd");
    ASSERT_TRUE(e2.IsValid());
    auto* s2 = w2.GetComponent<Components::ShadowSettingsEffect>(e2);
    ASSERT_NE(s2, nullptr);
    EXPECT_TRUE(s2->Enabled);
    EXPECT_EQ(s2->Mode, Components::DirectionalShadowMode::RayTraced);
    EXPECT_EQ(s2->RayTracedQuality, Components::RayTracedShadowQuality::Quality);
    EXPECT_EQ(s2->Filter, Components::DirectionalShadowFilter::MSM4);
    EXPECT_FLOAT_EQ(s2->MaxShadowDistance, 50.0f);
    EXPECT_FLOAT_EQ(s2->SplitLambda, 0.45f);
    EXPECT_FLOAT_EQ(s2->DepthBias, 0.0002f);
    EXPECT_FLOAT_EQ(s2->NormalBias, 0.5f);
    EXPECT_TRUE(s2->ScreenSpaceShadows);
    EXPECT_FLOAT_EQ(s2->ScreenSpaceShadowThickness, 0.012f);
}

// A scene predating ShadowSettingsEffect.mode (no mode line) loads to Cascades,
// and a mode value from a build newer than this one falls back to Cascades —
// the only mode with full caster coverage.
TEST(SceneIO, Load_ShadowSettingsEffectModeDefaultsAndFutureFallback)
{
    const auto scenePath = MakeTempPath("shadow_settings_mode.scene");

    ECS::World w1;
    const ECS::EntityHandle e = w1.CreateEntity();
    ASSERT_TRUE(e.IsValid());
    w1.AddComponentImmediate(e, Components::MakeSceneEntityTag("shm"));
    w1.AddComponentImmediate(e, Components::PostProcessVolume{});
    Components::ShadowSettingsEffect shadow{};
    shadow.Mode = Components::DirectionalShadowMode::RayTraced;
    w1.AddComponentImmediate(e, shadow);
    ASSERT_TRUE(Scene::WriteSceneFile(w1, scenePath, Scene::SceneWriteOptions{}));

    // Rewrite the mode line: once absent (legacy scene), once from the future.
    std::string text;
    {
        std::ifstream in(scenePath, std::ios::binary);
        text.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
    }
    const std::string modeLine = "ShadowSettingsEffect.mode = 1";
    const auto pos = text.find(modeLine);
    ASSERT_NE(pos, std::string::npos);
    const auto rewriteScene = [&scenePath](const std::string& body)
    {
        std::ofstream out(scenePath, std::ios::binary | std::ios::trunc);
        out << body;
    };

    std::string legacy = text;
    legacy.erase(pos, modeLine.size());
    rewriteScene(legacy);
    ECS::World w2;
    ASSERT_TRUE(Scene::ReadSceneInto(w2, scenePath, Scene::SceneReadOptions{}));
    auto* s2 = w2.GetComponent<Components::ShadowSettingsEffect>(FindByTag(w2, "shm"));
    ASSERT_NE(s2, nullptr);
    EXPECT_EQ(s2->Mode, Components::DirectionalShadowMode::Cascades);

    std::string future = text;
    future.replace(pos, modeLine.size(), "ShadowSettingsEffect.mode = 99");
    rewriteScene(future);
    ECS::World w3;
    ASSERT_TRUE(Scene::ReadSceneInto(w3, scenePath, Scene::SceneReadOptions{}));
    auto* s3 = w3.GetComponent<Components::ShadowSettingsEffect>(FindByTag(w3, "shm"));
    ASSERT_NE(s3, nullptr);
    EXPECT_EQ(s3->Mode, Components::DirectionalShadowMode::Cascades);
}

// DebandEffect round-trips both fields — notably Enabled=false, the state that
// distinguishes "volume explicitly turns the deband off" from "no component,
// baseline applies" (the terminal deband is on by default like tonemapping).
TEST(SceneIO, SaveThenLoad_RoundTripDebandEffect)
{
    const auto scenePath = MakeTempPath("deband.scene");

    ECS::World w1;
    const ECS::EntityHandle e = w1.CreateEntity();
    ASSERT_TRUE(e.IsValid());
    w1.AddComponentImmediate(e, Components::MakeSceneEntityTag("deb"));
    w1.AddComponentImmediate(e, Components::PostProcessVolume{});
    Components::DebandEffect deband{};
    deband.Enabled = false;
    deband.ThresholdLsb = 3.5f;
    w1.AddComponentImmediate(e, deband);
    ASSERT_TRUE(Scene::WriteSceneFile(w1, scenePath, Scene::SceneWriteOptions{}));

    ECS::World w2;
    ASSERT_TRUE(Scene::ReadSceneInto(w2, scenePath, Scene::SceneReadOptions{}));
    auto e2 = FindByTag(w2, "deb");
    ASSERT_TRUE(e2.IsValid());
    auto* d2 = w2.GetComponent<Components::DebandEffect>(e2);
    ASSERT_NE(d2, nullptr);
    EXPECT_FALSE(d2->Enabled);
    EXPECT_FLOAT_EQ(d2->ThresholdLsb, 3.5f);
}

// A scene whose DebandEffect predates thresholdLsb (no such line) loads the
// component with the 6-LSB default, and an out-of-range hand-edited
// threshold clamps to the extraction/env range instead of poisoning the gate.
TEST(SceneIO, Load_DebandEffectThresholdDefaultsAndClamps)
{
    const auto scenePath = MakeTempPath("deband_defaults.scene");

    ECS::World w1;
    const ECS::EntityHandle e = w1.CreateEntity();
    ASSERT_TRUE(e.IsValid());
    w1.AddComponentImmediate(e, Components::MakeSceneEntityTag("dbd"));
    w1.AddComponentImmediate(e, Components::PostProcessVolume{});
    Components::DebandEffect deband{};
    deband.ThresholdLsb = 3.5f;
    w1.AddComponentImmediate(e, deband);
    ASSERT_TRUE(Scene::WriteSceneFile(w1, scenePath, Scene::SceneWriteOptions{}));

    std::string text;
    {
        std::ifstream in(scenePath, std::ios::binary);
        text.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
    }
    const std::string thresholdLine = "DebandEffect.thresholdLsb = 3.5";
    const auto pos = text.find(thresholdLine);
    ASSERT_NE(pos, std::string::npos);
    const auto rewriteScene = [&scenePath](const std::string& body)
    {
        std::ofstream out(scenePath, std::ios::binary | std::ios::trunc);
        out << body;
    };

    std::string legacy = text;
    legacy.erase(pos, thresholdLine.size());
    rewriteScene(legacy);
    ECS::World w2;
    ASSERT_TRUE(Scene::ReadSceneInto(w2, scenePath, Scene::SceneReadOptions{}));
    auto* d2 = w2.GetComponent<Components::DebandEffect>(FindByTag(w2, "dbd"));
    ASSERT_NE(d2, nullptr);
    EXPECT_TRUE(d2->Enabled);
    EXPECT_FLOAT_EQ(d2->ThresholdLsb, 6.0f);

    std::string outOfRange = text;
    outOfRange.replace(pos, thresholdLine.size(), "DebandEffect.thresholdLsb = 99");
    rewriteScene(outOfRange);
    ECS::World w3;
    ASSERT_TRUE(Scene::ReadSceneInto(w3, scenePath, Scene::SceneReadOptions{}));
    auto* d3 = w3.GetComponent<Components::DebandEffect>(FindByTag(w3, "dbd"));
    ASSERT_NE(d3, nullptr);
    EXPECT_FLOAT_EQ(d3->ThresholdLsb, 16.0f);
}

// Bloom pyramid and SE Natural Bloom package controls round-trip, and a scene
// predating Scatter loads to the neutral 0.5 default (the historical fixed blend).
TEST(SceneIO, SaveThenLoad_RoundTripBloomControls)
{
    const auto scenePath = MakeTempPath("bloom_scatter.scene");

    ECS::World w1;
    const ECS::EntityHandle e = w1.CreateEntity();
    ASSERT_TRUE(e.IsValid());
    w1.AddComponentImmediate(e, Components::MakeSceneEntityTag("blm"));
    w1.AddComponentImmediate(e, Components::PostProcessVolume{});
    Components::BloomEffect bloom{};
    bloom.ScatteringAmount = 0.35f;
    bloom.AntiFlicker = false;
    bloom.Tint[0] = 0.2f;
    bloom.Tint[1] = 0.4f;
    bloom.Tint[2] = 0.8f;
    bloom.Radius = 6.25f;
    bloom.Octaves = 8;
    bloom.Scatter = 0.95f;
    bloom.DepthVeilEnabled = true;
    bloom.DepthVeilIntensity = 1.75f;
    bloom.DepthVeilStart = 12.0f;
    bloom.DepthVeilEnd = 640.0f;
    bloom.DepthVeilTint[0] = 0.3f;
    bloom.DepthVeilTint[1] = 0.6f;
    bloom.DepthVeilTint[2] = 0.9f;
    bloom.LensDirtEnabled = true;
    bloom.LensDirtVignette = true;
    bloom.LensDirtVignetteIntensity = 0.64f;
    bloom.LensDirtVignetteRadius = 0.31f;
    bloom.LensDirtVignetteSmoothness = 0.37f;
    bloom.LensDirtVignetteRounded = true;
    bloom.LensDirtVignetteColor[0] = 0.25f;
    bloom.LensDirtVignetteColor[1] = 0.5f;
    bloom.LensDirtVignetteColor[2] = 0.75f;
    bloom.LensDirtIntensity = 42.0f;
    bloom.LensDirtScatter = 0.73f;
    constexpr std::string_view kCustomDirtGuid = "77aca023-ed7b-4a39-a1d0-c72c0875e634";
    constexpr std::string_view kLegacyBuiltInDirtGuid = "a8fa27ad-08b8-42b7-9a67-3504f6910034";
    bloom.LensDirtTexture.Set(GUID(std::string(kCustomDirtGuid)));
    w1.AddComponentImmediate(e, bloom);
    ASSERT_TRUE(Scene::WriteSceneFile(w1, scenePath, Scene::SceneWriteOptions{}));

    ECS::World w2;
    ASSERT_TRUE(Scene::ReadSceneInto(w2, scenePath, Scene::SceneReadOptions{}));
    auto e2 = FindByTag(w2, "blm");
    ASSERT_TRUE(e2.IsValid());
    auto* b2 = w2.GetComponent<Components::BloomEffect>(e2);
    ASSERT_NE(b2, nullptr);
    EXPECT_FLOAT_EQ(b2->ScatteringAmount, 0.35f);
    EXPECT_FALSE(b2->AntiFlicker);
    EXPECT_FLOAT_EQ(b2->Tint[0], 0.2f);
    EXPECT_FLOAT_EQ(b2->Tint[1], 0.4f);
    EXPECT_FLOAT_EQ(b2->Tint[2], 0.8f);
    EXPECT_FLOAT_EQ(b2->Radius, 6.25f);
    EXPECT_EQ(b2->Octaves, 8);
    EXPECT_FLOAT_EQ(b2->Scatter, 0.95f);
    EXPECT_TRUE(b2->DepthVeilEnabled);
    EXPECT_FLOAT_EQ(b2->DepthVeilIntensity, 1.75f);
    EXPECT_FLOAT_EQ(b2->DepthVeilStart, 12.0f);
    EXPECT_FLOAT_EQ(b2->DepthVeilEnd, 640.0f);
    EXPECT_FLOAT_EQ(b2->DepthVeilTint[0], 0.3f);
    EXPECT_FLOAT_EQ(b2->DepthVeilTint[1], 0.6f);
    EXPECT_FLOAT_EQ(b2->DepthVeilTint[2], 0.9f);
    EXPECT_TRUE(b2->LensDirtEnabled);
    EXPECT_TRUE(b2->LensDirtVignette);
    EXPECT_FLOAT_EQ(b2->LensDirtVignetteIntensity, 0.64f);
    EXPECT_FLOAT_EQ(b2->LensDirtVignetteRadius, 0.31f);
    EXPECT_FLOAT_EQ(b2->LensDirtVignetteSmoothness, 0.37f);
    EXPECT_TRUE(b2->LensDirtVignetteRounded);
    EXPECT_FLOAT_EQ(b2->LensDirtVignetteColor[0], 0.25f);
    EXPECT_FLOAT_EQ(b2->LensDirtVignetteColor[1], 0.5f);
    EXPECT_FLOAT_EQ(b2->LensDirtVignetteColor[2], 0.75f);
    EXPECT_FLOAT_EQ(b2->LensDirtIntensity, 10.0f);
    EXPECT_FLOAT_EQ(b2->LensDirtScatter, 0.73f);
    EXPECT_EQ(b2->LensDirtTexture.ToGuid(), bloom.LensDirtTexture.ToGuid());

    // A scene saved before the scatter, Anti Flicker, and lens-dirt toggle
    // fields receives their compatibility defaults.
    {
        std::ifstream in(scenePath, std::ios::binary);
        std::string body((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        in.close();
        const size_t dirtGuidPos = body.find(kCustomDirtGuid);
        ASSERT_NE(dirtGuidPos, std::string::npos);
        body.replace(dirtGuidPos, kCustomDirtGuid.size(), kLegacyBuiltInDirtGuid);
        std::istringstream iss(body);
        std::ostringstream oss;
        for (std::string line; std::getline(iss, line);)
            if (line.find("BloomEffect.scatter") == std::string::npos &&
                line.find("BloomEffect.depthVeil") == std::string::npos &&
                line.find("BloomEffect.antiFlicker") == std::string::npos &&
                line.find("BloomEffect.tint") == std::string::npos &&
                line.find("BloomEffect.lensDirtEnabled") == std::string::npos &&
                line.find("BloomEffect.lensDirtVignette") == std::string::npos)
                oss << line << "\n";
        std::ofstream out(scenePath, std::ios::binary | std::ios::trunc);
        out << oss.str();
    }
    ECS::World w3;
    ASSERT_TRUE(Scene::ReadSceneInto(w3, scenePath, Scene::SceneReadOptions{}));
    auto* b3 = w3.GetComponent<Components::BloomEffect>(FindByTag(w3, "blm"));
    ASSERT_NE(b3, nullptr);
    EXPECT_FLOAT_EQ(b3->ScatteringAmount, 0.0f);
    EXPECT_FLOAT_EQ(b3->Scatter, 0.5f);
    EXPECT_FALSE(b3->DepthVeilEnabled);
    EXPECT_FLOAT_EQ(b3->DepthVeilIntensity, 1.0f);
    EXPECT_FLOAT_EQ(b3->DepthVeilStart, 25.0f);
    EXPECT_FLOAT_EQ(b3->DepthVeilEnd, 500.0f);
    EXPECT_FLOAT_EQ(b3->DepthVeilTint[0], 1.0f);
    EXPECT_FLOAT_EQ(b3->DepthVeilTint[1], 1.0f);
    EXPECT_FLOAT_EQ(b3->DepthVeilTint[2], 1.0f);
    EXPECT_TRUE(b3->AntiFlicker);
    EXPECT_FLOAT_EQ(b3->Tint[0], 1.0f);
    EXPECT_FLOAT_EQ(b3->Tint[1], 1.0f);
    EXPECT_FLOAT_EQ(b3->Tint[2], 1.0f);
    EXPECT_FALSE(b3->LensDirtEnabled);
    EXPECT_FALSE(b3->LensDirtVignette);
    EXPECT_FLOAT_EQ(b3->LensDirtVignetteIntensity, 1.0f);
    EXPECT_FLOAT_EQ(b3->LensDirtVignetteRadius, 0.25f);
    EXPECT_FLOAT_EQ(b3->LensDirtVignetteSmoothness, 0.2f);
    EXPECT_FALSE(b3->LensDirtVignetteRounded);
    EXPECT_FLOAT_EQ(b3->LensDirtVignetteColor[0], 1.0f);
    EXPECT_FLOAT_EQ(b3->LensDirtVignetteColor[1], 1.0f);
    EXPECT_FLOAT_EQ(b3->LensDirtVignetteColor[2], 1.0f);
    EXPECT_TRUE(b3->LensDirtTexture.IsNull());
}

// The CubeLutEffect scene schema round-trips the .cube grade the Unity converter emits (enabled,
// intensity, the stage by name and the .cube AssetRef). The LUT's input encoding belongs to its
// asset, not to the effect. Without a resolver the GUID recovers as a degraded reference, which is
// enough to prove the schema binds every field.
TEST(SceneIO, SaveThenLoad_RoundTripCubeLutEffect)
{
    const auto scenePath = MakeTempPath("cube_lut.scene");

    const GUID lutGuid = GUID::Generate();
    ASSERT_FALSE(lutGuid.IsNull());

    ECS::World w1;
    const ECS::EntityHandle e = w1.CreateEntity();
    ASSERT_TRUE(e.IsValid());
    w1.AddComponentImmediate(e, Components::MakeSceneEntityTag("lut"));
    w1.AddComponentImmediate(e, Components::PostProcessVolume{});
    Components::CubeLutEffect lut{};
    lut.Enabled = true;
    lut.Intensity = 0.75f;
    lut.Stage = Components::CubeLutStage::Grade;
    lut.LutAssetGuid.Set(lutGuid);
    w1.AddComponentImmediate(e, lut);
    ASSERT_TRUE(Scene::WriteSceneFile(w1, scenePath, Scene::SceneWriteOptions{}));
    std::string saved;
    ASSERT_TRUE(ReadFile(scenePath, saved));
    EXPECT_NE(saved.find("CubeLutEffect.stage = Grade"), std::string::npos) << "the stage is stored by name";

    ECS::World w2;
    ASSERT_TRUE(Scene::ReadSceneInto(w2, scenePath, Scene::SceneReadOptions{}));
    auto e2 = FindByTag(w2, "lut");
    ASSERT_TRUE(e2.IsValid());
    auto* l2 = w2.GetComponent<Components::CubeLutEffect>(e2);
    ASSERT_NE(l2, nullptr);
    EXPECT_TRUE(l2->Enabled);
    EXPECT_FLOAT_EQ(l2->Intensity, 0.75f);
    EXPECT_EQ(l2->Stage, Components::CubeLutStage::Grade);
    EXPECT_EQ(l2->LutAssetGuid.ToGuid(), lutGuid);
}

TEST(SceneIO, SaveThenLoad_RoundTripAtmosphericCloudOpacity)
{
    const auto scenePath = MakeTempPath("atmospheric_cloud.scene");

    ECS::World w1;
    const ECS::EntityHandle e = w1.CreateEntity();
    ASSERT_TRUE(e.IsValid());
    w1.AddComponentImmediate(e, Components::MakeSceneEntityTag("cloud"));

    Components::AtmosphericCloudLayer cloud{};
    cloud.CloudColor[0] = 2.0f;
    cloud.CloudColor[1] = 2.0f;
    cloud.CloudColor[2] = 2.0f;
    cloud.Opacity = 4.5f;
    w1.AddComponentImmediate(e, cloud);
    ASSERT_TRUE(Scene::WriteSceneFile(w1, scenePath, Scene::SceneWriteOptions{}));

    ECS::World w2;
    ASSERT_TRUE(Scene::ReadSceneInto(w2, scenePath,
                                     Scene::SceneReadOptions{}));
    const ECS::EntityHandle e2 = FindByTag(w2, "cloud");
    ASSERT_TRUE(e2.IsValid());
    const auto* loaded = w2.GetComponent<Components::AtmosphericCloudLayer>(e2);
    ASSERT_NE(loaded, nullptr);
    EXPECT_FLOAT_EQ(loaded->CloudColor[0], 2.0f);
    EXPECT_FLOAT_EQ(loaded->Opacity, 4.5f);
}

TEST(SceneIO, SaveThenLoad_RoundTripVolumetricClouds)
{
    const auto scenePath = MakeTempPath("volumetric_clouds.scene");

    ECS::World w1;
    const ECS::EntityHandle e = w1.CreateEntity();
    ASSERT_TRUE(e.IsValid());
    w1.AddComponentImmediate(e, Components::MakeSceneEntityTag("vcld"));

    Components::VolumetricClouds clouds{};
    clouds.Enabled = true;
    clouds.Radius = 7250.0f;
    clouds.Altitude = 1250.0f;
    clouds.Thickness = 480.0f;
    clouds.NumStepsLight = 12;
    clouds.StepSize = 7.5f;
    clouds.DensityMultiplier = 1.6f;
    clouds.DensityOffset = -3.25f;
    clouds.ShapeOffset[0] = 10.0f;
    clouds.ShapeOffset[1] = -20.0f;
    clouds.ShapeOffset[2] = 30.0f;
    clouds.ShapeNoiseWeights[0] = 1.0f;
    clouds.ShapeNoiseWeights[1] = 0.625f;
    clouds.ShapeNoiseWeights[2] = 0.25f;
    clouds.ShapeNoiseWeights[3] = 0.125f;
    clouds.DetailNoiseWeights[2] = 0.75f;
    clouds.ForwardScattering = 0.5f;
    clouds.HistoryWeight = 0.9f;
    clouds.MultipleScattering = 0.25f;
    clouds.SkyLighting = 1.5f;
    clouds.CastShadows = true;
    clouds.ShadowStrength = 0.75f;
    clouds.ShadowDistance = 2500.0f;
    w1.AddComponentImmediate(e, clouds);
    ASSERT_TRUE(Scene::WriteSceneFile(w1, scenePath, Scene::SceneWriteOptions{}));

    ECS::World w2;
    ASSERT_TRUE(Scene::ReadSceneInto(w2, scenePath,
                                     Scene::SceneReadOptions{}));
    const ECS::EntityHandle e2 = FindByTag(w2, "vcld");
    ASSERT_TRUE(e2.IsValid());
    const auto* loaded = w2.GetComponent<Components::VolumetricClouds>(e2);
    ASSERT_NE(loaded, nullptr);
    EXPECT_TRUE(loaded->Enabled);
    EXPECT_FLOAT_EQ(loaded->Radius, 7250.0f);
    EXPECT_FLOAT_EQ(loaded->Altitude, 1250.0f);
    EXPECT_FLOAT_EQ(loaded->Thickness, 480.0f);
    EXPECT_EQ(loaded->NumStepsLight, 12);
    EXPECT_FLOAT_EQ(loaded->StepSize, 7.5f);
    EXPECT_FLOAT_EQ(loaded->DensityMultiplier, 1.6f);
    EXPECT_FLOAT_EQ(loaded->DensityOffset, -3.25f);
    EXPECT_FLOAT_EQ(loaded->ShapeOffset[1], -20.0f);
    EXPECT_FLOAT_EQ(loaded->ShapeNoiseWeights[1], 0.625f);
    EXPECT_FLOAT_EQ(loaded->ShapeNoiseWeights[3], 0.125f);
    EXPECT_FLOAT_EQ(loaded->DetailNoiseWeights[2], 0.75f);
    EXPECT_FLOAT_EQ(loaded->ForwardScattering, 0.5f);
    EXPECT_FLOAT_EQ(loaded->HistoryWeight, 0.9f);
    EXPECT_FLOAT_EQ(loaded->MultipleScattering, 0.25f);
    EXPECT_FLOAT_EQ(loaded->SkyLighting, 1.5f);
    EXPECT_TRUE(loaded->CastShadows);
    EXPECT_FLOAT_EQ(loaded->ShadowStrength, 0.75f);
    EXPECT_FLOAT_EQ(loaded->ShadowDistance, 2500.0f);
}

// Enabled=false is the state that gates the whole effect off, and it is the
// one value whose default is true — a round-trip that silently restored the
// default would re-enable a disabled effect on every scene load.
TEST(SceneIO, SaveThenLoad_RoundTripVolumetricCloudsDisabled)
{
    const auto scenePath = MakeTempPath("volumetric_clouds_off.scene");

    ECS::World w1;
    const ECS::EntityHandle e = w1.CreateEntity();
    ASSERT_TRUE(e.IsValid());
    w1.AddComponentImmediate(e, Components::MakeSceneEntityTag("vcoff"));

    Components::VolumetricClouds clouds{};
    clouds.Enabled = false;
    clouds.DensityMultiplier = 1.25f;
    w1.AddComponentImmediate(e, clouds);
    ASSERT_TRUE(Scene::WriteSceneFile(w1, scenePath, Scene::SceneWriteOptions{}));

    ECS::World w2;
    ASSERT_TRUE(Scene::ReadSceneInto(w2, scenePath,
                                     Scene::SceneReadOptions{}));
    const ECS::EntityHandle e2 = FindByTag(w2, "vcoff");
    ASSERT_TRUE(e2.IsValid());
    const auto* loaded = w2.GetComponent<Components::VolumetricClouds>(e2);
    ASSERT_NE(loaded, nullptr);
    EXPECT_FALSE(loaded->Enabled);
    EXPECT_FLOAT_EQ(loaded->DensityMultiplier, 1.25f);
}

// A recordless GUID that a redirect moved must load as the redirect's target,
// not the authored GUID: derived subasset identities (embedded clips, bridge
// materials) never have registry records, so after a container rename the
// cascade redirect is the only route from the persisted GUID to the identity
// the reloaded container re-derives (TryResolveAssetReference Path 3;
// reconcile design §7, B2 slice).
TEST(SceneIO, AssetReferenceRecordlessGuidFollowsRedirect)
{
    FakeAssetResolver resolver;
    resolver.SetRoot(std::filesystem::temp_directory_path());
    const GUID oldModel = GUID::Derive(GUID::Null(), "b2/model_old");
    const GUID newModel = GUID::Derive(GUID::Null(), "b2/model_new");
    const GUID oldClip = GUID::Derive(oldModel, "embedded:0");
    const GUID newClip = GUID::Derive(newModel, "embedded:0");
    resolver.AddRedirect(oldClip, newClip); // cascade redirect; neither side has a record

    Scene::SceneReadContext ctx{};
    ctx.Resolver = &resolver;

    Scene::SceneValue sv{};
    sv.Kind = Scene::SceneValueKind::String;
    sv.StringValue = oldClip.ToString();

    AssetReference ref{};
    std::string err;
    ASSERT_TRUE(Scene::TryResolveAssetReference(ctx, sv, AssetType::Animation, ref, &err)) << err;
    EXPECT_EQ(ref.guid, newClip) << "degraded fallback dropped the redirect chase";

    // Control: an unredirected recordless GUID degrades to itself.
    Scene::SceneValue sv2{};
    sv2.Kind = Scene::SceneValueKind::String;
    sv2.StringValue = oldModel.ToString();
    AssetReference ref2{};
    ASSERT_TRUE(Scene::TryResolveAssetReference(ctx, sv2, AssetType::Unknown, ref2, &err)) << err;
    EXPECT_EQ(ref2.guid, oldModel);
}

namespace
{
// Scene text in the exact shape the Unity converter authors: a path-only
// lutAsset ref ([path="..." guid=""]) whose relative path SceneIO resolves
// against the ASSET ROOT (TryResolveAssetReference Path 2).
std::string MakeAuthoredCubeLutScene(const char* lutPath)
{
    return std::string("[scene name=\"x\" version=1]\n\n"
                       "[entity id=\"lut\"]\n"
                       "CubeLutEffect.enabled = true\n"
                       "CubeLutEffect.intensity = 1\n"
                       "CubeLutEffect.stage = Finish\n"
                       "CubeLutEffect.lutAsset = [path=\"") +
           lutPath + "\" guid=\"\"]\n";
}
} // namespace

// Authored form: the .cube exists under the asset root, so the loader mints a
// GUID for it via the resolver and the component comes back bound.
TEST(SceneIO, LoadCubeLutEffect_AuthoredRelativePath_ResolvesAgainstAssetRoot)
{
    const auto root = std::filesystem::temp_directory_path() / "ge_cubelut_authored";
    std::error_code ec;
    std::filesystem::remove_all(root, ec);
    std::filesystem::create_directories(root, ec);
    const auto scenePath = root / "main.scene";
    const auto lutAbs = (root / "demo_smh_lut.cube").lexically_normal();
    ASSERT_TRUE(WriteFile(lutAbs, "TITLE \"t\"\nLUT_3D_SIZE 2\n"));
    ASSERT_TRUE(WriteFile(scenePath, MakeAuthoredCubeLutScene("demo_smh_lut.cube")));

    FakeAssetResolver resolver;
    resolver.SetRoot(root);
    resolver.SetMintRequiresFileOnDisk(true);

    Scene::SceneReadOptions opts;
    Scene::SceneInstantiateOptions instantiateOptions;
    instantiateOptions.ClearWorldFirst = true;
    opts.AssetResolver = &resolver;
    opts.AssetRootOverride = root;

    ECS::World w;
    ASSERT_TRUE(Scene::ReadSceneInto(w, scenePath, opts, instantiateOptions));
    auto e = FindByTag(w, "lut");
    ASSERT_TRUE(e.IsValid());
    auto* c = w.GetComponent<Components::CubeLutEffect>(e);
    ASSERT_NE(c, nullptr);
    EXPECT_TRUE(c->Enabled);
    ASSERT_FALSE(c->LutAssetGuid.ToGuid().IsNull());

    // The stored GUID is the one minted for <assetRoot>/demo_smh_lut.cube.
    GUID minted = GUID::Null();
    AssetType mintedType = AssetType::Unknown;
    ASSERT_TRUE(resolver.TryGetGuidAndType(lutAbs, minted, mintedType));
    EXPECT_EQ(c->LutAssetGuid.ToGuid(), minted);

    std::filesystem::remove_all(root, ec);
}

// A scene in a folder of four Hebrew letters, with a CJK letter in its name, refers to a .cube beside it. No
// single-byte Windows code page holds these letters together, so a conversion through the code page throws. This test
// is red only on a machine whose code page is not UTF-8.
TEST(SceneIO, ASceneInAFolderOutsideTheCodePageKeepsItsAssetReferenceThroughSaveAndLoad)
{
    const auto root = std::filesystem::temp_directory_path() / "ge_scene_outside_code_page";
    std::error_code ec;
    std::filesystem::remove_all(root, ec);
    const std::string folderUtf8 = "\xD7\x90\xD7\x91\xD7\x92\xD7\x93";
    const auto folder = root / PathFromUtf8(folderUtf8);
    std::filesystem::create_directories(folder, ec);
    const auto lut = (folder / PathFromUtf8("\xE4\xB8\xAD.cube")).lexically_normal();
    const auto scenePath = folder / PathFromUtf8("\xE4\xB8\xAD.scene");
    const std::string lutText = folderUtf8 + "/\xE4\xB8\xAD.cube";
    ASSERT_TRUE(WriteFile(lut, "TITLE \"t\"\nLUT_3D_SIZE 2\n"));
    ASSERT_TRUE(WriteFile(scenePath, MakeAuthoredCubeLutScene(lutText.c_str())));

    FakeAssetResolver resolver;
    resolver.SetRoot(root);
    resolver.SetMintRequiresFileOnDisk(true);
    Scene::SceneReadOptions readOptions;
    readOptions.AssetResolver = &resolver;
    readOptions.AssetRootOverride = root;
    Scene::SceneInstantiateOptions instantiateOptions;
    instantiateOptions.ClearWorldFirst = true;
    ECS::World world;
    ASSERT_TRUE(Scene::ReadSceneInto(world, scenePath, readOptions, instantiateOptions));
    GUID minted = GUID::Null();
    AssetType mintedType = AssetType::Unknown;
    ASSERT_TRUE(resolver.TryGetGuidAndType(lut, minted, mintedType)) << "the read did not resolve the .cube";

    Scene::SceneWriteOptions writeOptions;
    writeOptions.assetResolver = &resolver;
    writeOptions.assetRootOverride = root;
    ASSERT_TRUE(Scene::WriteSceneFile(world, scenePath, writeOptions));
    std::string body;
    ASSERT_TRUE(ReadFile(scenePath, body));
    EXPECT_NE(body.find(lutText), std::string::npos) << body;

    ECS::World reloaded;
    ASSERT_TRUE(Scene::ReadSceneInto(reloaded, scenePath, readOptions, instantiateOptions));
    const ECS::EntityHandle entity = FindByTag(reloaded, "lut");
    ASSERT_TRUE(entity.IsValid());
    const auto* effect = reloaded.GetComponent<Components::CubeLutEffect>(entity);
    ASSERT_NE(effect, nullptr);
    EXPECT_EQ(effect->LutAssetGuid.ToGuid(), minted);
    std::filesystem::remove_all(root, ec);
}

// Authored form, path misses: no file under <assetRoot>/<path> means the resolver
// can't bind a GUID (GetOrCreateAssetGuid returns Null, as the registry-backed
// editor resolver does for paths not on disk), and with no authored GUID either
// the property cannot resolve. This is the exact failure a project-root-relative
// "assets/X.cube" produced: it resolved to <assetRoot>/assets/X.cube, which doesn't exist.
//
// One unresolvable asset reference no longer costs the caller the scene: the property is skipped and
// censused, and everything else in the file loads.
TEST(SceneIO, LoadCubeLutEffect_AuthoredPathMissing_DegradesWithResolveError)
{
    const auto root = std::filesystem::temp_directory_path() / "ge_cubelut_missing";
    std::error_code ec;
    std::filesystem::remove_all(root, ec);
    std::filesystem::create_directories(root, ec);
    const auto scenePath = root / "main.scene";
    ASSERT_TRUE(WriteFile(scenePath, MakeAuthoredCubeLutScene("assets/demo_smh_lut.cube")));

    FakeAssetResolver resolver;
    resolver.SetRoot(root);
    resolver.SetMintRequiresFileOnDisk(true);

    Scene::SceneReadOptions opts;
    Scene::SceneInstantiateOptions instantiateOptions;
    instantiateOptions.ClearWorldFirst = true;
    opts.AssetResolver = &resolver;
    opts.AssetRootOverride = root;

    ECS::World w;
    const Scene::SceneInstantiateResult readResult = Scene::ReadSceneInto(w, scenePath, opts, instantiateOptions);
    EXPECT_TRUE(readResult);
    const Scene::SceneDegradation& degradation = readResult.Degradation;

    ASSERT_EQ(degradation.skips.size(), 1u);
    EXPECT_EQ(degradation.skips[0].component, "CubeLutEffect");
    EXPECT_EQ(degradation.skips[0].field, "lutAsset");
    EXPECT_NE(degradation.skips[0].message.find("cannot resolve"), std::string::npos)
        << degradation.skips[0].message;

    std::filesystem::remove_all(root, ec);
}

// A scene shipped on a secondary mount (the editor's, for MaterialLookdev.scene)
// names its assets by mount-relative path. Those bind wherever a mount supplies
// them, in the order every unprefixed asset path resolves: project first, then
// the other mounts — so an editor-mount asset binds, and a project asset at the
// same relative path still wins over the editor's copy.
TEST(SceneIO, LoadFromSecondaryMount_PathRefsResolveProjectFirstThenOtherMounts)
{
    const auto root = std::filesystem::temp_directory_path() / "ge_mount_order_refs";
    std::error_code ec;
    std::filesystem::remove_all(root, ec);
    const auto projectRoot = root / "project";
    const auto editorRoot = root / "editor";
    std::filesystem::create_directories(projectRoot / "Luts", ec);
    std::filesystem::create_directories(editorRoot / "Luts", ec);
    std::filesystem::create_directories(editorRoot / "Examples" / "Luts", ec);
    std::filesystem::create_directories(editorRoot / "Examples" / "Scenes", ec);

    const char* lut = "TITLE \"t\"\nLUT_3D_SIZE 2\n";
    const auto editorOnly = (editorRoot / "Examples" / "Luts" / "editor_only.cube").lexically_normal();
    const auto projectOnly = (projectRoot / "Luts" / "project_only.cube").lexically_normal();
    const auto shadowedProject = (projectRoot / "Luts" / "shadowed.cube").lexically_normal();
    const auto shadowedEditor = (editorRoot / "Luts" / "shadowed.cube").lexically_normal();
    ASSERT_TRUE(WriteFile(editorOnly, lut));
    ASSERT_TRUE(WriteFile(projectOnly, lut));
    ASSERT_TRUE(WriteFile(shadowedProject, lut));
    ASSERT_TRUE(WriteFile(shadowedEditor, lut));

    const auto scenePath = editorRoot / "Examples" / "Scenes" / "lookdev.scene";
    ASSERT_TRUE(WriteFile(scenePath,
                          "[scene name=\"x\" version=1]\n\n"
                          "[entity id=\"on_editor\"]\n"
                          "CubeLutEffect.lutAsset = [path=\"Examples/Luts/editor_only.cube\"]\n\n"
                          "[entity id=\"on_project\"]\n"
                          "CubeLutEffect.lutAsset = [path=\"Luts/project_only.cube\"]\n\n"
                          "[entity id=\"shadowed\"]\n"
                          "CubeLutEffect.lutAsset = [path=\"Luts/shadowed.cube\"]\n"));

    FakeAssetResolver resolver;
    resolver.SetRoot(projectRoot);
    resolver.AddMountRoot(editorRoot);
    resolver.SetMintRequiresFileOnDisk(true);

    Scene::SceneReadOptions opts;
    Scene::SceneInstantiateOptions instantiateOptions;
    instantiateOptions.ClearWorldFirst = true;
    opts.AssetResolver = &resolver;
    opts.AssetRootOverride = projectRoot;

    ECS::World w;
    const Scene::SceneInstantiateResult loadResult = Scene::ReadSceneInto(w, scenePath, opts, instantiateOptions);
    ASSERT_TRUE(loadResult);
    const Scene::SceneDegradation& degradation = loadResult.Degradation;
    EXPECT_TRUE(degradation.skips.empty())
        << degradation.skips.size() << " ref(s) skipped, first: "
        << (degradation.skips.empty() ? std::string{} : degradation.skips[0].message);

    const auto boundTo = [&](const char* tag) -> GUID
    {
        const auto e = FindByTag(w, tag);
        if (!e.IsValid())
            return GUID::Null();
        const auto* c = w.GetComponent<Components::CubeLutEffect>(e);
        return c ? c->LutAssetGuid.ToGuid() : GUID::Null();
    };
    const auto mintedFor = [&](const std::filesystem::path& abs) -> GUID
    {
        GUID g = GUID::Null();
        AssetType t = AssetType::Unknown;
        return resolver.TryGetGuidAndType(abs, g, t) ? g : GUID::Null();
    };

    EXPECT_FALSE(boundTo("on_editor").IsNull());
    EXPECT_EQ(boundTo("on_editor"), mintedFor(editorOnly));
    EXPECT_EQ(boundTo("on_project"), mintedFor(projectOnly));
    EXPECT_EQ(boundTo("shadowed"), mintedFor(shadowedProject));
    EXPECT_TRUE(mintedFor(shadowedEditor).IsNull()) << "the editor copy of a shadowed path must not be minted";

    std::filesystem::remove_all(root, ec);
}

// [resource] paths follow the same mount order: a prefab shipped next to an
// editor-mount scene instantiates from the editor mount.
TEST(SceneIO, LoadFromSecondaryMount_ResourcePathResolvesOnThatMount)
{
    const auto root = std::filesystem::temp_directory_path() / "ge_mount_order_resource";
    std::error_code ec;
    std::filesystem::remove_all(root, ec);
    const auto projectRoot = root / "project";
    const auto editorRoot = root / "editor";
    std::filesystem::create_directories(projectRoot, ec);
    std::filesystem::create_directories(editorRoot / "Examples" / "Prefabs", ec);
    std::filesystem::create_directories(editorRoot / "Examples" / "Scenes", ec);

    ASSERT_TRUE(WriteFile(editorRoot / "Examples" / "Prefabs" / "bp.prefab",
                          "[prefab name=\"BP\" version=1]\n\n"
                          "[entity id=\"root\"]\n"
                          "Name.value = \"BP\"\n"));
    const auto scenePath = editorRoot / "Examples" / "Scenes" / "with_bp.scene";
    ASSERT_TRUE(WriteFile(scenePath,
                          "[scene name=\"S\" version=1]\n"
                          "[resource id=\"bp\" path=\"Examples/Prefabs/bp.prefab\"]\n\n"
                          "[prefab id=\"inst\" source=\"bp\"]\n"
                          "Transform.position = (1, 0, 0)\n"));

    FakeAssetResolver resolver;
    resolver.SetRoot(projectRoot);
    resolver.AddMountRoot(editorRoot);

    Scene::SceneReadOptions opts;
    Scene::SceneInstantiateOptions instantiateOptions;
    instantiateOptions.ClearWorldFirst = true;
    opts.AssetResolver = &resolver;
    opts.AssetRootOverride = projectRoot;

    ECS::World w;
    ASSERT_TRUE(Scene::ReadSceneInto(w, scenePath, opts, instantiateOptions));
    EXPECT_TRUE(FindByTag(w, "inst").IsValid());

    std::filesystem::remove_all(root, ec);
}

namespace
{
const char* const kGoodOne = "[entity id=\"good_one\"]\nTransform.position = (1, 2, 3)\n";

// Ends the memory of `World` for entities when a load applies a line with an embed. The load stops at the next entity.
struct EndOfMemory final : Scene::ISceneEmbedMaterializer
{
    explicit EndOfMemory(ECS::World& world) : World(world) {}

    bool Materialize(const Scene::SceneReadContext&, const GUID& embedGuid, std::string_view, AssetType assetType,
                     std::string_view, const std::unordered_map<std::string, std::string>&, AssetReference& outRef,
                     std::string*) override
    {
        ECS::WorldTestAccess::SetEntityLimit(World, World.GetEntityCount());
        outRef = AssetReference(embedGuid, assetType, "<test-embed>");
        return true;
    }

    ECS::World& World;
};

constexpr std::string_view kSubsceneNotPlaced = "The subscene \"part\" is not placed: ";

// Writes a scene with `entities`, an entity with an embed and a subscene. A load with EndOfMemory places the entities
// and stops at the subscene.
bool WriteSceneThatStopsAtItsSubscene(const std::filesystem::path& scene, const std::string& entities)
{
    const std::filesystem::path part = scene.parent_path() / "stops_part.scene";
    return WriteFile(part, "[scene name=\"Part\" version=1]\n[entity id=\"crate\"]\n") &&
           WriteFile(scene, "[scene name=\"Stops\" version=1]\n[resource id=\"part\" path=\"" + PathToUtf8(part) +
                                "\"]\n[embed id=\"mat\" type=\"Material\"]\n" + entities +
                                "[entity id=\"painted\"]\nMatUser.material = #mat\n"
                                "[subscene id=\"part\" source=\"part\"]\nenabled = true\n");
}

// The report row of the load of `scene`, a scene with one instance whose prefab does not load.
Scene::SceneDegradation::Skip RowOfTheLostPrefab(ECS::World& world, const std::filesystem::path& scene,
                                                 const Scene::SceneReadOptions& options)
{
    Scene::SceneInstantiateResult loaded = Scene::ReadSceneInto(world, scene, options);
    EXPECT_TRUE(loaded) << loaded.Error->message;
    EXPECT_EQ(loaded.Degradation.skips.size(), 1u);
    return loaded.Degradation.skips.empty() ? Scene::SceneDegradation::Skip{} : loaded.Degradation.skips.front();
}

// A prefab instance whose source file does not exist.
const char* const kSceneWithAMissingPrefab =
    "[scene name=\"PartialLoad\" version=1]\n"
    "[resource id=\"bp\" path=\"no_such_prefab.prefab\"]\n"
    "\n"
    "[entity id=\"good_one\"]\n"
    "Transform.position = (1, 2, 3)\n"
    "\n"
    "[prefab id=\"bad_one\" source=\"bp\"]\n";
} // namespace

// A load that runs out of memory after the clear leaves no part of either scene, and the error says that the world was
// cleared. The report is empty: a row of it would be about an entity that is gone.
TEST(SceneIO, ALoadThatStopsAfterTheClearLeavesAnEmptyWorldAndNoReport)
{
    const auto scenePath = MakeTempPath("stops_after_clear.scene");
    ASSERT_TRUE(WriteSceneThatStopsAtItsSubscene(scenePath, "[entity id=\"fence\"]\n"
                                                            "SplineFence.SpanGrade = Cantilevered\n"));
    ECS::World world;
    (void)world.CreateEntity();
    EndOfMemory end(world);

    const auto stopped = Scene::ReadSceneInto(world, scenePath, {}, {.EmbedMaterializer = &end});
    ASSERT_FALSE(stopped);
    EXPECT_TRUE(stopped.Error->worldCleared);
    EXPECT_TRUE(stopped.Error->message.starts_with(kSubsceneNotPlaced)) << stopped.Error->message;
    EXPECT_EQ(world.GetEntityCount(), 0u);
    EXPECT_TRUE(stopped.Degradation.skips.empty());
}

// A missing prefab is an error in the scene: the row names the line of the instance in the scene file. The message has
// what the line alone cannot say: which file is missing, the resource that names it, and what to do.
TEST(SceneIO, MissingPrefabIsReportedAtTheSceneLineWithThePathAndTheFix)
{
    const auto scenePath = MakeTempPath("missing_prefab.scene");
    ASSERT_TRUE(WriteFile(scenePath, kSceneWithAMissingPrefab));

    // With no asset root the resource resolves beside the scene, so the folder of the scene stands in for the project.
    ECS::World world;
    const Scene::SceneDegradation::Skip row =
        RowOfTheLostPrefab(world, scenePath, {.ProjectRoot = scenePath.parent_path()});
    EXPECT_EQ(row.kind, Scene::SceneDegradation::SkipKind::LostFile);
    EXPECT_EQ(row.entityId, "bad_one");
    EXPECT_EQ(row.file.lexically_normal(), scenePath.lexically_normal());
    EXPECT_EQ(row.line, 7);
    EXPECT_TRUE(row.preserved);
    EXPECT_EQ(row.message, "the instance has no parts, because its prefab did not load: " +
                               PathToUtf8(scenePath.filename()) +
                               ":7: Prefab file not found at no_such_prefab.prefab. The prefab on line 7 uses resource "
                               "\"bp\", which line 2 declares. Restore the file, change line 2, or remove the prefab "
                               "on line 7, then open the scene again.");
}

// Outside the project, or with no project named, a relative spelling would point nowhere: the
// searched path stays absolute.
TEST(SceneIO, MissingPrefabOutsideTheProjectNamesTheAbsolutePath)
{
    const auto scenePath = MakeTempPath("missing_prefab_no_project.scene");
    ASSERT_TRUE(WriteFile(scenePath, kSceneWithAMissingPrefab));

    ECS::World world;
    const Scene::SceneDegradation::Skip row = RowOfTheLostPrefab(world, scenePath, {});
    const std::string searched = (scenePath.parent_path() / "no_such_prefab.prefab").lexically_normal().generic_string();
    EXPECT_NE(row.message.find("Prefab file not found at " + searched + "."), std::string::npos) << row.message;
}

// A [prefab] section whose source is a scene file is a lost prefab too, and the row names the section's line.
TEST(SceneIO, ASceneUsedAsAPrefabIsReportedAtTheSceneLine)
{
    const auto scenePath = MakeTempPath("scene_as_prefab.scene");
    ASSERT_TRUE(WriteFile(scenePath.parent_path() / "not_a_prefab.scene", "[scene name=\"NotAPrefab\" version=1]\n"));
    ASSERT_TRUE(WriteFile(scenePath, "[scene name=\"S\" version=1]\n"
                                     "[resource id=\"bp\" path=\"not_a_prefab.scene\"]\n"
                                     "[prefab id=\"bad_one\" source=\"bp\"]\n"));

    ECS::World world;
    const Scene::SceneDegradation::Skip row = RowOfTheLostPrefab(world, scenePath, {});
    EXPECT_EQ(row.file, scenePath);
    EXPECT_EQ(row.line, 3);
    EXPECT_NE(row.message.find("which is a scene, not a prefab"), std::string::npos) << row.message;
}

// BeforeClear runs once, while the world still holds the outgoing scene. An additive load does not run it.
TEST(SceneIO, BeforeClearRunsOnceWithTheOutgoingSceneInTheWorld)
{
    const auto scenePath = MakeTempPath("before_clear_runs.scene");
    ASSERT_TRUE(WriteFile(scenePath, std::string("[scene name=\"Next\" version=1]\n") + kGoodOne));
    ECS::World world;
    const ECS::EntityHandle outgoing = world.CreateEntity();
    std::vector<std::size_t> entitiesAtRelease;
    Scene::SceneInstantiateOptions options{
        .BeforeClear = [&] { entitiesAtRelease.push_back(world.IsValid(outgoing) ? world.GetEntityCount() : 0u); }};

    ASSERT_TRUE(Scene::ReadSceneInto(world, scenePath, Scene::SceneReadOptions{}, options));
    EXPECT_EQ(entitiesAtRelease, std::vector<std::size_t>{1u});

    options.ClearWorldFirst = false;
    ASSERT_TRUE(Scene::ReadSceneInto(world, scenePath, Scene::SceneReadOptions{}, options));
    EXPECT_EQ(entitiesAtRelease.size(), 1u);
}

namespace
{
// The names of the entities with a place in the Hierarchy, in the order of their places.
std::vector<std::string> NamesByPlace(ECS::World& world)
{
    std::vector<std::pair<std::int32_t, std::string>> placed;
    world.Query<ECS::Read<Components::HierarchyOrder>, ECS::Read<Components::Name>>().Each(
        [&placed](ECS::EntityHandle, const Components::HierarchyOrder& order, const Components::Name& name)
        { placed.emplace_back(order.order, std::string(name.View())); });
    std::sort(placed.begin(), placed.end());
    std::vector<std::string> names;
    for (auto& [place, name] : placed)
        names.push_back(std::move(name));
    return names;
}

std::string NameOfTheCameraThatDraws(ECS::World& world)
{
    const auto camera = Engine::Renderer::FindActiveCamera(world);
    const auto* const name = camera ? world.GetComponent<Components::Name>(camera->entity) : nullptr;
    return name ? std::string(name->View()) : std::string();
}

void AddSceneText(ECS::World& world, const std::string& entities, bool clearWorldFirst)
{
    const auto scenePath = MakeTempPath(clearWorldFirst ? "places_first.scene" : "places_added.scene");
    ASSERT_TRUE(WriteFile(scenePath, "[scene name=\"Places\" version=1]\n" + entities));
    const auto read =
        Scene::ReadSceneInto(world, scenePath, Scene::SceneReadOptions{}, {.ClearWorldFirst = clearWorldFirst});
    ASSERT_TRUE(read) << read.Error->message;
}
} // namespace

// A file that no editor saved holds no places. The load gives them, so an entity that the running game makes stands
// after all of them. An entity that somebody writes into a saved file stands after the one before it there.
TEST(SceneIO, ALoadGivesAPlaceToEachEntityThatHasNone)
{
    ECS::World world;
    ASSERT_NO_FATAL_FAILURE(AddSceneText(world,
                                         "[entity id=\"a\"]\nName.value = \"No place\"\n"
                                         "[entity id=\"b\"]\nName.value = \"At 20\"\nHierarchyOrder.order = 20\n"
                                         "[entity id=\"c\"]\nName.value = \"Also no place\"\n"
                                         "[entity id=\"d\"]\nName.value = \"At 10\"\nHierarchyOrder.order = 10\n",
                                         /*clearWorldFirst=*/true));
    EXPECT_EQ(NamesByPlace(world), (std::vector<std::string>{"No place", "At 10", "At 20", "Also no place"}));
}

// The camera of a scene that is added has the place 0 in its file. It stands behind the cameras that the world holds,
// with a place and without one, and the parts of an entity keep their places under it.
TEST(SceneIO, TheRootsOfAnAddedSceneStandBehindTheOnesThatTheWorldHolds)
{
    const std::string added = "[entity id=\"cam\"]\nName.value = \"Added camera\"\nHierarchyOrder.order = 0\n"
                              "Transform.position = (0, 0, 0)\nCamera.fovY = 60\n"
                              "[entity id=\"part\" parent=\"cam\"]\nName.value = \"Part\"\n"
                              "HierarchyOrder.order = 0\n";
    for (const bool worldHoldsAPlace : {true, false})
    {
        SCOPED_TRACE(worldHoldsAPlace);
        ECS::World world;
        const auto addCamera = [&world](const char* name)
        {
            const ECS::EntityHandle entity = world.CreateEntity();
            world.AddComponentImmediate(entity, Components::MakeName(name));
            world.AddComponentImmediate(entity, Components::Camera{});
            return entity;
        };
        const ECS::EntityHandle first = addCamera("First camera");
        if (worldHoldsAPlace)
            world.AddComponentImmediate(first, Components::HierarchyOrder{30});
        addCamera("Later camera");
        ASSERT_NO_FATAL_FAILURE(AddSceneText(world, added, /*clearWorldFirst=*/false));

        EXPECT_EQ(NameOfTheCameraThatDraws(world), "First camera");
        EXPECT_EQ(NamesByPlace(world), (std::vector<std::string>{"Part", "First camera", "Later camera", "Added camera"}));
        world.DestroyEntityImmediate(first);
        EXPECT_EQ(NameOfTheCameraThatDraws(world), "Later camera");
    }
}

// The text of an id stays for the life of the process, so a game that adds a zone and takes it out again and again gets the
// ids of the zone that is gone. Two zones at one time have different ids.
TEST(SceneIO, AnAddedSceneTakesTheIdsOfOneThatIsGone)
{
    const auto scenePath = MakeTempPath("added_zone.scene");
    ASSERT_TRUE(WriteFile(scenePath, "[scene name=\"Zone\" version=1]\n[entity id=\"well\"]\n"));
    ECS::World world;
    const auto add = [&world, &scenePath]
    { return static_cast<bool>(Scene::ReadSceneInto(world, scenePath, {}, {.ClearWorldFirst = false})); };
    ASSERT_TRUE(add());
    ASSERT_TRUE(add());
    const ECS::EntityHandle first = FindByTag(world, "import_1.well");
    ASSERT_TRUE(first.IsValid());
    EXPECT_TRUE(FindByTag(world, "import_2.well").IsValid());

    world.DestroyEntityImmediate(first);
    ASSERT_TRUE(add());
    EXPECT_TRUE(FindByTag(world, "import_1.well").IsValid()) << "each load makes new ids";

    ASSERT_TRUE(world.SetEntityEnabledImmediate(FindByTag(world, "import_1.well"), false));
    ASSERT_TRUE(add());
    EXPECT_TRUE(FindByTag(world, "import_3.well").IsValid()) << "a zone that is switched off keeps its ids";
}

// A prefab file read many times by one scene is read and parsed once: a change to the file after its
// first read does not reach the instances that the scene places after it.
TEST(SceneIO, APrefabUsedManyTimesIsParsedOnce)
{
    // Resolves each path under the scene's folder, and rewrites the prefab when its second section
    // resolves it, after the first read of the file.
    class RewritingResolver final : public Scene::ISceneAssetResolver
    {
      public:
        std::filesystem::path prefab;
        mutable int prefabResolves = 0;

        std::filesystem::path GetAssetRoot() const override { return prefab.parent_path(); }
        std::vector<std::filesystem::path> GetSourceRoots() const override { return {prefab.parent_path()}; }
        std::filesystem::path ResolveAssetPath(const std::filesystem::path& authoredPath) const override
        {
            if (authoredPath == prefab.filename() && ++prefabResolves == 2)
            {
                EXPECT_TRUE(WriteFile(prefab, "[prefab version=1]\n[entity id=\"root\"]\nName.value = \"Changed\"\n"));
            }
            return prefab.parent_path() / authoredPath;
        }
        GUID ResolveGuid(const GUID& guid) const override { return guid; }
        GUID GetOrCreateAssetGuid(const std::filesystem::path&) override { return GUID::Null(); }
        bool TryGetPathAndType(const GUID&, std::filesystem::path&, AssetType&) const override { return false; }
        bool TryGetGuidAndType(const std::filesystem::path&, GUID&, AssetType&) const override { return false; }
    };
    const auto scenePath = MakeTempPath("parsed_once.scene");
    RewritingResolver resolver;
    resolver.prefab = scenePath.parent_path() / "parsed_once.prefab";
    ASSERT_TRUE(WriteFile(resolver.prefab, "[prefab version=1]\n[entity id=\"root\"]\nName.value = \"First\"\n"));
    ASSERT_TRUE(WriteFile(scenePath, "[scene name=\"S\" version=1]\n"
                                     "[resource id=\"p\" path=\"parsed_once.prefab\"]\n"
                                     "[prefab id=\"a\" source=\"p\"]\n"
                                     "[prefab id=\"b\" source=\"p\"]\n"
                                     "[prefab id=\"c\" source=\"p\"]\n"));
    Scene::SceneReadOptions options{};
    options.AssetResolver = &resolver;

    const Scene::SceneReadResult read = Scene::ReadSceneDocument(scenePath, options);
    ASSERT_TRUE(read) << read.Error->message;
    ASSERT_EQ(resolver.prefabResolves, 1) << "the read resolves the prefab resource once";
    ECS::World world;
    ASSERT_TRUE(Scene::InstantiateSceneDocument(world, read.Document));
    EXPECT_EQ(resolver.prefabResolves, 1) << "the instantiate resolves no source path again";
    for (const char* instance : {"a", "b", "c"})
    {
        const auto* name = world.GetComponent<Components::Name>(FindByTag(world, instance));
        ASSERT_NE(name, nullptr) << instance;
        EXPECT_EQ(name->View(), "First") << instance;
    }
}

// The instantiate places a subscene from the file that the read resolved, even when the resolver
// gives another file for the same path between the read and the instantiate.
TEST(SceneIO, ASubsceneIsPlacedFromTheFileTheReadResolved)
{
    const auto scenePath = MakeTempPath("subscene_resolved_once.scene");
    const auto readRoot = scenePath.parent_path() / "subscene_resolved_once_read";
    const auto laterRoot = scenePath.parent_path() / "subscene_resolved_once_later";
    std::filesystem::create_directories(readRoot);
    std::filesystem::create_directories(laterRoot);
    ASSERT_TRUE(WriteFile(readRoot / "area.scene", "[scene name=\"A\" version=1]\n[entity id=\"root\"]\nName.value = \"Read\"\n"));
    ASSERT_TRUE(WriteFile(laterRoot / "area.scene", "[scene name=\"A\" version=1]\n[entity id=\"root\"]\nName.value = \"Later\"\n"));
    ASSERT_TRUE(WriteFile(scenePath, "[scene name=\"S\" version=1]\n"
                                     "[resource id=\"a\" path=\"area.scene\"]\n"
                                     "[subscene id=\"area\" source=\"a\"]\nenabled = true\n"));
    FakeAssetResolver resolver;
    resolver.SetRoot(readRoot);
    Scene::SceneReadOptions options{};
    options.AssetResolver = &resolver;

    const Scene::SceneReadResult read = Scene::ReadSceneDocument(scenePath, options);
    ASSERT_TRUE(read) << read.Error->message;
    resolver.SetRoot(laterRoot);
    ECS::World world;
    const Scene::SceneInstantiateResult placed = Scene::InstantiateSceneDocument(world, read.Document);
    ASSERT_TRUE(placed) << placed.Error->message;

    const auto* name = world.GetComponent<Components::Name>(FindByTag(world, "area.root"));
    ASSERT_NE(name, nullptr);
    EXPECT_EQ(name->View(), "Read");
}

// An empty path fails the read, and the error says that the file was not read.
TEST(SceneIO, AnEmptyPathFailsWithAReadError)
{
    ECS::World world;
    const auto readResult = Scene::ReadSceneInto(world, std::filesystem::path{}, Scene::SceneReadOptions{});
    ASSERT_FALSE(readResult);
    EXPECT_EQ(readResult.Error->message, "Failed to read file");
    EXPECT_FALSE(readResult.Error->worldCleared);
}

// Both entities of a duplicate id are named, and the fix is stated.
TEST(SceneIO, DuplicateEntityIdNamesBothLinesAndTheFix)
{
    const auto scenePath = MakeTempPath("duplicate_ids.scene");
    ASSERT_TRUE(WriteFile(scenePath,
                          "[scene name=\"Dupes\" version=1]\n"
                          "\n"
                          "[entity id=\"same\"]\n"
                          "Transform.position = (0, 0, 0)\n"
                          "\n"
                          "[entity id=\"same\"]\n"
                          "Transform.position = (1, 1, 1)\n"));

    ECS::World world;
    const auto readResult = Scene::ReadSceneInto(world, scenePath, Scene::SceneReadOptions{});
    ASSERT_FALSE(readResult);

    const auto& err = *readResult.Error;
    EXPECT_EQ(err.line, 6);
    EXPECT_EQ(err.message, "Two objects have the id \"same\": an entity on line 3 and an entity on line 6. "
                           "Change the id on line 6 to \"same_2\" in a text editor. "
                           "A parent or a reference that uses the old id then means the object on line 3.");
}

// The objects of a subscene have ids that start with its id. With the id of another object, one id would name two.
TEST(SceneIO, ASubsceneWithTheIdOfAnotherObjectIsRefused)
{
    const auto scenePath = MakeTempPath("subscene_id.scene");
    struct Case
    {
        const char* Sections;
        const char* OtherName;
        int OtherLine;
        int SubsceneLine;
    };
    const Case cases[] = {
        {"[entity id=\"village\"]\n[subscene id=\"village\" source=\"v\"]\n", "an entity", 3, 4},
        {"[subscene id=\"village\" source=\"v\"]\n[entity id=\"village\"]\n", "an entity", 4, 3},
        {"[prefab id=\"village\" source=\"v\"]\n[subscene id=\"village\" source=\"v\"]\n", "a prefab instance", 3, 4},
        {"[subscene id=\"village\" source=\"v\"]\n[subscene id=\"village\" source=\"v\"]\n", "a subscene", 3, 4},
    };
    for (const Case& given : cases)
    {
        SCOPED_TRACE(given.Sections);
        ASSERT_TRUE(WriteFile(scenePath, "[scene name=\"Main\" version=1]\n[resource id=\"v\" path=\"v.scene\"]\n" +
                                             std::string(given.Sections)));
        ECS::World world;
        const auto readResult = Scene::ReadSceneInto(world, scenePath, Scene::SceneReadOptions{});
        ASSERT_FALSE(readResult);
        EXPECT_EQ(readResult.Error->line, given.SubsceneLine);
        EXPECT_EQ(readResult.Error->message,
                  std::format("Two objects have the id \"village\": {0} on line {1} and a subscene on line {2}. Change "
                              "the id on line {2} to \"village_2\" in a text editor. A parent or a reference that uses "
                              "the old id then means the object on line {1}. In each field and each parent that names "
                              "an object of the subscene on line {2}, change \"village.\" to \"village_2.\".",
                              given.OtherName, given.OtherLine, given.SubsceneLine));
    }
}

// A load that left such a section out would lose it at the next save.
TEST(SceneIO, ASectionThatPlacesAFileNeedsAnIdAndASource)
{
    const auto scenePath = MakeTempPath("section_without_id.scene");
    for (const std::string type : {"subscene", "prefab"})
    {
        for (const std::string attributes :
             {"source=\"v\"", "id=\"\" source=\"v\"", "id=\"yard\"", "id=\"yard\" source=\"\""})
        {
            const std::string section = "[" + type + " " + attributes + "]\n";
            SCOPED_TRACE(section);
            ASSERT_TRUE(WriteFile(scenePath, "[scene name=\"Main\" version=1]\n"
                                             "[resource id=\"v\" path=\"v.scene\"]\n" + section));
            ECS::World world;
            const auto readResult = Scene::ReadSceneInto(world, scenePath, Scene::SceneReadOptions{});
            ASSERT_FALSE(readResult);
            EXPECT_EQ(readResult.Error->line, 3);
            EXPECT_EQ(readResult.Error->message, "Line 3: a [" + type + "] section needs id and source: [" + type +
                                                     " id=\"...\" source=\"...\"]");
        }
    }
}

// Entities whose parents form a cycle are refused, and a chain of the same entities without the cycle loads.
TEST(SceneIO, AParentCycleIsRefused)
{
    const auto cyclePath = MakeTempPath("parent_cycle.scene");
    ASSERT_TRUE(WriteFile(cyclePath,
                          "[scene name=\"Cycle\" version=1]\n"
                          "\n"
                          "[entity id=\"a\" parent=\"c\"]\n"
                          "\n"
                          "[entity id=\"b\" parent=\"a\"]\n"
                          "\n"
                          "[entity id=\"c\" parent=\"b\"]\n"));
    ECS::World cycleWorld;
    const auto refused = Scene::ReadSceneInto(cycleWorld, cyclePath, Scene::SceneReadOptions{});
    ASSERT_FALSE(refused);
    EXPECT_EQ(refused.Error->message, "Cycle detected in parent chain");

    const auto chainPath = MakeTempPath("parent_chain.scene");
    ASSERT_TRUE(WriteFile(chainPath,
                          "[scene name=\"Chain\" version=1]\n"
                          "\n"
                          "[entity id=\"a\"]\n"
                          "\n"
                          "[entity id=\"b\" parent=\"a\"]\n"
                          "\n"
                          "[entity id=\"c\" parent=\"b\"]\n"));
    ECS::World chainWorld;
    const auto loaded = Scene::ReadSceneInto(chainWorld, chainPath, Scene::SceneReadOptions{});
    EXPECT_TRUE(loaded) << loaded.Error->message;
}

// A part of an instance is under the instance's root, so a parent chain that leaves an instance through one of its
// parts and comes back to it is a cycle too. The read refuses it, before the clear.
TEST(SceneIO, AParentCycleThroughAPartOfAnInstanceIsRefused)
{
    const auto prefabPath = MakeTempPath("cycle_lamp.prefab");
    ASSERT_TRUE(WriteFile(prefabPath, "[prefab version=1]\n[entity id=\"root\"]\n[entity id=\"bulb\" parent=\"root\"]\n"));
    const auto cyclePath = MakeTempPath("parent_cycle_through_a_part.scene");
    ASSERT_TRUE(WriteFile(cyclePath, "[scene name=\"Cycle\" version=1]\n"
                                     "[resource id=\"lamp\" path=\"cycle_lamp.prefab\"]\n"
                                     "[prefab id=\"lamp\" source=\"lamp\" parent=\"moth\"]\n"
                                     "[entity id=\"moth\" parent=\"lamp.bulb\"]\n"));
    ECS::World world;
    const auto refused = Scene::ReadSceneInto(world, cyclePath, Scene::SceneReadOptions{});
    ASSERT_FALSE(refused);
    EXPECT_EQ(refused.Error->message, "Cycle detected in parent chain");
    EXPECT_FALSE(refused.Error->worldCleared);
}

// A failure before the clear leaves the world as it was.
TEST(SceneIO, ReplaceLoadFailingBeforeClear_LeavesTheWorldAndSaysSo)
{
    const auto scenePath = MakeTempPath("fails_before_clear.scene");
    // Duplicate entity ids fail ValidateDocument, which runs before World::Clear.
    ASSERT_TRUE(WriteFile(scenePath, "[scene name=\"Dupes\" version=1]\n[entity id=\"same\"]\n[entity id=\"same\"]\n"));
    ECS::World world;
    const ECS::EntityHandle outgoing = world.CreateEntity();

    const auto refused = Scene::ReadSceneInto(world, scenePath, Scene::SceneReadOptions{});
    ASSERT_FALSE(refused);
    EXPECT_FALSE(refused.Error->worldCleared);
    EXPECT_EQ(world.GetEntityCount(), 1u);
    EXPECT_TRUE(world.IsValid(outgoing));
}

// An additive load never clears, and a failed one leaves none of its entities: the scene stops at its subscene, and so
// does a scene that places it as a subscene.
TEST(SceneIO, AdditiveLoadFailing_LeavesTheWorldAsItWas)
{
    const auto scenePath = MakeTempPath("partial_additive.scene");
    ASSERT_TRUE(WriteSceneThatStopsAtItsSubscene(scenePath, kGoodOne));
    const auto outerPath = scenePath.parent_path() / "partial_additive_outer.scene";
    ASSERT_TRUE(WriteFile(outerPath, "[scene name=\"Outer\" version=1]\n[resource id=\"part\" path=\"" +
                                         PathToUtf8(scenePath) +
                                         "\"]\n[entity id=\"outer_one\"]\n[subscene id=\"yard\" source=\"part\"]\n"));

    for (const std::filesystem::path& path : {scenePath, outerPath})
    {
        SCOPED_TRACE(PathToUtf8(path));
        ECS::World world;
        const ECS::EntityHandle open = world.CreateEntity();
        EndOfMemory end(world);
        const auto stopped =
            Scene::ReadSceneInto(world, path, {}, {.ClearWorldFirst = false, .EmbedMaterializer = &end});
        ASSERT_FALSE(stopped);
        EXPECT_TRUE(stopped.Error->message.starts_with(kSubsceneNotPlaced)) << stopped.Error->message;
        EXPECT_FALSE(stopped.Error->worldCleared);
        EXPECT_EQ(world.GetEntityCount(), 1u);
        EXPECT_TRUE(world.IsValid(open));
    }
}

// The clean-up of a failed additive load names what the load created: an entity that other code made meanwhile stays.
TEST(SceneIO, AdditiveLoadFailing_KeepsAnEntityThatOtherCodeMadeDuringTheLoad)
{
    const auto scenePath = MakeTempPath("partial_additive_embed.scene");
    ASSERT_TRUE(WriteSceneThatStopsAtItsSubscene(scenePath, ""));

    struct EntityMaker final : Scene::ISceneEmbedMaterializer
    {
        ECS::World World;
        ECS::EntityHandle Made;
        EndOfMemory End{World};

        bool Materialize(const Scene::SceneReadContext& context, const GUID& embedGuid, std::string_view embedId,
                         AssetType assetType, std::string_view typeName,
                         const std::unordered_map<std::string, std::string>& properties, AssetReference& outRef,
                         std::string* outError) override
        {
            Made = World.CreateEntity();
            return End.Materialize(context, embedGuid, embedId, assetType, typeName, properties, outRef, outError);
        }
    } maker;

    ASSERT_FALSE(Scene::ReadSceneInto(maker.World, scenePath, {},
                                      {.ClearWorldFirst = false, .EmbedMaterializer = &maker}));
    EXPECT_TRUE(maker.World.IsValid(maker.Made));
    EXPECT_EQ(maker.World.GetEntityCount(), 1u);
}

// ---------------------------------------------------------------------------
// Degraded loads: a scene this build cannot fully apply still opens.
//
// The canonical case is a stale-codegen binary meeting a scene authored against
// newer reflection tables — an enumerator the running build has never heard of.
// That used to abort the entire load, costing the user every entity in the file
// to save them from one bad word. These pin the replacement contract: the scene
// loads, the damage is enumerated, and the authored text survives a re-save.
// ---------------------------------------------------------------------------
namespace
{
// The canonical stale-codegen case, exactly. SplineFence.SpanGrade is a reflected enum field whose
// enumerator NAMES live in this binary's reflection tables (Racked/Stepped/Sheared), so
// "Cantilevered" is what a scene saved by a NEWER build looks like to an older one. The codec
// rejects it, and the old behaviour was to abort the entire load over that one word.
//
// One bad assignment, with a good field after it on the same component and a wholly good sibling
// entity, so "the load kept going" is provable rather than assumed.
const char* const kSceneWithUnknownEnumValue =
    "[scene name=\"Degraded\" version=1]\n"
    "\n"
    "[entity id=\"fence\"]\n"
    "Transform.position = (1, 2, 3)\n"
    "SplineFence.SpanGrade = Cantilevered\n"
    "SplineFence.Seed = 4242\n"
    "\n"
    "[entity id=\"bystander\"]\n"
    "Transform.position = (9, 9, 9)\n";

// A run saved while SplineExtrude still had a Rectangle profile. A wall is its own recipe now.
const char* const kSceneWithRetiredRectangleExtrude =
    "[scene name=\"RetiredRectangle\" version=1]\n"
    "\n"
    "[entity id=\"rampart\"]\n"
    "SplineExtrude.Profile = Rectangle\n"
    "SplineExtrude.Width = 0.8\n";

// Light is a HAND-WRITTEN schema, not the reflection one, and it rejects a malformed value through
// its own parser. Tolerating a bad value must not be a property of the reflection schema alone.
const char* const kSceneWithBadHandWrittenValue =
    "[scene name=\"DegradedHandWritten\" version=1]\n"
    "\n"
    "[entity id=\"lamp\"]\n"
    "Light.enabled = true\n"
    "Light.type = NotANumber\n"
    "Light.intensity = 7\n";
} // namespace

// The load succeeds and keeps everything it could apply. Only the one bad assignment is missing —
// not the component, not the entity, and above all not the rest of the scene.
TEST(SceneIO, UnknownEnumValueDegradesTheLoadInsteadOfAbortingIt)
{
    const auto scenePath = MakeTempPath("degraded_enum.scene");
    ASSERT_TRUE(WriteFile(scenePath, kSceneWithUnknownEnumValue));

    ECS::World world;
    Scene::SceneReadOptions opts{};

    const Scene::SceneInstantiateResult readResult = Scene::ReadSceneInto(world, scenePath, opts);
    ASSERT_TRUE(readResult)
        << "one unreadable enumerator must not cost the caller the whole scene";
    const Scene::SceneDegradation& degradation = readResult.Degradation;

    const ECS::EntityHandle fence = FindByTag(world, "fence");
    const ECS::EntityHandle bystander = FindByTag(world, "bystander");
    ASSERT_TRUE(fence.IsValid());
    ASSERT_TRUE(bystander.IsValid()) << "entities after the bad one must still load";

    // Every entity in the file arrived: components skip, entities do not.
    EXPECT_NE(world.GetComponent<Components::Transform>(fence), nullptr);
    EXPECT_NE(world.GetComponent<Components::Transform>(bystander), nullptr);

    // The component carrying the bad field is present, with its GOOD fields applied. The grouped
    // apply parses into a scratch buffer it discards on the first bad value, so without the
    // per-property retry this component would exist holding nothing but defaults.
    const auto* spline = world.GetComponent<Components::SplineFence>(fence);
    ASSERT_NE(spline, nullptr) << "the component itself must survive one bad field";
    EXPECT_EQ(spline->Seed, 4242u) << "a field authored AFTER the bad one must still be applied";

    ASSERT_TRUE(degradation.IsDegraded());
    ASSERT_EQ(degradation.skips.size(), 1u) << "exactly the one bad assignment, not the component";
    const Scene::SceneDegradation::Skip& skip = degradation.skips[0];
    EXPECT_EQ(skip.entityId, "fence");
    EXPECT_EQ(skip.component, "SplineFence");
    EXPECT_EQ(skip.field, "SpanGrade") << "the census echoes the AUTHORED spelling";
    EXPECT_NE(skip.message.find("Cantilevered"), std::string::npos)
        << "the message must name the value that could not be read: " << skip.message;
    EXPECT_EQ(skip.line, 5) << "the census points at the offending line";
    EXPECT_TRUE(skip.preserved) << "a known field's authored text has a line to survive in";
}

// A scene saved with a Rectangle extrude still opens once the profile is retired: the run loads
// with its other fields, the Profile line is reported by name as a value this build cannot read,
// and its text is kept so a save does not erase it. Nothing converts it into a wall.
TEST(SceneIO, ARetiredRectangleExtrudeLoadsAndReportsItsProfile)
{
    const auto scenePath = MakeTempPath("retired_rectangle_extrude.scene");
    ASSERT_TRUE(WriteFile(scenePath, kSceneWithRetiredRectangleExtrude));

    ECS::World world;
    Scene::SceneReadOptions opts{};
    const Scene::SceneInstantiateResult loadResult = Scene::ReadSceneInto(world, scenePath, opts);
    ASSERT_TRUE(loadResult);
    const Scene::SceneDegradation& degradation = loadResult.Degradation;

    const ECS::EntityHandle rampart = FindByTag(world, "rampart");
    ASSERT_TRUE(rampart.IsValid());
    const auto* extrude = world.GetComponent<Components::SplineExtrude>(rampart);
    ASSERT_NE(extrude, nullptr);
    EXPECT_FLOAT_EQ(extrude->Width, 0.8f);
    EXPECT_EQ(extrude->Profile, Components::SplineExtrudeProfile::Bevel);
    EXPECT_EQ(world.GetComponent<Components::SplineWall>(rampart), nullptr);

    ASSERT_EQ(degradation.skips.size(), 1u);
    const Scene::SceneDegradation::Skip& skip = degradation.skips[0];
    EXPECT_EQ(skip.component, "SplineExtrude");
    EXPECT_EQ(skip.field, "Profile");
    EXPECT_NE(skip.message.find("Rectangle"), std::string::npos) << skip.message;
    EXPECT_TRUE(skip.preserved);
}

// The same contract through a hand-written schema, which parses values with its own code rather than
// the reflected field codecs.
TEST(SceneIO, BadValueOnAHandWrittenSchemaAlsoDegradesInsteadOfAborting)
{
    const auto scenePath = MakeTempPath("degraded_handwritten.scene");
    ASSERT_TRUE(WriteFile(scenePath, kSceneWithBadHandWrittenValue));

    ECS::World world;
    Scene::SceneReadOptions opts{};

    const Scene::SceneInstantiateResult readResult = Scene::ReadSceneInto(world, scenePath, opts);
    ASSERT_TRUE(readResult);
    const Scene::SceneDegradation& degradation = readResult.Degradation;

    const ECS::EntityHandle lamp = FindByTag(world, "lamp");
    ASSERT_TRUE(lamp.IsValid());
    const auto* light = world.GetComponent<Components::Light>(lamp);
    ASSERT_NE(light, nullptr);
    EXPECT_FLOAT_EQ(light->Intensity, 7.0f)
        << "a field authored AFTER the bad one must still be applied";

    ASSERT_EQ(degradation.skips.size(), 1u);
    EXPECT_EQ(degradation.skips[0].component, "Light");
    EXPECT_EQ(degradation.skips[0].field, "type");
}

// A clean scene reports no degradation — the census must not cry wolf, or the save guard it feeds
// becomes noise the user learns to click through.
TEST(SceneIO, CleanLoadReportsNoDegradation)
{
    const auto scenePath = MakeTempPath("degraded_none.scene");
    ASSERT_TRUE(WriteFile(scenePath,
                          "[scene name=\"Fine\" version=1]\n"
                          "\n"
                          "[entity id=\"only\"]\n"
                          "Transform.position = (0, 0, 0)\n"
                          "Light.intensity = 2\n"));

    ECS::World world;
    Scene::SceneReadOptions opts{};

    const Scene::SceneInstantiateResult sceneRead = Scene::ReadSceneInto(world, scenePath, opts);
    ASSERT_TRUE(sceneRead);
    const Scene::SceneDegradation& degradation = sceneRead.Degradation;
    EXPECT_FALSE(degradation.IsDegraded());
    EXPECT_EQ(degradation.skips.size(), 0u);
    EXPECT_EQ(degradation.DroppedCount(), 0u);
}

// The point of preserving: load a scene this build cannot fully read, save it, and the authored text
// is still there. Without it, opening a scene in a stale build and pressing Ctrl+S silently rewrites
// the user's data to whatever the field defaulted to.
TEST(SceneIO, DegradedSceneRoundTripsThePreservedTextThroughSave)
{
    const auto scenePath = MakeTempPath("degraded_roundtrip.scene");
    ASSERT_TRUE(WriteFile(scenePath, kSceneWithUnknownEnumValue));

    ECS::World world;
    Scene::SceneReadOptions opts{};
    const Scene::SceneInstantiateResult loadResult = Scene::ReadSceneInto(world, scenePath, opts);
    ASSERT_TRUE(loadResult);
    const Scene::SceneDegradation& degradation = loadResult.Degradation;
    ASSERT_EQ(degradation.skips.size(), 1u);
    ASSERT_TRUE(degradation.skips[0].preserved);

    const auto savedPath = MakeTempPath("degraded_roundtrip_saved.scene");
    ASSERT_TRUE(Scene::WriteSceneFile(world, savedPath));

    std::string saved;
    ASSERT_TRUE(ReadFile(savedPath, saved));
    EXPECT_NE(saved.find("SplineFence.SpanGrade = Cantilevered"), std::string::npos)
        << "the authored text must be written back, not the default it fell back to:\n"
        << saved;

    // Substituted into the field's own line, not appended: the parser coalesces repeated keys
    // last-write-wins, so a second Light.type line would shadow the real one forever.
    std::size_t typeLines = 0;
    for (std::size_t at = saved.find("SplineFence.SpanGrade"); at != std::string::npos;
         at = saved.find("SplineFence.SpanGrade", at + 1))
        ++typeLines;
    EXPECT_EQ(typeLines, 1u) << "exactly one SplineFence.SpanGrade line:\n" << saved;

    // And it survives the next load the same way, so the file is stable under repeated open/save
    // rather than degrading a little further each time.
    ECS::World reloaded;
    Scene::SceneReadOptions reopen{};
    const Scene::SceneInstantiateResult readResult = Scene::ReadSceneInto(reloaded, savedPath, reopen);
    ASSERT_TRUE(readResult);
    const Scene::SceneDegradation& again = readResult.Degradation;
    ASSERT_EQ(again.skips.size(), 1u);
    EXPECT_EQ(again.skips[0].field, "SpanGrade");
    EXPECT_TRUE(again.skips[0].preserved);
}

// The preserved text is a fallback for a value nobody has replaced — not a veto over the user. Once
// the field is written for real, that value is the truth and the stale authored text must not be
// reinstated over it on the next save.
TEST(SceneIO, WritingThePreservedFieldSupersedesTheAuthoredText)
{
    const auto scenePath = MakeTempPath("degraded_superseded.scene");
    ASSERT_TRUE(WriteFile(scenePath, kSceneWithUnknownEnumValue));

    ECS::World world;
    Scene::SceneReadOptions opts{};
    const Scene::SceneInstantiateResult sceneRead = Scene::ReadSceneInto(world, scenePath, opts);
    ASSERT_TRUE(sceneRead);
    const Scene::SceneDegradation& degradation = sceneRead.Degradation;

    // There has to BE an override for the write to supersede, or the absence asserted below is
    // equally what a dead preservation path produces.
    ASSERT_EQ(degradation.skips.size(), 1u);
    ASSERT_TRUE(degradation.skips[0].preserved);

    const ECS::EntityHandle fence = FindByTag(world, "fence");
    ASSERT_TRUE(fence.IsValid());
    auto* spline = world.GetComponentForWrite<Components::SplineFence>(fence);
    ASSERT_NE(spline, nullptr);
    spline->SpanGrade = Components::SplineSpanGrade::Stepped;

    const auto savedPath = MakeTempPath("degraded_superseded_saved.scene");
    ASSERT_TRUE(Scene::WriteSceneFile(world, savedPath));

    std::string saved;
    ASSERT_TRUE(ReadFile(savedPath, saved));
    EXPECT_EQ(saved.find("Cantilevered"), std::string::npos)
        << "a real write to the field must win over the preserved text:\n"
        << saved;

    // Positive control. Absence of the authored text is also what a completely dead preservation
    // path produces, so without this the assertion above cannot tell "supersession worked" from
    // "nothing was ever preserved" — and a mutation that silently accepts every field passes it.
    EXPECT_NE(saved.find("SplineFence.SpanGrade = Stepped"), std::string::npos)
        << "the written value itself must reach the file:\n"
        << saved;
}

namespace
{
// Transform.rotation takes four numbers, so the load refuses this line and a save keeps it as written. Transform has
// no reflected field of this name: the save compares the text of the field.
const char* const kSceneWithARotationOfThreeNumbers = "[scene name=\"Yard\" version=1]\n"
                                                      "\n"
                                                      "[entity id=\"crate\"]\n"
                                                      "Transform.position = (1, 2, 3)\n"
                                                      "Transform.rotation = (0, 90, 0)\n";

// Loads kSceneWithARotationOfThreeNumbers from the file `file` into `world` and returns the crate.
ECS::EntityHandle LoadCrateWithAKeptRotation(ECS::World& world, const char* file)
{
    const auto scenePath = MakeTempPath(file);
    EXPECT_TRUE(WriteFile(scenePath, kSceneWithARotationOfThreeNumbers));
    const Scene::SceneInstantiateResult loaded = Scene::ReadSceneInto(world, scenePath, Scene::SceneReadOptions{});
    EXPECT_TRUE(loaded);
    EXPECT_EQ(loaded.Degradation.skips.size(), 1u);
    if (loaded.Degradation.skips.size() == 1u)
    {
        EXPECT_EQ(loaded.Degradation.skips[0].field, "rotation");
        EXPECT_TRUE(loaded.Degradation.skips[0].preserved) << "precondition: the save keeps the line";
    }
    return FindByTag(world, "crate");
}
} // namespace

// A person turns an object whose rotation line could not be read, and saves. The file holds the new rotation, not the
// old line, also when this save is the first one after the load.
TEST(SceneIO, AnEditBeforeTheFirstSaveReplacesTheKeptLineOfAFieldWithoutReflectedBytes)
{
    ECS::World world;
    const ECS::EntityHandle crate = LoadCrateWithAKeptRotation(world, "kept_rotation_edited.scene");
    auto* transform = world.GetComponentForWrite<Components::Transform>(crate);
    ASSERT_NE(transform, nullptr);
    *transform = Components::Transform::FromTRS(transform->Position, Mathematics::Quaternion{0.6f, 0.0f, 0.8f, 0.0f},
                                                Mathematics::Vector3{1.0f, 1.0f, 1.0f});

    const auto savedPath = MakeTempPath("kept_rotation_edited_saved.scene");
    ASSERT_TRUE(Scene::WriteSceneFile(world, savedPath));

    std::string saved;
    ASSERT_TRUE(ReadFile(savedPath, saved));
    EXPECT_EQ(saved.find("(0, 90, 0)"), std::string::npos) << saved;
    ECS::World reopened;
    const Scene::SceneInstantiateResult again = Scene::ReadSceneInto(reopened, savedPath, Scene::SceneReadOptions{});
    ASSERT_TRUE(again);
    EXPECT_FALSE(again.Degradation.IsDegraded());
    const auto* turned = reopened.GetComponent<Components::Transform>(FindByTag(reopened, "crate"));
    ASSERT_NE(turned, nullptr);
    EXPECT_NEAR(turned->GetRotation().GetGLM().y, 0.8f, 1e-5f) << saved;
}

// The other half of the rule: an edit of another field of the component keeps the line, in each save.
TEST(SceneIO, AnEditOfAnotherFieldLeavesTheKeptLineOfAFieldWithoutReflectedBytes)
{
    ECS::World world;
    const ECS::EntityHandle crate = LoadCrateWithAKeptRotation(world, "kept_rotation_moved.scene");
    auto* transform = world.GetComponentForWrite<Components::Transform>(crate);
    ASSERT_NE(transform, nullptr);
    transform->Position = Mathematics::WorldPosition{4.0, 5.0, 6.0};

    for (const char* file : {"kept_rotation_moved_saved.scene", "kept_rotation_moved_saved_again.scene"})
    {
        const auto savedPath = MakeTempPath(file);
        ASSERT_TRUE(Scene::WriteSceneFile(world, savedPath));
        std::string saved;
        ASSERT_TRUE(ReadFile(savedPath, saved));
        EXPECT_NE(saved.find("Transform.position = (4, 5, 6)\n"), std::string::npos) << saved;
        EXPECT_NE(saved.find("Transform.rotation = (0, 90, 0)\n"), std::string::npos) << saved;
    }
}

// The scale of a Transform is computed from its basis, so a turn can move its last digit: after a turn by 120 degrees
// about y, a scale of 1 reads 0.99999994. That is no edit of the scale, so a save keeps the refused scale line. A small
// edit of the scale takes its place.
TEST(SceneIO, ATurnThatRoundsTheScaleLeavesTheKeptScaleLine)
{
    const auto scenePath = MakeTempPath("kept_scale_turned.scene");
    ASSERT_TRUE(WriteFile(scenePath, "[scene name=\"Yard\" version=1]\n\n[entity id=\"crate\"]\n"
                                     "Transform.scale = (2, oops, 2)\n"));
    ECS::World world;
    const Scene::SceneInstantiateResult loaded = Scene::ReadSceneInto(world, scenePath, Scene::SceneReadOptions{});
    ASSERT_TRUE(loaded);
    ASSERT_EQ(loaded.Degradation.skips.size(), 1u);
    ASSERT_TRUE(loaded.Degradation.skips[0].preserved) << "precondition: the save keeps the line";
    auto* transform = world.GetComponentForWrite<Components::Transform>(FindByTag(world, "crate"));
    ASSERT_NE(transform, nullptr);
    const Mathematics::Quaternion turn =
        Mathematics::Quaternion::FromAxisAngle({0.0f, 1.0f, 0.0f}, Mathematics::ToRadians(120.0f));

    *transform = Components::Transform::FromTRS(transform->Position, turn, transform->GetScale());
    ASSERT_NE(transform->GetScale().x, 1.0f) << "precondition: the turn rounds the scale";
    const std::string turned = SavedSceneText(world, "kept_scale_turned_saved.scene");
    EXPECT_NE(turned.find("Transform.scale = (2, oops, 2)\n"), std::string::npos) << turned;

    // The first save gave the object a place in the hierarchy, so its components moved.
    transform = world.GetComponentForWrite<Components::Transform>(FindByTag(world, "crate"));
    ASSERT_NE(transform, nullptr);
    *transform = Components::Transform::FromTRS(transform->Position, turn, {1.0f, 1.0001f, 1.0f});
    const std::string scaled = SavedSceneText(world, "kept_scale_edited_saved.scene");
    EXPECT_EQ(scaled.find("oops"), std::string::npos) << scaled;
}

// A scale that mirrors two axes is a half turn, so the scale line behind the refused rotation line changes the
// rotation. Nobody changed the field after the load, so a save keeps the refused line.
TEST(SceneIO, AKeptLineStaysWhenALaterLineOfItsBlockChangesTheField)
{
    const auto scenePath = MakeTempPath("kept_rotation_before_scale.scene");
    ASSERT_TRUE(WriteFile(scenePath, "[scene name=\"Yard\" version=1]\n\n[entity id=\"crate\"]\n"
                                     "Transform.rotation = (0, 90, 0)\n"
                                     "Transform.scale = (-1, 1, -1)\n"));
    ECS::World world;
    ASSERT_TRUE(Scene::ReadSceneInto(world, scenePath, Scene::SceneReadOptions{}));
    const auto* transform = world.GetComponent<Components::Transform>(FindByTag(world, "crate"));
    ASSERT_NE(transform, nullptr);
    ASSERT_NEAR(transform->GetRotation().GetGLM().y, 1.0f, 1e-5f) << "precondition: the scale line turns the crate";

    const std::string saved = SavedSceneText(world, "kept_rotation_before_scale_saved.scene");
    EXPECT_NE(saved.find("Transform.rotation = (0, 90, 0)\n"), std::string::npos) << saved;
}

namespace
{
// Writes the entity and the order of a KeptReferenceProbe. A program that a module brings can change how a schema
// writes the same bytes: WritesNoEntity is that change.
class KeptReferenceProbeSchema final : public Scene::ISceneComponentSchema
{
  public:
    static inline bool WritesNoEntity = false;

    std::string_view GetComponentName() const override { return "KeptReferenceProbe"; }
    ECS::ComponentTypeId GetOwnedComponentType() const override
    {
        return ECS::GetComponentTypeId<KeptReferenceProbe>();
    }

    // The line names an entity.
    bool LinesFollowComponentBytes() const override { return false; }

    void Serialize(const ECS::World& world, ECS::EntityHandle entity, const Scene::SceneWriteContext& ctx,
                   std::vector<std::string>& outLines) const override
    {
        const auto* probe = world.GetComponent<KeptReferenceProbe>(entity);
        if (!probe)
            return;
        const std::string target = Scene::FormatEntityReferenceForSave(ctx, probe->Target);
        outLines.push_back("KeptReferenceProbe.target = " +
                           (WritesNoEntity ? "none" : target.empty() ? Scene::FormatQuoted({}) : target));
        outLines.push_back("KeptReferenceProbe.order = " + std::to_string(probe->Order));
    }

    bool ApplyProperty(ECS::World& world, ECS::EntityHandle entity, const Scene::SceneReadContext& ctx,
                       std::string_view property, std::string_view value, std::string* outError) const override
    {
        KeptReferenceProbe probe;
        Scene::CopyStoredComponent(probe, world.GetComponent<KeptReferenceProbe>(entity));
        if (property != "target" && property != "order")
            return Scene::ReportUnknownField(ctx, GetComponentName(), property, outError);
        if (property == "target" ? !Scene::TryResolveEntityReference(ctx, value, probe.Target)
                                 : !Scene::ParseInteger(value, probe.Order, outError))
            return false;
        world.AddComponentImmediate(entity, probe);
        return true;
    }
};

// Joins the probe to the registries that a load reads. The registries are process-wide.
bool JoinKeptReferenceProbe()
{
    ECS::ComponentFieldRegistry::Register(ECS::GetComponentTypeId<KeptReferenceProbe>(),
                                          ECS::Reflection<KeptReferenceProbe>::Fields,
                                          ECS::ComponentTypeName<KeptReferenceProbe>());
    ECS::ComponentRegistry::RegisterComponent<KeptReferenceProbe>(
        std::string(ECS::ComponentTypeName<KeptReferenceProbe>()));
    Scene::SceneSchemaRegistry::Register(std::make_unique<KeptReferenceProbeSchema>());
    return true;
}

bool EnsureKeptReferenceProbeJoined()
{
    static const bool joined = JoinKeptReferenceProbe();
    return joined;
}

// Loads a scene from the file `file` whose lever names an entity that the scene does not have, and returns the lever.
ECS::EntityHandle LoadLeverWithAKeptReference(ECS::World& world, const char* file)
{
    EXPECT_TRUE(EnsureKeptReferenceProbeJoined());
    const auto scenePath = MakeTempPath(file);
    EXPECT_TRUE(WriteFile(scenePath, "[scene name=\"Gate\" version=1]\n"
                                     "\n"
                                     "[entity id=\"door\"]\n"
                                     "[entity id=\"lever\"]\n"
                                     "KeptReferenceProbe.target = \"gone\"\n"
                                     "KeptReferenceProbe.order = 5\n"));
    const Scene::SceneInstantiateResult loaded = Scene::ReadSceneInto(world, scenePath, Scene::SceneReadOptions{});
    EXPECT_TRUE(loaded);
    EXPECT_EQ(loaded.Degradation.skips.size(), 1u);
    if (loaded.Degradation.skips.size() == 1u)
        EXPECT_TRUE(loaded.Degradation.skips[0].preserved) << "precondition: the save keeps the line";
    return FindByTag(world, "lever");
}
} // namespace

// A reference to an entity that the scene does not have is a kept line too. The entity that a person sets in its
// place is saved, also by the first save after the load.
TEST(SceneIO, AReferenceSetBeforeTheFirstSaveReplacesTheKeptLine)
{
    ECS::World world;
    const ECS::EntityHandle lever = LoadLeverWithAKeptReference(world, "kept_reference_set.scene");
    auto* probe = world.GetComponentForWrite<KeptReferenceProbe>(lever);
    ASSERT_NE(probe, nullptr);
    probe->Target = FindByTag(world, "door");

    const std::string saved = SavedSceneText(world, "kept_reference_set_saved.scene");

    EXPECT_NE(saved.find("KeptReferenceProbe.target = \"door\"\n"), std::string::npos) << saved;
    EXPECT_EQ(saved.find("\"gone\""), std::string::npos) << saved;
}

// The component is as the load left it, and only the text of its field is different: the save keeps the line.
TEST(SceneIO, AKeptLineStaysWhenTheSchemaWritesTheSameComponentInAnotherWay)
{
    ECS::World world;
    LoadLeverWithAKeptReference(world, "kept_reference_other_text.scene");
    KeptReferenceProbeSchema::WritesNoEntity = true;
    const std::string saved = SavedSceneText(world, "kept_reference_other_text_saved.scene");
    KeptReferenceProbeSchema::WritesNoEntity = false;

    EXPECT_NE(saved.find("KeptReferenceProbe.target = \"gone\"\n"), std::string::npos) << saved;
}

// A line waited for its field, and the field that a module brought did not take it. The line stays until a write.
TEST(SceneIO, ALineThatItsNewFieldDoesNotTakeIsKeptUntilAWrite)
{
    ASSERT_TRUE(EnsureKeptReferenceProbeJoined());
    ECS::World world;
    const ECS::EntityHandle door = world.CreateEntity();
    world.AddComponentImmediate(door, Components::MakeName("door"));
    const ECS::EntityHandle lever = world.CreateEntity();
    world.AddComponentImmediate(lever, KeptReferenceProbe{});
    ECS::PreservedField line;
    line.Component = "KeptReferenceProbe";
    line.Field = "target";
    line.RawText = "\"gone\"";
    line.TypeId = ECS::GetComponentTypeId<KeptReferenceProbe>();
    line.AwaitsField = true;
    Scene::KeepUnappliedLine(world, lever, line);
    const std::string kept = SavedSceneText(world, "kept_after_its_field_came.scene");
    EXPECT_NE(kept.find("KeptReferenceProbe.target = \"gone\"\n"), std::string::npos) << kept;

    world.GetComponentForWrite<KeptReferenceProbe>(lever)->Target = door;
    const std::string written = SavedSceneText(world, "kept_after_its_field_came_written.scene");
    EXPECT_EQ(written.find("\"gone\""), std::string::npos) << written;
}

// No line in front of the refused lines adds their component, and in most cases no other line does. The component has
// its defaults, the load report says that a save keeps each line, and the save does.
TEST(SceneIO, RefusedLinesAreKeptWhenNoLineInFrontOfThemAddsTheirComponent)
{
    const std::vector<std::string> cases[] = {
        {"Light.type = Bogus"},
        {"Light.type = Bogus", "Light.intensity = bright"},
        {"Transform.rotation = (0, 90, 0)"},
        {"Transform.rotation = (0, 90, 0)", "Transform.scale = (1, oops, 1)"},
        {"SplineFence.SpanGrade = Cantilevered"},
        {"BoxColliderShape.halfExtents = (1, oops, 1)"},
    };
    for (const std::vector<std::string>& refused : cases)
    {
        SCOPED_TRACE(refused.front());
        for (const char* goodLine : {"", "Transform.position = (1, 2, 3)\n"})
        {
            std::string text = "[scene name=\"Refused\" version=1]\n\n[entity id=\"lamp\"]\n";
            for (const std::string& line : refused)
                text += line + "\n";
            const auto scenePath = MakeTempPath("refused_lines_alone.scene");
            ASSERT_TRUE(WriteFile(scenePath, text + goodLine));
            ECS::World world;
            const Scene::SceneInstantiateResult loaded =
                Scene::ReadSceneInto(world, scenePath, Scene::SceneReadOptions{});
            ASSERT_TRUE(loaded);
            EXPECT_EQ(loaded.Degradation.DroppedCount(), 0u);
            EXPECT_EQ(Scene::OutstandingSkipCount(world, loaded.Degradation), refused.size());

            const std::string saved = SavedSceneText(world, "refused_lines_alone_saved.scene");
            for (const std::string& line : refused)
                EXPECT_NE(saved.find(line + "\n"), std::string::npos) << saved;
            EXPECT_NE(saved.find(goodLine), std::string::npos) << saved;
        }
    }
}

// The other line of the block names no field, so only the switch line tells about the component. The component is there
// with its switch off, and a save writes the switch line.
TEST(SceneIO, AComponentWithASwitchLineAndAMisspelledLineStaysOff)
{
    const auto scenePath = MakeTempPath("switch_beside_misspelled.scene");
    ASSERT_TRUE(WriteFile(scenePath, "[scene name=\"Off\" version=1]\n\n[entity id=\"lamp\"]\n"
                                     "Light.enabled = false\nLight.brightness = 2\n"));
    ECS::World world;
    ASSERT_TRUE(Scene::ReadSceneInto(world, scenePath, Scene::SceneReadOptions{}));
    EXPECT_TRUE(world.HasComponent<Components::Light>(FindByTag(world, "lamp")));

    const std::string saved = SavedSceneText(world, "switch_beside_misspelled_saved.scene");
    EXPECT_NE(saved.find("Light.enabled = false\n"), std::string::npos) << saved;
}

// A save cannot keep these lines: the component writes no line for the field, or has no field of that name. The load
// adds no component for them, and none that such a component requires. A `Disabled` with a refused line would switch
// the object off, whatever the line says. The lines count as lost while the entity lives, so the save asks first.
TEST(SceneIO, LinesThatASaveCannotKeepAddNoComponent)
{
    const std::vector<std::string> cases[] = {
        {"Disabled.present = flase"},
        {"Disabled.presnt = false"},
        {"SkyEnvironment.AerosolOpticalDepth = thick"},
        {"SkyEnvironment.AerosolOpticalDepth = thick", "SkyEnvironment.haze = 1"},
        {"Spline.closed = @@"},
    };
    for (const std::vector<std::string>& refused : cases)
    {
        SCOPED_TRACE(refused.front());
        std::string text = "[scene name=\"Lost\" version=1]\n\n[entity id=\"lamp\"]\nName.value = \"lamp\"\n";
        for (const std::string& line : refused)
            text += line + "\n";
        const auto scenePath = MakeTempPath("lines_not_kept.scene");
        ASSERT_TRUE(WriteFile(scenePath, text));
        ECS::World world;
        const Scene::SceneInstantiateResult loaded = Scene::ReadSceneInto(world, scenePath, Scene::SceneReadOptions{});
        ASSERT_TRUE(loaded);
        EXPECT_EQ(loaded.Degradation.DroppedCount(), refused.size());
        EXPECT_EQ(Scene::OutstandingSkipCount(world, loaded.Degradation), refused.size());

        const std::string saved = SavedSceneText(world, "lines_not_kept_saved.scene");
        const std::string nameOnly = "[entity id=\"lamp\"]\nName.value = \"lamp\"\n";
        const size_t object = saved.find(nameOnly);
        ASSERT_NE(object, std::string::npos) << saved;
        EXPECT_EQ(saved.find_first_not_of('\n', object + nameOnly.size()), std::string::npos) << saved;
    }
}

// The schema cannot add its component, so the entity does not have it and a save loses the line. The line counts until
// the entity goes, so the save asks first.
TEST(SceneIO, ALineOfAComponentThatTheLoadCouldNotAddCountsAsLost)
{
    EnsureSwitchLineProbesJoined();
    const auto scenePath = MakeTempPath("component_not_added.scene");
    ASSERT_TRUE(WriteFile(scenePath, "[scene name=\"NotAdded\" version=1]\n\n[entity id=\"lamp\"]\n"
                                     "SwitchLineProbeTail.value = 7\n"));
    ECS::World world;
    const Scene::SceneInstantiateResult loaded = Scene::ReadSceneInto(world, scenePath, Scene::SceneReadOptions{});
    ASSERT_TRUE(loaded);
    const ECS::EntityHandle lamp = FindByTag(world, "lamp");
    ASSERT_FALSE(world.HasComponent<SwitchLineProbeTail>(lamp)) << "precondition: the load adds no component";
    EXPECT_EQ(loaded.Degradation.DroppedCount(), 1u);
    EXPECT_EQ(Scene::OutstandingSkipCount(world, loaded.Degradation), 1u);

    world.DestroyEntityImmediate(lamp);
    EXPECT_EQ(Scene::OutstandingSkipCount(world, loaded.Degradation), 0u);
}

// The accepted residual, pinned so it is a decision rather than a surprise. A raw write that sets
// the field to exactly the bytes it fell back to is invisible to a field-scoped comparison, so the
// authored text still wins the save. Closing this would mean a broader signal, and every broader
// signal is tripped by edits that never touched this field (adding a component to the entity,
// editing a sibling field) — which retires live overrides and loses real data.
//
// Benign as it stands: substituting over a value identical to the fallback leaves the world exactly
// where treating that write as a no-op would. A user who genuinely means to keep the fallback says
// so through the inspector's discard action, which the next test covers.
TEST(SceneIO, WritingTheFallbackValueItselfIsNotVisibleToTheByteComparison)
{
    const auto scenePath = MakeTempPath("degraded_accept_fallback.scene");
    ASSERT_TRUE(WriteFile(scenePath, kSceneWithUnknownEnumValue));

    ECS::World world;
    Scene::SceneReadOptions opts{};
    const Scene::SceneInstantiateResult readResult = Scene::ReadSceneInto(world, scenePath, opts);
    ASSERT_TRUE(readResult);
    const Scene::SceneDegradation& degradation = readResult.Degradation;
    ASSERT_EQ(degradation.skips.size(), 1u);
    ASSERT_TRUE(degradation.skips[0].preserved);

    const ECS::EntityHandle fence = FindByTag(world, "fence");
    ASSERT_TRUE(fence.IsValid());
    const auto* loaded = world.GetComponent<Components::SplineFence>(fence);
    ASSERT_NE(loaded, nullptr);
    ASSERT_EQ(loaded->SpanGrade, Components::SplineSpanGrade::Racked)
        << "the rejected enumerator must have fallen back to the default this test then rewrites";

    auto* spline = world.GetComponentForWrite<Components::SplineFence>(fence);
    ASSERT_NE(spline, nullptr);
    spline->SpanGrade = Components::SplineSpanGrade::Racked; // same bytes back

    const auto savedPath = MakeTempPath("degraded_accept_fallback_saved.scene");
    ASSERT_TRUE(Scene::WriteSceneFile(world, savedPath));

    std::string saved;
    ASSERT_TRUE(ReadFile(savedPath, saved));
    EXPECT_NE(saved.find("SplineFence.SpanGrade = Cantilevered"), std::string::npos)
        << "documented residual: a write of the fallback value cannot be distinguished from no "
           "write at all, and the authored text still round-trips:\n"
        << saved;
}

// Discarding is how a user says "the fallback is what I want" in a way the save can act on.
TEST(SceneIO, DiscardingThePreservedFieldLetsTheLiveValueReachTheFile)
{
    const auto scenePath = MakeTempPath("degraded_discard.scene");
    ASSERT_TRUE(WriteFile(scenePath, kSceneWithUnknownEnumValue));

    ECS::World world;
    Scene::SceneReadOptions opts{};
    const Scene::SceneInstantiateResult loadResult = Scene::ReadSceneInto(world, scenePath, opts);
    ASSERT_TRUE(loadResult);
    const Scene::SceneDegradation& degradation = loadResult.Degradation;
    ASSERT_EQ(degradation.skips.size(), 1u);
    ASSERT_TRUE(degradation.skips[0].preserved);

    const ECS::EntityHandle fence = FindByTag(world, "fence");
    ASSERT_TRUE(fence.IsValid());

    const ECS::ComponentTypeId splineType =
        ECS::ComponentFieldRegistry::FindByName("splinefence");
    ASSERT_NE(splineType, 0u);
    EXPECT_TRUE(world.GetUnresolvedComponents().DiscardField(fence, splineType, "SpanGrade"))
        << "the entry the census reported must be the one the discard finds";

    const auto savedPath = MakeTempPath("degraded_discard_saved.scene");
    ASSERT_TRUE(Scene::WriteSceneFile(world, savedPath));

    std::string saved;
    ASSERT_TRUE(ReadFile(savedPath, saved));
    EXPECT_EQ(saved.find("Cantilevered"), std::string::npos)
        << "a discarded override must not come back:\n"
        << saved;
    EXPECT_NE(saved.find("SplineFence.SpanGrade = Racked"), std::string::npos)
        << "and the live value is what lands in the file:\n"
        << saved;

    // The census is the LOAD's record and cannot see a discard, so the flag it captured still
    // reads true. Every surface that reports on what a SAVE will do has to ask the store instead,
    // or it goes on offering to write back text that is no longer there.
    EXPECT_TRUE(degradation.skips[0].preserved)
        << "the load-time record is a record; it is not expected to mutate";
    EXPECT_FALSE(Scene::SkipIsOutstanding(world, degradation.skips[0]))
        << "but the live question — will a save still write this authored text — is now no";
    EXPECT_EQ(Scene::OutstandingSkipCount(world, degradation), 0u);
}

// Destroying the entity takes the component instances the overrides describe with it, and the
// handle goes back into circulation — so the overrides must go too, or the next entity to be
// handed that index inherits a dead scene's authored text.
TEST(SceneIO, DestroyingTheEntityErasesItsPreservedFields)
{
    const auto scenePath = MakeTempPath("degraded_destroy.scene");
    ASSERT_TRUE(WriteFile(scenePath, kSceneWithUnknownEnumValue));

    ECS::World world;
    Scene::SceneReadOptions opts{};
    const Scene::SceneInstantiateResult readResult = Scene::ReadSceneInto(world, scenePath, opts);
    ASSERT_TRUE(readResult);
    const Scene::SceneDegradation& degradation = readResult.Degradation;
    ASSERT_EQ(degradation.skips.size(), 1u);
    ASSERT_TRUE(degradation.skips[0].preserved);

    const ECS::EntityHandle fence = FindByTag(world, "fence");
    ASSERT_TRUE(fence.IsValid());
    ASSERT_NE(world.GetUnresolvedComponents().FieldsFor(fence), nullptr);

    world.DestroyEntityImmediate(fence);

    EXPECT_EQ(world.GetUnresolvedComponents().FieldsFor(fence), nullptr)
        << "the handle is back in freeIndices; its overrides must not outlive it";
    EXPECT_FALSE(Scene::SkipIsOutstanding(world, degradation.skips[0]))
        << "and nothing a save writes can carry that text any more";
}

// The editor's delete is undo/redo PARKING, not a release: the same EntityHandle comes back on
// undo. Erasing the overrides here would lose the authored text across a delete-then-undo — the
// exact loss the side table exists to prevent — so this destroy is exempt.
TEST(SceneIO, DeleteThenUndoKeepsTheAuthoredText)
{
    const auto scenePath = MakeTempPath("degraded_delete_undo.scene");
    ASSERT_TRUE(WriteFile(scenePath, kSceneWithUnknownEnumValue));

    ECS::World world;
    Scene::SceneReadOptions opts{};
    const Scene::SceneInstantiateResult loadResult = Scene::ReadSceneInto(world, scenePath, opts);
    ASSERT_TRUE(loadResult);
    const Scene::SceneDegradation& degradation = loadResult.Degradation;
    ASSERT_EQ(degradation.skips.size(), 1u);
    ASSERT_TRUE(degradation.skips[0].preserved);

    const ECS::EntityHandle fence = FindByTag(world, "fence");
    ASSERT_TRUE(fence.IsValid());

    // What DeleteEntitiesCommand does: snapshot the component bytes, destroy preserving the
    // handle, then revive and replay the bytes.
    ECS::Archetype* archetype = world.GetEntityArchetype(fence);
    ASSERT_NE(archetype, nullptr);
    std::vector<std::pair<ECS::ComponentTypeId, std::vector<std::uint8_t>>> snapshot;
    for (const auto typeId : archetype->GetSignature().GetComponents())
    {
        std::vector<std::uint8_t> bytes;
        if (world.CaptureComponentBytes(fence, typeId, bytes))
            snapshot.emplace_back(typeId, std::move(bytes));
    }
    ASSERT_FALSE(snapshot.empty());

    world.DestroyEntityImmediatePreserveHandle(fence);

    ASSERT_NE(world.GetUnresolvedComponents().FieldsFor(fence), nullptr)
        << "parking the handle for undo must not drop the authored text";

    ASSERT_TRUE(world.ReviveEntityImmediatePreserveHandle(fence));
    for (const auto& [typeId, bytes] : snapshot)
        ASSERT_TRUE(world.ApplyComponentBytesImmediate(fence, typeId, bytes));

    const auto savedPath = MakeTempPath("degraded_delete_undo_saved.scene");
    ASSERT_TRUE(Scene::WriteSceneFile(world, savedPath));

    std::string saved;
    ASSERT_TRUE(ReadFile(savedPath, saved));
    EXPECT_NE(saved.find("SplineFence.SpanGrade = Cantilevered"), std::string::npos)
        << "the authored text has to survive the whole delete-then-undo round trip:\n"
        << saved;
    EXPECT_TRUE(Scene::SkipIsOutstanding(world, degradation.skips[0]))
        << "and the census must still say a save writes it back";
}

// Removing the component destroys the instance the override describes; a later re-add is a NEW
// component holding defaults, and the previous load's text must not reappear on it.
TEST(SceneIO, RemovingTheComponentRetiresItsPreservedFields)
{
    const auto scenePath = MakeTempPath("degraded_component_remove.scene");
    ASSERT_TRUE(WriteFile(scenePath, kSceneWithUnknownEnumValue));

    ECS::World world;
    Scene::SceneReadOptions opts{};
    const Scene::SceneInstantiateResult readResult = Scene::ReadSceneInto(world, scenePath, opts);
    ASSERT_TRUE(readResult);
    const Scene::SceneDegradation& degradation = readResult.Degradation;
    ASSERT_EQ(degradation.skips.size(), 1u);

    const ECS::EntityHandle fence = FindByTag(world, "fence");
    ASSERT_TRUE(fence.IsValid());
    ASSERT_TRUE(Scene::SkipIsOutstanding(world, degradation.skips[0]));

    world.RemoveComponentImmediate<Components::SplineFence>(fence);

    EXPECT_FALSE(Scene::SkipIsOutstanding(world, degradation.skips[0]))
        << "the component the override described is gone; a save cannot write it back";
}

// A preserved row matches the store by its authored names in any letter case, as a discard does.
// A name of another length is another field.
TEST(SceneIO, APreservedSkipMatchesTheStoreInAnyLetterCase)
{
    const auto scenePath = MakeTempPath("degraded_letter_case.scene");
    ASSERT_TRUE(WriteFile(scenePath, kSceneWithUnknownEnumValue));

    ECS::World world;
    const Scene::SceneInstantiateResult readResult = Scene::ReadSceneInto(world, scenePath, Scene::SceneReadOptions{});
    ASSERT_TRUE(readResult);
    ASSERT_EQ(readResult.Degradation.skips.size(), 1u);
    const Scene::SceneDegradation::Skip& skip = readResult.Degradation.skips[0];
    ASSERT_EQ(skip.component, "SplineFence");
    ASSERT_EQ(skip.field, "SpanGrade");
    ASSERT_TRUE(Scene::SkipIsOutstanding(world, skip));

    Scene::SceneDegradation::Skip otherCase = skip;
    otherCase.component = "SPLINEfence";
    otherCase.field = "spanGRADE";
    EXPECT_TRUE(Scene::SkipIsOutstanding(world, otherCase));

    Scene::SceneDegradation::Skip longerField = skip;
    longerField.field = "SpanGrades";
    EXPECT_FALSE(Scene::SkipIsOutstanding(world, longerField));
}

// The filter's safety property. Only PRESERVED rows can retire — a row whose text was never kept
// describes text still sitting in the file that this build cannot read, and a save still drops it.
// Deriving that one from the store would delete every real data-loss warning the census carries.
TEST(SceneIO, ASkipThatWasNeverPreservedIsAlwaysOutstanding)
{
    ECS::World world; // deliberately empty: nothing in the store can vouch for this row

    Scene::SceneDegradation::Skip dropped{};
    dropped.entityId = "lamp";
    dropped.component = "Light";
    dropped.field = "type";
    dropped.preserved = false;

    EXPECT_TRUE(Scene::SkipIsOutstanding(world, dropped));

    Scene::SceneDegradation census;
    census.skips.push_back(dropped);
    EXPECT_EQ(Scene::OutstandingSkipCount(world, census), 1u);
    EXPECT_EQ(census.DroppedCount(), 1u);
}

// v2's killer #1, as a standing test. The editor adds components to scene entities after every load
// (WorldTransform, among others). That relocates the row without touching the preserved component's
// bytes, so the override must survive it. A column-version signal died here on every single load.
TEST(SceneIO, AddingAnotherComponentToTheEntityPreservesTheAuthoredText)
{
    const auto scenePath = MakeTempPath("degraded_component_add.scene");
    ASSERT_TRUE(WriteFile(scenePath, kSceneWithUnknownEnumValue));

    ECS::World world;
    Scene::SceneReadOptions opts{};
    const Scene::SceneInstantiateResult loadResult = Scene::ReadSceneInto(world, scenePath, opts);
    ASSERT_TRUE(loadResult);
    const Scene::SceneDegradation& degradation = loadResult.Degradation;
    ASSERT_EQ(degradation.skips.size(), 1u);
    ASSERT_TRUE(degradation.skips[0].preserved);

    const ECS::EntityHandle fence = FindByTag(world, "fence");
    ASSERT_TRUE(fence.IsValid());

    // Exactly what the editor does post-load: a component the scene never mentioned.
    world.AddComponentImmediate(fence, Components::WorldTransform{});
    world.ProcessCommands();

    const auto savedPath = MakeTempPath("degraded_component_add_saved.scene");
    ASSERT_TRUE(Scene::WriteSceneFile(world, savedPath));

    std::string saved;
    ASSERT_TRUE(ReadFile(savedPath, saved));
    EXPECT_NE(saved.find("SplineFence.SpanGrade = Cantilevered"), std::string::npos)
        << "an archetype move is not an edit of this field:\n"
        << saved;
}

// B2, as a standing test. Editing ANY other field of the SAME component must not retire this
// field's override. A per-component signal cannot tell these apart at all — field identity is not
// in it — so this is the case that decides between a component-scoped and a field-scoped test.
TEST(SceneIO, EditingASiblingFieldOfTheSameComponentPreservesTheAuthoredText)
{
    const auto scenePath = MakeTempPath("degraded_sibling_edit.scene");
    ASSERT_TRUE(WriteFile(scenePath, kSceneWithUnknownEnumValue));

    ECS::World world;
    Scene::SceneReadOptions opts{};
    const Scene::SceneInstantiateResult readResult = Scene::ReadSceneInto(world, scenePath, opts);
    ASSERT_TRUE(readResult);
    const Scene::SceneDegradation& degradation = readResult.Degradation;
    ASSERT_EQ(degradation.skips.size(), 1u);
    ASSERT_TRUE(degradation.skips[0].preserved);

    const ECS::EntityHandle fence = FindByTag(world, "fence");
    ASSERT_TRUE(fence.IsValid());

    auto* spline = world.GetComponentForWrite<Components::SplineFence>(fence);
    ASSERT_NE(spline, nullptr);
    spline->Seed = 777; // a different field of the same component

    const auto savedPath = MakeTempPath("degraded_sibling_edit_saved.scene");
    ASSERT_TRUE(Scene::WriteSceneFile(world, savedPath));

    std::string saved;
    ASSERT_TRUE(ReadFile(savedPath, saved));
    EXPECT_NE(saved.find("SplineFence.SpanGrade = Cantilevered"), std::string::npos)
        << "editing Seed says nothing about SpanGrade:\n"
        << saved;
    EXPECT_NE(saved.find("SplineFence.Seed = 777"), std::string::npos)
        << "and the sibling edit itself must reach the file:\n"
        << saved;
}

// A preserved field describes one component instance. Remove the component and the instance — and
// its override — is gone; a later re-add is a NEW component holding defaults, and the previous
// load's authored text must not reappear on it.
TEST(SceneIO, RemovingAndReAddingTheComponentDropsThePreservedText)
{
    const auto scenePath = MakeTempPath("degraded_remove_readd.scene");
    ASSERT_TRUE(WriteFile(scenePath, kSceneWithUnknownEnumValue));

    ECS::World world;
    Scene::SceneReadOptions opts{};
    const Scene::SceneInstantiateResult loadResult = Scene::ReadSceneInto(world, scenePath, opts);
    ASSERT_TRUE(loadResult);
    const Scene::SceneDegradation& degradation = loadResult.Degradation;

    // An override must exist for the remove to have something to take with it.
    ASSERT_EQ(degradation.skips.size(), 1u);
    ASSERT_TRUE(degradation.skips[0].preserved);

    const ECS::EntityHandle fence = FindByTag(world, "fence");
    ASSERT_TRUE(fence.IsValid());
    ASSERT_NE(world.GetComponent<Components::SplineFence>(fence), nullptr);

    world.RemoveComponentImmediate<Components::SplineFence>(fence);
    ASSERT_EQ(world.GetComponent<Components::SplineFence>(fence), nullptr);
    world.AddComponentImmediate(fence, Components::SplineFence{});

    const auto savedPath = MakeTempPath("degraded_remove_readd_saved.scene");
    ASSERT_TRUE(Scene::WriteSceneFile(world, savedPath));

    std::string saved;
    ASSERT_TRUE(ReadFile(savedPath, saved));
    EXPECT_EQ(saved.find("Cantilevered"), std::string::npos)
        << "the override belonged to a component instance that no longer exists:\n"
        << saved;
    EXPECT_NE(saved.find("SplineFence.SpanGrade = Racked"), std::string::npos)
        << "the re-added component's own default is what must be written:\n"
        << saved;
}

// World::Clear drops field overrides along with preserved components. Entity indices are recycled, so
// an override that outlived its scene would reattach to an unrelated entity in the next one.
TEST(SceneIO, ReopeningAnotherSceneDropsTheFirstScenesFieldOverrides)
{
    const auto degradedPath = MakeTempPath("degraded_first.scene");
    ASSERT_TRUE(WriteFile(degradedPath, kSceneWithUnknownEnumValue));
    const auto cleanPath = MakeTempPath("degraded_second.scene");
    ASSERT_TRUE(WriteFile(cleanPath,
                          "[scene name=\"Second\" version=1]\n"
                          "\n"
                          "[entity id=\"fence\"]\n"
                          "SplineFence.Seed = 7\n"));

    ECS::World world;
    ASSERT_TRUE(Scene::ReadSceneInto(world, degradedPath, Scene::SceneReadOptions{}));

    Scene::SceneReadOptions opts{};
    const Scene::SceneInstantiateResult loadResult = Scene::ReadSceneInto(world, cleanPath, opts);
    ASSERT_TRUE(loadResult);
    const Scene::SceneDegradation& second = loadResult.Degradation;
    EXPECT_FALSE(second.IsDegraded()) << "the second scene is clean";

    const auto savedPath = MakeTempPath("degraded_second_saved.scene");
    ASSERT_TRUE(Scene::WriteSceneFile(world, savedPath));
    std::string saved;
    ASSERT_TRUE(ReadFile(savedPath, saved));
    EXPECT_EQ(saved.find("Cantilevered"), std::string::npos)
        << "the previous scene's override must not survive into this one:\n"
        << saved;
    EXPECT_NE(saved.find("SplineFence.Seed = 7"), std::string::npos)
        << "the second scene's own data must be what got saved:\n"
        << saved;

    // Positive control. The assertion above also passes when preservation is dead everywhere, so
    // prove the mechanism is alive in this binary: reopening a degraded scene still round-trips.
    Scene::SceneReadOptions reopen{};
    const Scene::SceneInstantiateResult sceneRead = Scene::ReadSceneInto(world, degradedPath, reopen);
    ASSERT_TRUE(sceneRead);
    const Scene::SceneDegradation& third = sceneRead.Degradation;
    ASSERT_EQ(third.skips.size(), 1u);

    const auto reopenedPath = MakeTempPath("degraded_third_saved.scene");
    ASSERT_TRUE(Scene::WriteSceneFile(world, reopenedPath));
    std::string reopened;
    ASSERT_TRUE(ReadFile(reopenedPath, reopened));
    EXPECT_NE(reopened.find("SplineFence.SpanGrade = Cantilevered"), std::string::npos)
        << "preservation itself must still work — otherwise the absence asserted above proves "
           "nothing:\n"
        << reopened;
}

// A pre-cutover scene whose PostProcessVolume authored exposure compensation / adaptation clamps
// revives that intent as an ExposureAdjustmentEffect; keys left at the legacy defaults stay
// dropped so untouched volumes gain no component field. Built by saving a real scene and
// injecting the legacy keys the old serializer wrote, so it exercises the on-disk format.
TEST(SceneIO, LoadLegacyVolumeExposure_RevivesAsExposureAdjustment)
{
    const auto scenePath = MakeTempPath("volume_legacy_exposure.scene");

    ECS::World w1;
    const ECS::EntityHandle e = w1.CreateEntity();
    ASSERT_TRUE(e.IsValid());
    w1.AddComponentImmediate(e, Components::MakeSceneEntityTag("ppv"));
    w1.AddComponentImmediate(e, Components::PostProcessVolume{});
    ASSERT_TRUE(Scene::WriteSceneFile(w1, scenePath, Scene::SceneWriteOptions{}));

    // Inject the legacy exposure keys right after the volume's first property line. Compensation
    // and max EV are authored; min EV sits at the legacy default (4) and must stay dropped.
    {
        std::ifstream in(scenePath, std::ios::binary);
        std::string body((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        in.close();
        std::istringstream iss(body);
        std::ostringstream oss;
        bool injected = false;
        for (std::string line; std::getline(iss, line);)
        {
            oss << line << "\n";
            if (!injected && line.find("PostProcessVolume.") != std::string::npos)
            {
                oss << "PostProcessVolume.exposureCompensation = -2\n";
                oss << "PostProcessVolume.autoExposureMinEv = 4\n";
                oss << "PostProcessVolume.autoExposureMaxEv = 12\n";
                injected = true;
            }
        }
        ASSERT_TRUE(injected);
        std::ofstream out(scenePath, std::ios::binary | std::ios::trunc);
        out << oss.str();
    }

    ECS::World w2;
    ASSERT_TRUE(Scene::ReadSceneInto(w2, scenePath, Scene::SceneReadOptions{}));
    auto e2 = FindByTag(w2, "ppv");
    ASSERT_TRUE(e2.IsValid());
    ASSERT_NE(w2.GetComponent<Components::PostProcessVolume>(e2), nullptr);
    auto* a2 = w2.GetComponent<Components::ExposureAdjustmentEffect>(e2);
    ASSERT_NE(a2, nullptr);
    EXPECT_FLOAT_EQ(a2->Compensation, -2.0f);
    EXPECT_FALSE(a2->ClampMin); // legacy default min stays dropped
    EXPECT_TRUE(a2->ClampMax);
    EXPECT_FLOAT_EQ(a2->MaxEv, 12.0f);
}

// ---------------------------------------------------------------------------
// The plain-schema collapse gate. A hand-written post-process effect schema may be
// deleted only when the synthesized ReflectionSceneSchema provably (a)
// serializes the SAME property set — key names equal under the format's
// case-insensitive matching, value text byte-identical — and (b) loads the
// hand-written line form to an identical component (no key loss, no clamp or
// enum-semantics drift). CrtEffect and ExposureAdjustmentEffect pass; the
// other effect schemas keep hand-written overrides because the generic
// fallback does not reproduce their semantics: split-vector keys
// (colorR/G/B — the plain reflection pass writes a float[3] as one list),
// load-time clamps (Deband/AO/ChromaticAberration/DoF/CAS/FastBlur/
// HeatDistortion/ShadowSettings), enum future-value fallbacks
// (ShadowSettings mode, FilmSimulation grainMode/gateMask), and legacy key
// renames (ChromaticAberration longitudinal/coma).

// Split "Component.key = value" lines into (lowercased key, exact value)
// pairs. Lowercasing mirrors the .scene parser, which lowercases property
// names before schema dispatch (SceneIO.cpp SplitComponentProperty).
static std::vector<std::pair<std::string, std::string>> ParseSchemaLines(
    std::string_view componentName, const std::vector<std::string>& lines)
{
    std::vector<std::pair<std::string, std::string>> out;
    const std::string prefix = std::string(componentName) + ".";
    for (const std::string& line : lines)
    {
        EXPECT_EQ(line.rfind(prefix, 0), 0u) << line;
        const auto eq = line.find(" = ");
        EXPECT_NE(eq, std::string::npos) << line;
        if (line.rfind(prefix, 0) != 0 || eq == std::string::npos)
            continue;
        out.emplace_back(ToLowerAscii(line.substr(prefix.size(), eq - prefix.size())), line.substr(eq + 3));
    }
    return out;
}

template <typename TComponent, typename ExpectEqualFn>
static void ExpectReflectionSchemaParity(const char* componentName, const TComponent& authored,
                                         ExpectEqualFn&& expectEqual)
{
    const ECS::ComponentTypeId typeId = ECS::ComponentFieldRegistry::FindByName(componentName);
    ASSERT_NE(typeId, 0u);

    ECS::World w1;
    const ECS::EntityHandle e1 = w1.CreateEntity();
    ASSERT_TRUE(e1.IsValid());
    w1.AddComponentImmediate(e1, authored);

    // Pre-collapse this is the hand-written schema (the deletion gate); after
    // the collapse Find synthesizes the reflection schema, and the test keeps
    // guarding against a re-registered hand schema drifting from it.
    const Scene::ISceneComponentSchema* registered = Scene::SceneSchemaRegistry::Find(componentName);
    ASSERT_NE(registered, nullptr);
    const Scene::ReflectionSceneSchema reflection(typeId, componentName);

    Scene::SceneWriteContext saveCtx = Scene::SceneWriteContext::WithoutWorld();
    std::vector<std::string> registeredLines;
    registered->Serialize(w1, e1, saveCtx, registeredLines);
    std::vector<std::string> reflectionLines;
    reflection.Serialize(w1, e1, saveCtx, reflectionLines);

    // (a) Identical property sets. Line order may differ (hand schemas author
    // their own order, reflection follows the field table); the format is
    // order-insensitive for distinct keys, so compare sorted.
    const auto registeredProps = ParseSchemaLines(componentName, registeredLines);
    auto sortedRegistered = registeredProps;
    auto sortedReflection = ParseSchemaLines(componentName, reflectionLines);
    std::sort(sortedRegistered.begin(), sortedRegistered.end());
    std::sort(sortedReflection.begin(), sortedReflection.end());
    EXPECT_EQ(sortedRegistered, sortedReflection);

    // (b) The registered schema's line form loads through the reflection
    // schema to an identical component: an existing scene keeps its state.
    ECS::World w2;
    const ECS::EntityHandle e2 = w2.CreateEntity();
    ASSERT_TRUE(e2.IsValid());
    std::vector<std::pair<std::string_view, std::string_view>> props;
    props.reserve(registeredProps.size());
    for (const auto& [key, value] : registeredProps)
        props.emplace_back(key, value);
    Scene::SceneReadContext loadCtx{};
    std::string err;
    ASSERT_TRUE(reflection.ApplyProperties(w2, e2, loadCtx, props, &err, nullptr)) << err;
    const auto* loaded = w2.GetComponent<TComponent>(e2);
    ASSERT_NE(loaded, nullptr);
    expectEqual(authored, *loaded);
}

TEST(SceneIO, PostProcessSchemaCollapse_CrtEffectReflectionParity)
{
    Components::CrtEffect crt{};
    crt.Enabled = false;
    crt.Intensity = 0.75f;
    crt.Curvature = 0.15f;
    crt.Scanlines = 0.3f;
    crt.Vignette = 0.4f;
    crt.Aberration = 0.005f;
    crt.Softness = 0.25f;
    crt.ExposureCompensation = false;
    crt.EmulatedResolutionDiv = 4.0f;
    ExpectReflectionSchemaParity("CrtEffect", crt,
                                 [](const Components::CrtEffect& a, const Components::CrtEffect& b)
                                 {
                                     EXPECT_EQ(a.Enabled, b.Enabled);
                                     EXPECT_FLOAT_EQ(a.Intensity, b.Intensity);
                                     EXPECT_FLOAT_EQ(a.Curvature, b.Curvature);
                                     EXPECT_FLOAT_EQ(a.Scanlines, b.Scanlines);
                                     EXPECT_FLOAT_EQ(a.Vignette, b.Vignette);
                                     EXPECT_FLOAT_EQ(a.Aberration, b.Aberration);
                                     EXPECT_FLOAT_EQ(a.Softness, b.Softness);
                                     EXPECT_EQ(a.ExposureCompensation, b.ExposureCompensation);
                                     EXPECT_FLOAT_EQ(a.EmulatedResolutionDiv, b.EmulatedResolutionDiv);
                                 });
}

// The CRT runs as its own prefab pass at a fixed place, so no stack order is authored or saved for it.
TEST(SceneIO, CrtEffectSavesNoStackOrder)
{
    ECS::World world;
    const ECS::EntityHandle e = world.CreateEntity();
    ASSERT_TRUE(e.IsValid());
    world.AddComponentImmediate(e, Components::CrtEffect{});
    const Scene::ISceneComponentSchema* schema = Scene::SceneSchemaRegistry::Find("CrtEffect");
    ASSERT_NE(schema, nullptr);
    Scene::SceneWriteContext saveCtx = Scene::SceneWriteContext::WithoutWorld();
    std::vector<std::string> lines;
    schema->Serialize(world, e, saveCtx, lines);
    ASSERT_FALSE(lines.empty());
    for (const std::string& line : lines)
        EXPECT_EQ(line.find("stackOrder"), std::string::npos) << line;
}

TEST(SceneIO, PostProcessSchemaCollapse_ExposureAdjustmentEffectReflectionParity)
{
    Components::ExposureAdjustmentEffect adjust{};
    adjust.Enabled = false;
    adjust.Compensation = -1.25f;
    adjust.ClampMin = true;
    adjust.MinEv = 6.5f;
    adjust.ClampMax = true;
    adjust.MaxEv = 13.0f;
    ExpectReflectionSchemaParity(
        "ExposureAdjustmentEffect", adjust,
        [](const Components::ExposureAdjustmentEffect& a, const Components::ExposureAdjustmentEffect& b)
        {
            EXPECT_EQ(a.Enabled, b.Enabled);
            EXPECT_FLOAT_EQ(a.Compensation, b.Compensation);
            EXPECT_EQ(a.ClampMin, b.ClampMin);
            EXPECT_FLOAT_EQ(a.MinEv, b.MinEv);
            EXPECT_EQ(a.ClampMax, b.ClampMax);
            EXPECT_FLOAT_EQ(a.MaxEv, b.MaxEv);
        });
}

// --- PP-ARCH Phase 1: EffectDescriptor-driven collapse of the schemas Phase 0
// could not touch. Each parity test below locks a hand schema's on-disk format
// (split keys, clamps, enum-as-int, renames) against the metadata-aware
// reflection path BEFORE the hand schema is deleted, and keeps guarding the
// synthesized schema afterwards.

TEST(SceneIO, PostProcessSchemaCollapse_AmbientOcclusionEffectReflectionParity)
{
    Components::AmbientOcclusionEffect ao{};
    ao.Enabled = false;
    ao.Intensity = 1.5f;
    ao.Radius = 2.25f;
    ao.Thickness = 0.75f;
    ExpectReflectionSchemaParity(
        "AmbientOcclusionEffect", ao,
        [](const Components::AmbientOcclusionEffect& a, const Components::AmbientOcclusionEffect& b)
        {
            EXPECT_EQ(a.Enabled, b.Enabled);
            EXPECT_FLOAT_EQ(a.Intensity, b.Intensity);
            EXPECT_FLOAT_EQ(a.Radius, b.Radius);
            EXPECT_FLOAT_EQ(a.Thickness, b.Thickness);
        });
}

TEST(SceneIO, PostProcessSchemaCollapse_DebandEffectReflectionParity)
{
    Components::DebandEffect deband{};
    deband.Enabled = false;
    deband.ThresholdLsb = 4.5f;
    ExpectReflectionSchemaParity("DebandEffect", deband,
                                 [](const Components::DebandEffect& a, const Components::DebandEffect& b)
                                 {
                                     EXPECT_EQ(a.Enabled, b.Enabled);
                                     EXPECT_FLOAT_EQ(a.ThresholdLsb, b.ThresholdLsb);
                                 });
}

TEST(SceneIO, PostProcessSchemaCollapse_ContrastAdaptiveSharpenEffectReflectionParity)
{
    Components::ContrastAdaptiveSharpenEffect cas{};
    cas.Enabled = false;
    cas.Strength = 0.65f;
    cas.StackOrder = 3;
    ExpectReflectionSchemaParity(
        "ContrastAdaptiveSharpenEffect", cas,
        [](const Components::ContrastAdaptiveSharpenEffect& a, const Components::ContrastAdaptiveSharpenEffect& b)
        {
            EXPECT_EQ(a.Enabled, b.Enabled);
            EXPECT_FLOAT_EQ(a.Strength, b.Strength);
            EXPECT_EQ(a.StackOrder, b.StackOrder);
        });
}

TEST(SceneIO, PostProcessSchemaCollapse_FastBlurEffectReflectionParity)
{
    Components::FastBlurEffect blur{};
    blur.Enabled = false;
    blur.Intensity = 0.35f;
    blur.FocusDistance = 18.5f;
    blur.FocusRange = 4.25f;
    blur.MaxRadius = 12.5f;
    blur.NearBlur = false;
    ExpectReflectionSchemaParity("FastBlurEffect", blur,
                                 [](const Components::FastBlurEffect& a, const Components::FastBlurEffect& b)
                                 {
                                     EXPECT_EQ(a.Enabled, b.Enabled);
                                     EXPECT_FLOAT_EQ(a.Intensity, b.Intensity);
                                     EXPECT_FLOAT_EQ(a.FocusDistance, b.FocusDistance);
                                     EXPECT_FLOAT_EQ(a.FocusRange, b.FocusRange);
                                     EXPECT_FLOAT_EQ(a.MaxRadius, b.MaxRadius);
                                     EXPECT_EQ(a.NearBlur, b.NearBlur);
                                 });
}

TEST(SceneIO, PostProcessSchemaCollapse_HeatDistortionEffectReflectionParity)
{
    Components::HeatDistortionEffect heat{};
    heat.Enabled = false;
    heat.Strength = 5.5f;
    heat.Speed = -0.75f; // unclamped field: negative must survive
    heat.Scale = 8.25f;
    heat.MaskStrength = 1.5f;
    heat.DistanceStart = 0.125f;
    heat.DistanceEnd = 0.5f;
    heat.DirectionalFalloff = 2.5f;
    heat.UseAbsoluteY = false;
    heat.Softness = 1.75f;
    ExpectReflectionSchemaParity(
        "HeatDistortionEffect", heat,
        [](const Components::HeatDistortionEffect& a, const Components::HeatDistortionEffect& b)
        {
            EXPECT_EQ(a.Enabled, b.Enabled);
            EXPECT_FLOAT_EQ(a.Strength, b.Strength);
            EXPECT_FLOAT_EQ(a.Speed, b.Speed);
            EXPECT_FLOAT_EQ(a.Scale, b.Scale);
            EXPECT_FLOAT_EQ(a.MaskStrength, b.MaskStrength);
            EXPECT_FLOAT_EQ(a.DistanceStart, b.DistanceStart);
            EXPECT_FLOAT_EQ(a.DistanceEnd, b.DistanceEnd);
            EXPECT_FLOAT_EQ(a.DirectionalFalloff, b.DirectionalFalloff);
            EXPECT_EQ(a.UseAbsoluteY, b.UseAbsoluteY);
            EXPECT_FLOAT_EQ(a.Softness, b.Softness);
        });
}

// The reflection schema saves every authored field, Color as one four-float line, and loads each
// field back into place.
TEST(SceneIO, PostProcessSchemaCollapse_VignetteEffectReflectionParity)
{
    Components::VignetteEffect vig{};
    vig.Enabled = false;
    vig.StackOrder = 4;
    vig.Intensity = 0.45f;
    vig.Smoothness = 0.75f;
    vig.Rounded = true;
    vig.Color.r = 0.125f;
    vig.Color.g = 0.25f;
    vig.Color.b = 0.5f;
    ExpectReflectionSchemaParity("VignetteEffect", vig,
                                 [](const Components::VignetteEffect& a, const Components::VignetteEffect& b)
                                 {
                                     EXPECT_EQ(a.Enabled, b.Enabled);
                                     EXPECT_EQ(a.StackOrder, b.StackOrder);
                                     EXPECT_FLOAT_EQ(a.Intensity, b.Intensity);
                                     EXPECT_FLOAT_EQ(a.Smoothness, b.Smoothness);
                                     EXPECT_EQ(a.Rounded, b.Rounded);
                                     EXPECT_FLOAT_EQ(a.Color.r, b.Color.r);
                                     EXPECT_FLOAT_EQ(a.Color.g, b.Color.g);
                                     EXPECT_FLOAT_EQ(a.Color.b, b.Color.b);
                                 });
}

// Enum-as-int contract: the hand schema serialized blendMode as its underlying
// integer; the descriptor's EnumAsInt keeps that on-disk form (the generic enum
// codec would write the enumerator name and shift the format).
TEST(SceneIO, PostProcessSchemaCollapse_ColorFilterEffectReflectionParity)
{
    Components::ColorFilterEffect filter{};
    filter.Enabled = false;
    filter.BlendMode = Components::ColorFilterBlendMode::Screen;
    filter.Color[0] = 0.25f;
    filter.Color[1] = 0.5f;
    filter.Color[2] = 0.75f;
    filter.Intensity = 0.8f;
    ExpectReflectionSchemaParity(
        "ColorFilterEffect", filter,
        [](const Components::ColorFilterEffect& a, const Components::ColorFilterEffect& b)
        {
            EXPECT_EQ(a.Enabled, b.Enabled);
            EXPECT_EQ(a.BlendMode, b.BlendMode);
            EXPECT_FLOAT_EQ(a.Color[0], b.Color[0]);
            EXPECT_FLOAT_EQ(a.Color[1], b.Color[1]);
            EXPECT_FLOAT_EQ(a.Color[2], b.Color[2]);
            EXPECT_FLOAT_EQ(a.Intensity, b.Intensity);
        });
}

TEST(SceneIO, PostProcessSchemaCollapse_ColorGradeEffectReflectionParity)
{
    Components::ColorGradeEffect grade{};
    grade.Enabled = false;
    grade.ShadowsColor[0] = 0.05f;
    grade.ShadowsColor[2] = -0.04f;
    grade.ShadowsLightness = -0.1f;
    grade.MidtonesColor[1] = 0.02f;
    grade.MidtonesLightness = 0.05f;
    grade.HighlightsColor[0] = -0.03f;
    grade.HighlightsColor[1] = 0.01f;
    grade.HighlightsLightness = 0.2f;
    grade.Contrast = 1.15f;
    grade.Saturation = 0.9f;
    grade.HueShift = -35.0f;
    grade.Temperature = 22.0f;
    grade.Tint = -14.0f;
    grade.GradeInLog = false;
    grade.ShadowsStart = 0.05f;
    grade.ShadowsEnd = 0.35f;
    grade.HighlightsStart = 0.55f;
    grade.HighlightsEnd = 0.85f;
    ExpectReflectionSchemaParity(
        "ColorGradeEffect", grade,
        [](const Components::ColorGradeEffect& a, const Components::ColorGradeEffect& b)
        {
            EXPECT_EQ(a.Enabled, b.Enabled);
            for (int i = 0; i < 3; ++i)
            {
                EXPECT_FLOAT_EQ(a.ShadowsColor[i], b.ShadowsColor[i]);
                EXPECT_FLOAT_EQ(a.MidtonesColor[i], b.MidtonesColor[i]);
                EXPECT_FLOAT_EQ(a.HighlightsColor[i], b.HighlightsColor[i]);
            }
            EXPECT_FLOAT_EQ(a.ShadowsLightness, b.ShadowsLightness);
            EXPECT_FLOAT_EQ(a.MidtonesLightness, b.MidtonesLightness);
            EXPECT_FLOAT_EQ(a.HighlightsLightness, b.HighlightsLightness);
            EXPECT_FLOAT_EQ(a.Contrast, b.Contrast);
            EXPECT_FLOAT_EQ(a.Saturation, b.Saturation);
            EXPECT_FLOAT_EQ(a.HueShift, b.HueShift);
            EXPECT_FLOAT_EQ(a.Temperature, b.Temperature);
            EXPECT_FLOAT_EQ(a.Tint, b.Tint);
            EXPECT_EQ(a.GradeInLog, b.GradeInLog);
            EXPECT_FLOAT_EQ(a.ShadowsStart, b.ShadowsStart);
            EXPECT_FLOAT_EQ(a.ShadowsEnd, b.ShadowsEnd);
            EXPECT_FLOAT_EQ(a.HighlightsStart, b.HighlightsStart);
            EXPECT_FLOAT_EQ(a.HighlightsEnd, b.HighlightsEnd);
        });
}

// Legacy key renames: the on-disk keys are "longitudinal"/"coma" while the
// reflected fields are LongitudinalIntensity/ComaIntensity — the descriptor's
// SerializedKey carries the mapping both ways.
TEST(SceneIO, PostProcessSchemaCollapse_ChromaticAberrationEffectReflectionParity)
{
    Components::ChromaticAberrationEffect ca{};
    ca.Enabled = false;
    ca.Intensity = 2.5f;
    ca.StartOffset = 0.5f;
    ca.Saturation = 1.5f;
    ca.LongitudinalIntensity = 3.25f;
    ca.ComaIntensity = 16.5f;
    ExpectReflectionSchemaParity(
        "ChromaticAberrationEffect", ca,
        [](const Components::ChromaticAberrationEffect& a, const Components::ChromaticAberrationEffect& b)
        {
            EXPECT_EQ(a.Enabled, b.Enabled);
            EXPECT_FLOAT_EQ(a.Intensity, b.Intensity);
            EXPECT_FLOAT_EQ(a.StartOffset, b.StartOffset);
            EXPECT_FLOAT_EQ(a.Saturation, b.Saturation);
            EXPECT_FLOAT_EQ(a.LongitudinalIntensity, b.LongitudinalIntensity);
            EXPECT_FLOAT_EQ(a.ComaIntensity, b.ComaIntensity);
        });
}

// DepthOfField serializes only enabled/maxRadius/samplingQuality — the legacy
// DebugMode/DebugAlpha fields are load-only (SkipSerialize) so the property
// set matches the hand schema, while older scenes carrying them still load.
TEST(SceneIO, PostProcessSchemaCollapse_DepthOfFieldEffectReflectionParity)
{
    Components::DepthOfFieldEffect dof{};
    dof.Enabled = false;
    dof.MaxRadius = 24.5f;
    dof.SamplingQuality = Components::DofSamplingQuality::Quality;
    ExpectReflectionSchemaParity(
        "DepthOfFieldEffect", dof,
        [](const Components::DepthOfFieldEffect& a, const Components::DepthOfFieldEffect& b)
        {
            EXPECT_EQ(a.Enabled, b.Enabled);
            EXPECT_FLOAT_EQ(a.MaxRadius, b.MaxRadius);
            EXPECT_EQ(a.SamplingQuality, b.SamplingQuality);
        });
}

// SSSR never had a hand-written schema to compare against, so parity is pinned
// against LITERAL on-disk text instead: the key spelling the reflection path
// derives (lowerCamel), the enum's integer form, and the load clamps that the
// deleted-by-design hand schema would otherwise have enforced.
TEST(SceneIO, ScreenSpaceReflectionsEffectSerializesLiteralKeysAndClampsOnLoad)
{
    using SSSR = Components::ScreenSpaceReflectionsEffect;
    const auto scenePath = MakeTempPath("sssr_keys.scene");

    ECS::World w1;
    const ECS::EntityHandle e = w1.CreateEntity();
    ASSERT_TRUE(e.IsValid());
    w1.AddComponentImmediate(e, Components::MakeSceneEntityTag("ssr"));
    w1.AddComponentImmediate(e, Components::PostProcessVolume{});
    SSSR authored{};
    authored.Enabled = true;
    authored.Intensity = 0.85f;
    authored.MaxDistance = 250.0f;
    authored.Thickness = 0.5f;
    authored.EdgeFade = 0.25f;
    authored.MaxSteps = 96;
    authored.SampleQuality = Components::SssrSampleQuality::High;
    authored.MultiBounce = true;
    w1.AddComponentImmediate(e, authored);
    ASSERT_TRUE(Scene::WriteSceneFile(w1, scenePath, Scene::SceneWriteOptions{}));

    std::string text;
    {
        std::ifstream in(scenePath, std::ios::binary);
        text.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
    }
    // Exact keys: a drift here silently orphans every scene already on disk.
    EXPECT_NE(text.find("ScreenSpaceReflectionsEffect.enabled = true"), std::string::npos);
    EXPECT_NE(text.find("ScreenSpaceReflectionsEffect.intensity = 0.85"), std::string::npos);
    EXPECT_NE(text.find("ScreenSpaceReflectionsEffect.maxDistance = 250"), std::string::npos);
    EXPECT_NE(text.find("ScreenSpaceReflectionsEffect.thickness = 0.5"), std::string::npos);
    EXPECT_NE(text.find("ScreenSpaceReflectionsEffect.edgeFade = 0.25"), std::string::npos);
    EXPECT_NE(text.find("ScreenSpaceReflectionsEffect.maxSteps = 96"), std::string::npos);
    EXPECT_NE(text.find("ScreenSpaceReflectionsEffect.multiBounce = true"), std::string::npos);
    // EnumAsInt: the integer, never the "High" enumerator name.
    EXPECT_NE(text.find("ScreenSpaceReflectionsEffect.sampleQuality = 2"), std::string::npos);
    EXPECT_EQ(text.find("ScreenSpaceReflectionsEffect.sampleQuality = High"), std::string::npos);

    ECS::World w2;
    ASSERT_TRUE(Scene::ReadSceneInto(w2, scenePath, Scene::SceneReadOptions{}));
    const auto* loaded = w2.GetComponent<SSSR>(FindByTag(w2, "ssr"));
    ASSERT_NE(loaded, nullptr);
    EXPECT_TRUE(loaded->Enabled);
    EXPECT_FLOAT_EQ(loaded->Intensity, 0.85f);
    EXPECT_FLOAT_EQ(loaded->MaxDistance, 250.0f);
    EXPECT_FLOAT_EQ(loaded->Thickness, 0.5f);
    EXPECT_FLOAT_EQ(loaded->EdgeFade, 0.25f);
    EXPECT_EQ(loaded->MaxSteps, 96);
    EXPECT_EQ(loaded->SampleQuality, Components::SssrSampleQuality::High);
    EXPECT_TRUE(loaded->MultiBounce);

    // A hand-edited scene past every bound loads clamped, not rejected.
    std::string hostile = text;
    const auto replaceLine = [&hostile](const std::string& from, const std::string& to)
    {
        const auto pos = hostile.find(from);
        ASSERT_NE(pos, std::string::npos) << from;
        hostile.replace(pos, from.size(), to);
    };
    replaceLine("ScreenSpaceReflectionsEffect.intensity = 0.85",
                "ScreenSpaceReflectionsEffect.intensity = 500");
    replaceLine("ScreenSpaceReflectionsEffect.edgeFade = 0.25",
                "ScreenSpaceReflectionsEffect.edgeFade = 0");
    replaceLine("ScreenSpaceReflectionsEffect.maxSteps = 96",
                "ScreenSpaceReflectionsEffect.maxSteps = 100000");
    replaceLine("ScreenSpaceReflectionsEffect.sampleQuality = 2",
                "ScreenSpaceReflectionsEffect.sampleQuality = 77");
    {
        std::ofstream out(scenePath, std::ios::binary | std::ios::trunc);
        out << hostile;
    }
    ECS::World w3;
    ASSERT_TRUE(Scene::ReadSceneInto(w3, scenePath, Scene::SceneReadOptions{}));
    const auto* clamped = w3.GetComponent<SSSR>(FindByTag(w3, "ssr"));
    ASSERT_NE(clamped, nullptr);
    EXPECT_FLOAT_EQ(clamped->Intensity, SSSR::kIntensityMax);
    EXPECT_FLOAT_EQ(clamped->EdgeFade, SSSR::kMinEdgeFade);
    EXPECT_EQ(clamped->MaxSteps, SSSR::kMaxSteps);
    EXPECT_EQ(clamped->SampleQuality, Components::SssrSampleQuality::High);
}

// FilmSimulation: HalationTint[3] keeps the hand schema's single-tuple form
// "(r, g, b)" via TupleVec3, and both enums (grainMode/gateMask) keep their
// integer on-disk form with the future-value clamp to the last known mode.
TEST(SceneIO, PostProcessSchemaCollapse_FilmSimulationEffectReflectionParity)
{
    Components::FilmSimulationEffect film{};
    film.Enabled = false;
    film.FilmFrameRate = 18.0f;
    film.HalationEnabled = false;
    film.HalationIntensity = 1.5f;
    film.HalationRadius = 6.5f;
    film.HalationTint[0] = 0.5f;
    film.HalationTint[1] = 0.25f;
    film.HalationTint[2] = 0.125f;
    film.GrainEnabled = false;
    film.GrainMode = Components::FilmGrainMode::FidelityFXFast;
    film.GrainIntensity = 0.5f;
    film.GrainSize = 2.5f;
    film.GrainSmooth = false;
    film.GrainDensity = 0.75f;
    film.GrainShadowResponse = 0.25f;
    film.GrainMidtoneResponse = 0.5f;
    film.GrainHighlightResponse = 0.75f;
    film.GrainColored = false;
    film.HairEnabled = false;
    film.HairAmount = 1.5f;
    film.HairIntensity = 2.5f;
    film.HairWidth = 0.5f;
    film.HairLength = 128.0f;
    film.HairRandomSize = 0.5f;
    film.HairCurl = 0.75f;
    film.HairCurlRandomness = 0.25f;
    film.ScratchesEnabled = false;
    film.ScratchAmount = 3.5f;
    film.ScratchIntensity = 1.25f;
    film.ScratchWidth = 0.25f;
    film.ScratchLength = 0.5f;
    film.DustEnabled = false;
    film.DustAmount = 1.25f;
    film.DustIntensity = 0.5f;
    film.DustSize = 2.5f;
    film.DustRandomSize = 0.75f;
    film.GateWeaveEnabled = false;
    film.GateWeaveHorizontal = 1.5f;
    film.GateWeaveVertical = 0.25f;
    film.GateWeaveRotation = 0.5f;
    film.GateMask = Components::FilmGateMask::Academy137;
    film.GateMaskFeather = 16.5f;
    film.GateMaskRoundness = 0.5f;
    ExpectReflectionSchemaParity(
        "FilmSimulationEffect", film,
        [](const Components::FilmSimulationEffect& a, const Components::FilmSimulationEffect& b)
        {
            EXPECT_EQ(a.Enabled, b.Enabled);
            EXPECT_FLOAT_EQ(a.FilmFrameRate, b.FilmFrameRate);
            EXPECT_EQ(a.HalationEnabled, b.HalationEnabled);
            EXPECT_FLOAT_EQ(a.HalationIntensity, b.HalationIntensity);
            EXPECT_FLOAT_EQ(a.HalationRadius, b.HalationRadius);
            for (int i = 0; i < 3; ++i)
                EXPECT_FLOAT_EQ(a.HalationTint[i], b.HalationTint[i]);
            EXPECT_EQ(a.GrainEnabled, b.GrainEnabled);
            EXPECT_EQ(a.GrainMode, b.GrainMode);
            EXPECT_FLOAT_EQ(a.GrainIntensity, b.GrainIntensity);
            EXPECT_FLOAT_EQ(a.GrainSize, b.GrainSize);
            EXPECT_EQ(a.GrainSmooth, b.GrainSmooth);
            EXPECT_FLOAT_EQ(a.GrainDensity, b.GrainDensity);
            EXPECT_FLOAT_EQ(a.GrainShadowResponse, b.GrainShadowResponse);
            EXPECT_FLOAT_EQ(a.GrainMidtoneResponse, b.GrainMidtoneResponse);
            EXPECT_FLOAT_EQ(a.GrainHighlightResponse, b.GrainHighlightResponse);
            EXPECT_EQ(a.GrainColored, b.GrainColored);
            EXPECT_EQ(a.HairEnabled, b.HairEnabled);
            EXPECT_FLOAT_EQ(a.HairAmount, b.HairAmount);
            EXPECT_FLOAT_EQ(a.HairIntensity, b.HairIntensity);
            EXPECT_FLOAT_EQ(a.HairWidth, b.HairWidth);
            EXPECT_FLOAT_EQ(a.HairLength, b.HairLength);
            EXPECT_FLOAT_EQ(a.HairRandomSize, b.HairRandomSize);
            EXPECT_FLOAT_EQ(a.HairCurl, b.HairCurl);
            EXPECT_FLOAT_EQ(a.HairCurlRandomness, b.HairCurlRandomness);
            EXPECT_EQ(a.ScratchesEnabled, b.ScratchesEnabled);
            EXPECT_FLOAT_EQ(a.ScratchAmount, b.ScratchAmount);
            EXPECT_FLOAT_EQ(a.ScratchIntensity, b.ScratchIntensity);
            EXPECT_FLOAT_EQ(a.ScratchWidth, b.ScratchWidth);
            EXPECT_FLOAT_EQ(a.ScratchLength, b.ScratchLength);
            EXPECT_EQ(a.DustEnabled, b.DustEnabled);
            EXPECT_FLOAT_EQ(a.DustAmount, b.DustAmount);
            EXPECT_FLOAT_EQ(a.DustIntensity, b.DustIntensity);
            EXPECT_FLOAT_EQ(a.DustSize, b.DustSize);
            EXPECT_FLOAT_EQ(a.DustRandomSize, b.DustRandomSize);
            EXPECT_EQ(a.GateWeaveEnabled, b.GateWeaveEnabled);
            EXPECT_FLOAT_EQ(a.GateWeaveHorizontal, b.GateWeaveHorizontal);
            EXPECT_FLOAT_EQ(a.GateWeaveVertical, b.GateWeaveVertical);
            EXPECT_FLOAT_EQ(a.GateWeaveRotation, b.GateWeaveRotation);
            EXPECT_EQ(a.GateMask, b.GateMask);
            EXPECT_FLOAT_EQ(a.GateMaskFeather, b.GateMaskFeather);
            EXPECT_FLOAT_EQ(a.GateMaskRoundness, b.GateMaskRoundness);
        });
}

// ShadowSettings: mode keeps its integer on-disk form (the shipped
// Load_ShadowSettingsEffectModeDefaultsAndFutureFallback test greps the
// literal "mode = 1" line), and the bias clamps ride the descriptor.
TEST(SceneIO, PostProcessSchemaCollapse_ShadowSettingsEffectReflectionParity)
{
    Components::ShadowSettingsEffect shadow{};
    shadow.Enabled = false;
    shadow.Mode = Components::DirectionalShadowMode::RayTraced;
    shadow.MaxShadowDistance = 150.5f;
    shadow.SplitLambda = 0.5f;
    shadow.DepthBias = 0.005f;
    shadow.NormalBias = 1.25f;
    ExpectReflectionSchemaParity(
        "ShadowSettingsEffect", shadow,
        [](const Components::ShadowSettingsEffect& a, const Components::ShadowSettingsEffect& b)
        {
            EXPECT_EQ(a.Enabled, b.Enabled);
            EXPECT_EQ(a.Mode, b.Mode);
            EXPECT_FLOAT_EQ(a.MaxShadowDistance, b.MaxShadowDistance);
            EXPECT_FLOAT_EQ(a.SplitLambda, b.SplitLambda);
            EXPECT_FLOAT_EQ(a.DepthBias, b.DepthBias);
            EXPECT_FLOAT_EQ(a.NormalBias, b.NormalBias);
        });
}

// A property name the component has no field for is reported, not dropped in silence: each one is a
// load-report row naming the component, the authored key, its line and the fix, the log names the
// file, and the scene loads with every other line applied. One component per schema that records the
// name: the sky, ambient light and value curve hand-written schemas, and a reflected one (ColorGrade's
// pre-unification keys).
TEST(SceneIO, UnknownFieldIsReportedWithItsLineAndTheSceneLoads)
{
    const auto scenePath = MakeTempPath("unknown_field_report.scene");
    ASSERT_TRUE(WriteFile(scenePath,
                          "[scene name=\"UnknownFieldReport\" version=1]\n"
                          "\n"
                          "[entity id=\"look\"]\n"
                          "SkyEnvironment.SkyExposureTrim = 0.5\n"
                          "SkyEnvironment.MoonPhase01 = 0.25\n"
                          "AmbientLight.Intensity = 2\n"
                          "AmbientLight.Intesnity = 3\n"
                          "ColorGradeEffect.brightness = 0.5\n"
                          "ColorGradeEffect.contrast = 1.25\n"
                          "ColorGradeEffect.gamma = 1.2\n"
                          "ColorGradeEffect.hue = 0.1\n"
                          "ValueCurve.Loop = true\n"
                          "ValueCurve.Misspelt = 1\n"));

    std::vector<std::string> logLines;
    TestLog::ScopedEngineLogCapture capture(&logLines);
    Logger::Log::Warning("SceneIO unknown-field capture self test");
    Logger::Log::Flush();
    ASSERT_EQ(TestLog::CountLinesContaining(logLines, "SceneIO unknown-field capture self test"), 1u)
        << "the log capture is not receiving engine warnings; the reads below would be false";
    capture.Clear();

    ECS::World world;
    Scene::SceneReadOptions opts{};
    const Scene::SceneInstantiateResult readResult = Scene::ReadSceneInto(world, scenePath, opts);
    const Scene::SceneDegradation& degradation = readResult.Degradation;
    ASSERT_TRUE(readResult) << readResult.Error->message;
    Logger::Log::Flush();

    struct Expected
    {
        const char* Component;
        const char* Field;
        int Line;
    };
    const Expected expected[] = {{"SkyEnvironment", "MoonPhase01", 5},
                                 {"AmbientLight", "Intesnity", 7},
                                 {"ColorGradeEffect", "brightness", 8},
                                 {"ColorGradeEffect", "gamma", 10},
                                 {"ColorGradeEffect", "hue", 11},
                                 {"ValueCurve", "Misspelt", 13}};
    ASSERT_EQ(degradation.skips.size(), std::size(expected));
    for (const Expected& row : expected)
    {
        const auto skip = std::find_if(degradation.skips.begin(), degradation.skips.end(),
                                       [&row](const Scene::SceneDegradation::Skip& s)
                                       { return s.field == row.Field; });
        ASSERT_NE(skip, degradation.skips.end()) << row.Component << "." << row.Field << " is not in the load report";
        EXPECT_EQ(skip->component, row.Component);
        EXPECT_EQ(skip->entityId, "look");
        EXPECT_EQ(skip->line, row.Line) << row.Field;
        EXPECT_EQ(skip->file, scenePath);
        EXPECT_FALSE(skip->preserved) << "a save drops the line, which is the fix";
        EXPECT_EQ(skip->message, std::string(row.Component) + " has no field named '" + row.Field +
                                     "': delete the line or correct the spelling");
    }

    const std::string logged = TestLog::FirstLineContaining(logLines, "SkyEnvironment.MoonPhase01");
    EXPECT_NE(logged.find(scenePath.string()), std::string::npos) << logged;
    EXPECT_NE(logged.find("delete the line or correct the spelling"), std::string::npos) << logged;

    const auto e = FindByTag(world, "look");
    ASSERT_TRUE(e.IsValid());
    const auto* sky = world.GetComponent<Components::SkyEnvironment>(e);
    const auto* ambient = world.GetComponent<Components::AmbientLight>(e);
    const auto* grade = world.GetComponent<Components::ColorGradeEffect>(e);
    const auto* curve = world.GetComponent<Components::ValueCurve>(e);
    ASSERT_NE(sky, nullptr);
    ASSERT_NE(ambient, nullptr);
    ASSERT_NE(grade, nullptr);
    ASSERT_NE(curve, nullptr);
    EXPECT_FLOAT_EQ(sky->SkyExposureTrim, 0.5f);
    EXPECT_FLOAT_EQ(ambient->Intensity, 2.0f);
    EXPECT_FLOAT_EQ(grade->Contrast, 1.25f);
    EXPECT_TRUE(curve->Loop);
}

// A saved easing reads back from its code name and from the name the curve presets show.
TEST(SceneIO, ValueCurveBuiltinEasingReadsTheCodeNameAndThePresetName)
{
    const auto scenePath = MakeTempPath("value_curve_easing_names.scene");
    ASSERT_TRUE(WriteFile(scenePath,
                          "[scene name=\"EasingNames\" version=1]\n"
                          "\n"
                          "[entity id=\"code\"]\n"
                          "ValueCurve.builtinEasing = QuadInOut\n"
                          "\n"
                          "[entity id=\"preset\"]\n"
                          "ValueCurve.builtinEasing = \"Quad In Out\"\n"));

    ECS::World world;
    Scene::SceneReadOptions opts{};
    const auto readResult = Scene::ReadSceneInto(world, scenePath, opts);
    ASSERT_TRUE(readResult) << readResult.Error->message;
    for (const char* tag : {"code", "preset"})
    {
        const auto e = FindByTag(world, tag);
        ASSERT_TRUE(e.IsValid()) << tag;
        const auto* curve = world.GetComponent<Components::ValueCurve>(e);
        ASSERT_NE(curve, nullptr) << tag;
        EXPECT_EQ(curve->BuiltinEasing, Math::TweenEasing::QuadInOut) << tag;
    }
}

// A block that also holds a malformed value is applied again one field at a time, and that pass meets
// every unknown name a second time. Each line is still one row: the unknown names once, the malformed
// values once.
TEST(SceneIO, UnknownFieldIsReportedOnceWhenItsBlockAlsoHasAMalformedValue)
{
    const auto scenePath = MakeTempPath("unknown_field_retry.scene");
    ASSERT_TRUE(WriteFile(scenePath,
                          "[scene name=\"UnknownFieldRetry\" version=1]\n"
                          "\n"
                          "[entity id=\"look\"]\n"
                          "SkyEnvironment.MoonPhase01 = 0.25\n"
                          "SkyEnvironment.SkyExposureTrim = notanumber\n"
                          "ColorGradeEffect.brightness = 0.5\n"
                          "ColorGradeEffect.contrast = notanumber\n"));

    ECS::World world;
    Scene::SceneReadOptions opts{};
    const Scene::SceneInstantiateResult readResult = Scene::ReadSceneInto(world, scenePath, opts);
    const Scene::SceneDegradation& degradation = readResult.Degradation;
    ASSERT_TRUE(readResult) << readResult.Error->message;

    std::string rows;
    for (const Scene::SceneDegradation::Skip& skip : degradation.skips)
        rows += "\n  " + skip.component + "." + skip.field + ": " + skip.message;
    for (const char* field : {"MoonPhase01", "SkyExposureTrim", "brightness", "contrast"})
        EXPECT_EQ(std::count_if(degradation.skips.begin(), degradation.skips.end(),
                                [field](const Scene::SceneDegradation::Skip& s)
                                { return s.field == field; }),
                  1)
            << field << rows;
    EXPECT_EQ(degradation.skips.size(), 4u) << rows;
}

// A renderer's layers are saved as the layer numbers in brackets and load back as the same layers.
TEST(SceneIO, RenderLayersRoundTripAsLayerNumbers)
{
    const auto scenePath = MakeTempPath("render_layers_round_trip.scene");
    ECS::World source;
    const auto entity = source.CreateEntity();
    source.AddComponentImmediate(entity, Components::MakeSceneEntityTag("m"));
    Components::MeshRenderer renderer{};
    renderer.RenderLayers = Rendering::RenderLayerMask::FromLayer(1) | Rendering::RenderLayerMask::FromLayer(2);
    source.AddComponentImmediate(entity, renderer);
    ASSERT_TRUE(Scene::WriteSceneFile(source, scenePath, Scene::SceneWriteOptions{}));
    std::string saved;
    ASSERT_TRUE(ReadFile(scenePath, saved));
    EXPECT_NE(saved.find("MeshRenderer.renderLayers = [1, 2]\n"), std::string::npos) << saved;

    ECS::World result;
    const auto readResult = Scene::ReadSceneInto(result, scenePath, Scene::SceneReadOptions{});
    ASSERT_TRUE(readResult)
        << readResult.Error->message;
    const auto* loaded = result.GetComponent<Components::MeshRenderer>(FindByTag(result, "m"));
    ASSERT_NE(loaded, nullptr);
    EXPECT_EQ(loaded->RenderLayers, renderer.RenderLayers);
}

// A camera that draws every layer is saved as the word all; its volume layers use the same text.
TEST(SceneIO, CameraLayersAtAllRoundTripAsTheWordAll)
{
    const auto scenePath = MakeTempPath("camera_layers_all.scene");
    ECS::World source;
    const auto entity = source.CreateEntity();
    source.AddComponentImmediate(entity, Components::MakeSceneEntityTag("c"));
    Components::Camera camera{};
    camera.VolumeLayers = Rendering::RenderLayerMask::FromLayer(4);
    source.AddComponentImmediate(entity, camera);
    ASSERT_TRUE(Scene::WriteSceneFile(source, scenePath, Scene::SceneWriteOptions{}));
    std::string saved;
    ASSERT_TRUE(ReadFile(scenePath, saved));
    EXPECT_NE(saved.find("Camera.visibleLayers = all\n"), std::string::npos) << saved;
    EXPECT_NE(saved.find("Camera.volumeLayers = [4]\n"), std::string::npos) << saved;

    ECS::World result;
    const auto readResult = Scene::ReadSceneInto(result, scenePath, Scene::SceneReadOptions{});
    ASSERT_TRUE(readResult)
        << readResult.Error->message;
    const auto* loaded = result.GetComponent<Components::Camera>(FindByTag(result, "c"));
    ASSERT_NE(loaded, nullptr);
    EXPECT_EQ(loaded->VisibleLayers, Rendering::RenderLayerMask::All());
    EXPECT_EQ(loaded->VolumeLayers, Rendering::RenderLayerMask::FromLayer(4));
}

// A camera saved with its world drawing paused loads paused.
TEST(SceneIO, CameraWorldDrawingPausedRoundTrips)
{
    const auto scenePath = MakeTempPath("camera_world_drawing_paused.scene");
    ECS::World source;
    const auto entity = source.CreateEntity();
    source.AddComponentImmediate(entity, Components::MakeSceneEntityTag("c"));
    Components::Camera camera{};
    camera.WorldDrawingPaused = true;
    source.AddComponentImmediate(entity, camera);
    ASSERT_TRUE(Scene::WriteSceneFile(source, scenePath, Scene::SceneWriteOptions{}));
    std::string saved;
    ASSERT_TRUE(ReadFile(scenePath, saved));
    EXPECT_NE(saved.find("Camera.worldDrawingPaused = true\n"), std::string::npos) << saved;

    ECS::World result;
    const auto readResult = Scene::ReadSceneInto(result, scenePath, Scene::SceneReadOptions{});
    ASSERT_TRUE(readResult)
        << readResult.Error->message;
    const auto* loaded = result.GetComponent<Components::Camera>(FindByTag(result, "c"));
    ASSERT_NE(loaded, nullptr);
    EXPECT_TRUE(loaded->WorldDrawingPaused);
}

// The old mask keys are not read: under the list form "= 2" would mean layer 2, not layer 1. Each one is
// a load-report row on its own line, for a hand-written schema and for a reflected one, and the field
// keeps its default.
TEST(SceneIO, OldRenderLayerMaskKeysAreReportedAsUnknownFields)
{
    const auto scenePath = MakeTempPath("render_layer_mask_old_keys.scene");
    ASSERT_TRUE(WriteFile(scenePath,
                          "[scene name=\"OldLayerKeys\" version=1]\n"
                          "\n"
                          "[entity id=\"old\"]\n"
                          "MeshRenderer.renderLayerMask = 2\n"
                          "MeshRenderer.shadowCasting = Off\n"
                          "ParticleRenderer.RenderLayerMask = 2\n"
                          "ReflectionProbe.CullMask = 2\n"));

    ECS::World world;
    Scene::SceneReadOptions opts{};
    const Scene::SceneInstantiateResult readResult = Scene::ReadSceneInto(world, scenePath, opts);
    const Scene::SceneDegradation& degradation = readResult.Degradation;
    ASSERT_TRUE(readResult) << readResult.Error->message;

    struct Expected
    {
        const char* Component;
        const char* Field;
        int Line;
    };
    const Expected expected[] = {{"MeshRenderer", "renderLayerMask", 4},
                                 {"ParticleRenderer", "RenderLayerMask", 6},
                                 {"ReflectionProbe", "CullMask", 7}};
    for (const Expected& row : expected)
    {
        const auto skip = std::find_if(degradation.skips.begin(), degradation.skips.end(),
                                       [&row](const Scene::SceneDegradation::Skip& s)
                                       {
                                           return s.component == row.Component && s.field == row.Field;
                                       });
        ASSERT_NE(skip, degradation.skips.end()) << row.Component << "." << row.Field << " is not in the load report";
        EXPECT_EQ(skip->line, row.Line) << row.Field;
        EXPECT_FALSE(skip->preserved) << row.Field << ": a save drops the old key";
    }

    const auto e = FindByTag(world, "old");
    const auto* mesh = world.GetComponent<Components::MeshRenderer>(e);
    const auto* particles = world.GetComponent<Components::ParticleRenderer>(e);
    const auto* probe = world.GetComponent<Components::ReflectionProbe>(e);
    ASSERT_NE(mesh, nullptr);
    ASSERT_NE(particles, nullptr);
    ASSERT_NE(probe, nullptr);
    EXPECT_EQ(mesh->shadowCasting, Components::ShadowCasting::Off) << "the block's other lines still apply";
    EXPECT_EQ(mesh->RenderLayers, Rendering::RenderLayerMask::Default());
    EXPECT_EQ(particles->RenderLayers, Rendering::RenderLayerMask::Default());
    EXPECT_EQ(probe->CapturedLayers, Rendering::RenderLayerMask::All());
}

// A reflection probe's captured layers are saved as the layer list under CapturedLayers and load back.
TEST(SceneIO, ReflectionProbeCapturedLayersRoundTrip)
{
    const auto scenePath = MakeTempPath("probe_captured_layers.scene");
    ECS::World source;
    const auto entity = source.CreateEntity();
    source.AddComponentImmediate(entity, Components::MakeSceneEntityTag("p"));
    Components::ReflectionProbe probe{};
    probe.CapturedLayers = Rendering::RenderLayerMask::FromLayer(1) | Rendering::RenderLayerMask::FromLayer(3);
    source.AddComponentImmediate(entity, probe);
    ASSERT_TRUE(Scene::WriteSceneFile(source, scenePath, Scene::SceneWriteOptions{}));
    std::string saved;
    ASSERT_TRUE(ReadFile(scenePath, saved));
    EXPECT_NE(saved.find("ReflectionProbe.CapturedLayers = [1, 3]\n"), std::string::npos) << saved;

    ECS::World result;
    const auto readResult = Scene::ReadSceneInto(result, scenePath, Scene::SceneReadOptions{});
    ASSERT_TRUE(readResult)
        << readResult.Error->message;
    const auto* loaded = result.GetComponent<Components::ReflectionProbe>(FindByTag(result, "p"));
    ASSERT_NE(loaded, nullptr);
    EXPECT_EQ(loaded->CapturedLayers, probe.CapturedLayers);
}

// The reflection path applies the descriptor-registered load clamps (the hand
// schemas' out-of-range protection) — here min-only clamps on AmbientOcclusion
// and the two-sided CAS strength clamp, exercised straight through the
// synthesized schema the collapse ships.
TEST(SceneIO, PostProcessSchemaCollapse_ReflectionAppliesRegisteredLoadClamps)
{
    {
        const ECS::ComponentTypeId typeId = ECS::ComponentFieldRegistry::FindByName("AmbientOcclusionEffect");
        ASSERT_NE(typeId, 0u);
        const Scene::ReflectionSceneSchema reflection(typeId, "AmbientOcclusionEffect");
        ECS::World w;
        const ECS::EntityHandle e = w.CreateEntity();
        ASSERT_TRUE(e.IsValid());
        const std::vector<std::pair<std::string_view, std::string_view>> props{
            {"intensity", "-3"}, {"radius", "-0.5"}, {"thickness", "2.5"}};
        Scene::SceneReadContext ctx{};
        std::string err;
        ASSERT_TRUE(reflection.ApplyProperties(w, e, ctx, props, &err, nullptr)) << err;
        const auto* ao = w.GetComponent<Components::AmbientOcclusionEffect>(e);
        ASSERT_NE(ao, nullptr);
        EXPECT_FLOAT_EQ(ao->Intensity, 0.0f);
        EXPECT_FLOAT_EQ(ao->Radius, 0.0f);
        EXPECT_FLOAT_EQ(ao->Thickness, 2.5f); // in-range value passes through
    }
    {
        const ECS::ComponentTypeId typeId =
            ECS::ComponentFieldRegistry::FindByName("ContrastAdaptiveSharpenEffect");
        ASSERT_NE(typeId, 0u);
        const Scene::ReflectionSceneSchema reflection(typeId, "ContrastAdaptiveSharpenEffect");
        ECS::World w;
        const ECS::EntityHandle e = w.CreateEntity();
        ASSERT_TRUE(e.IsValid());
        const std::vector<std::pair<std::string_view, std::string_view>> props{{"strength", "7.5"}};
        Scene::SceneReadContext ctx{};
        std::string err;
        ASSERT_TRUE(reflection.ApplyProperties(w, e, ctx, props, &err, nullptr)) << err;
        const auto* cas = w.GetComponent<Components::ContrastAdaptiveSharpenEffect>(e);
        ASSERT_NE(cas, nullptr);
        EXPECT_FLOAT_EQ(cas->Strength, 1.0f);
    }
    {
        // Enum-as-int range: an out-of-table blendMode clamps into the table
        // (the hand schema hard-failed the load; the descriptor path prefers
        // load resilience — the value lands on the nearest valid mode).
        const ECS::ComponentTypeId typeId = ECS::ComponentFieldRegistry::FindByName("ColorFilterEffect");
        ASSERT_NE(typeId, 0u);
        const Scene::ReflectionSceneSchema reflection(typeId, "ColorFilterEffect");
        ECS::World w;
        const ECS::EntityHandle e = w.CreateEntity();
        ASSERT_TRUE(e.IsValid());
        const std::vector<std::pair<std::string_view, std::string_view>> props{{"blendmode", "99"}};
        Scene::SceneReadContext ctx{};
        std::string err;
        ASSERT_TRUE(reflection.ApplyProperties(w, e, ctx, props, &err, nullptr)) << err;
        const auto* filter = w.GetComponent<Components::ColorFilterEffect>(e);
        ASSERT_NE(filter, nullptr);
        EXPECT_EQ(filter->BlendMode, Components::ColorFilterBlendMode::SoftLight);
    }
    {
        // DepthOfField legacy load-only keys: accepted (with clamps) from older
        // scenes even though the reflection path never serializes them.
        const ECS::ComponentTypeId typeId = ECS::ComponentFieldRegistry::FindByName("DepthOfFieldEffect");
        ASSERT_NE(typeId, 0u);
        const Scene::ReflectionSceneSchema reflection(typeId, "DepthOfFieldEffect");
        ECS::World w;
        const ECS::EntityHandle e = w.CreateEntity();
        ASSERT_TRUE(e.IsValid());
        const std::vector<std::pair<std::string_view, std::string_view>> props{
            {"debugmode", "5"}, {"debugalpha", "1.5"}, {"maxradius", "4096"}};
        Scene::SceneReadContext ctx{};
        std::string err;
        ASSERT_TRUE(reflection.ApplyProperties(w, e, ctx, props, &err, nullptr)) << err;
        const auto* dof = w.GetComponent<Components::DepthOfFieldEffect>(e);
        ASSERT_NE(dof, nullptr);
        EXPECT_EQ(dof->DebugMode, 1);
        EXPECT_FLOAT_EQ(dof->DebugAlpha, 1.0f);
        EXPECT_FLOAT_EQ(dof->MaxRadius, Components::DepthOfFieldEffect::kMaxRadiusMax);
    }
    {
        // ColorGrade white-balance/hue clamps: hand-edited out-of-range values
        // land on the descriptor bounds instead of reaching the extraction unclamped.
        const ECS::ComponentTypeId typeId = ECS::ComponentFieldRegistry::FindByName("ColorGradeEffect");
        ASSERT_NE(typeId, 0u);
        const Scene::ReflectionSceneSchema reflection(typeId, "ColorGradeEffect");
        ECS::World w;
        const ECS::EntityHandle e = w.CreateEntity();
        ASSERT_TRUE(e.IsValid());
        const std::vector<std::pair<std::string_view, std::string_view>> props{
            {"temperature", "500"}, {"tint", "-500"}, {"hueshift", "900"}};
        Scene::SceneReadContext ctx{};
        std::string err;
        ASSERT_TRUE(reflection.ApplyProperties(w, e, ctx, props, &err, nullptr)) << err;
        const auto* grade = w.GetComponent<Components::ColorGradeEffect>(e);
        ASSERT_NE(grade, nullptr);
        EXPECT_FLOAT_EQ(grade->Temperature, 100.0f);
        EXPECT_FLOAT_EQ(grade->Tint, -100.0f);
        EXPECT_FLOAT_EQ(grade->HueShift, 180.0f);
    }
}

// ColorGradeEffect round-trips every authored field. The .scene parser
// lowercases property keys before schema dispatch, so the schema must compare
// lowercased names — the original mixed-case comparisons (shadowsColorR, ...)
// never matched, and any scene carrying a saved or converted grade failed to
// load. Found by the Phase 0 schema audit.
TEST(SceneIO, SaveThenLoad_RoundTripColorGradeEffect)
{
    const auto scenePath = MakeTempPath("color_grade.scene");

    ECS::World w1;
    const ECS::EntityHandle e = w1.CreateEntity();
    ASSERT_TRUE(e.IsValid());
    w1.AddComponentImmediate(e, Components::MakeSceneEntityTag("cgr"));
    w1.AddComponentImmediate(e, Components::PostProcessVolume{});
    Components::ColorGradeEffect grade{};
    grade.ShadowsColor[0] = 0.05f;
    grade.ShadowsColor[2] = -0.04f;
    grade.ShadowsLightness = -0.1f;
    grade.MidtonesColor[1] = 0.02f;
    grade.MidtonesLightness = 0.05f;
    grade.HighlightsColor[0] = -0.03f;
    grade.HighlightsColor[1] = 0.01f;
    grade.HighlightsLightness = 0.2f;
    grade.Contrast = 1.15f;
    grade.Saturation = 0.9f;
    grade.HueShift = 40.0f;
    grade.Temperature = -30.0f;
    grade.Tint = 12.5f;
    grade.GradeInLog = false;
    grade.ShadowsStart = 0.05f;
    grade.ShadowsEnd = 0.35f;
    grade.HighlightsStart = 0.55f;
    grade.HighlightsEnd = 0.85f;
    w1.AddComponentImmediate(e, grade);
    ASSERT_TRUE(Scene::WriteSceneFile(w1, scenePath, Scene::SceneWriteOptions{}));

    ECS::World w2;
    ASSERT_TRUE(Scene::ReadSceneInto(w2, scenePath, Scene::SceneReadOptions{}));
    const auto e2 = FindByTag(w2, "cgr");
    ASSERT_TRUE(e2.IsValid());
    const auto* g2 = w2.GetComponent<Components::ColorGradeEffect>(e2);
    ASSERT_NE(g2, nullptr);
    EXPECT_TRUE(g2->Enabled);
    EXPECT_FLOAT_EQ(g2->ShadowsColor[0], 0.05f);
    EXPECT_FLOAT_EQ(g2->ShadowsColor[1], 0.0f);
    EXPECT_FLOAT_EQ(g2->ShadowsColor[2], -0.04f);
    EXPECT_FLOAT_EQ(g2->ShadowsLightness, -0.1f);
    EXPECT_FLOAT_EQ(g2->MidtonesColor[1], 0.02f);
    EXPECT_FLOAT_EQ(g2->MidtonesLightness, 0.05f);
    EXPECT_FLOAT_EQ(g2->HighlightsColor[0], -0.03f);
    EXPECT_FLOAT_EQ(g2->HighlightsColor[1], 0.01f);
    EXPECT_FLOAT_EQ(g2->HighlightsLightness, 0.2f);
    EXPECT_FLOAT_EQ(g2->Contrast, 1.15f);
    EXPECT_FLOAT_EQ(g2->Saturation, 0.9f);
    EXPECT_FLOAT_EQ(g2->HueShift, 40.0f);
    EXPECT_FLOAT_EQ(g2->Temperature, -30.0f);
    EXPECT_FLOAT_EQ(g2->Tint, 12.5f);
    EXPECT_FALSE(g2->GradeInLog);
    EXPECT_FLOAT_EQ(g2->ShadowsStart, 0.05f);
    EXPECT_FLOAT_EQ(g2->ShadowsEnd, 0.35f);
    EXPECT_FLOAT_EQ(g2->HighlightsStart, 0.55f);
    EXPECT_FLOAT_EQ(g2->HighlightsEnd, 0.85f);
}

// Whole-file drift-guard for the collapse: a scene carrying collapsed
// (reflection-serialized) and kept (hand-serialized) effects together resaves
// byte-identically after a load — the serialize→load→serialize fixed point
// the §6 gate demands. Holds under both regimes, so it also proves the
// deletion commit changed no serialized state.
TEST(SceneIO, PostProcessSchemaCollapse_SceneResaveIsByteIdentical)
{
    // Both saves write a fresh file (same stem, so identical headers): saving
    // over an existing file runs the preserve-unknown-sections scan, whose
    // cosmetic whitespace would leak into the byte compare.
    const auto scenePath = MakeTempPath("pp_collapse_fixed_point.scene");
    const auto resaveDir = scenePath.parent_path() / "pp_resave";
    std::error_code ec;
    std::filesystem::create_directories(resaveDir, ec);
    const auto resavePath = resaveDir / scenePath.filename();
    std::filesystem::remove(scenePath, ec);
    std::filesystem::remove(resavePath, ec);

    ECS::World w1;
    const ECS::EntityHandle e = w1.CreateEntity();
    ASSERT_TRUE(e.IsValid());
    w1.AddComponentImmediate(e, Components::MakeSceneEntityTag("ppx"));
    // Author a Name so the loader's fill-Name-from-entity-id fallback does not
    // add state on load (the fixed point would otherwise gain a Name line).
    Components::Name name{};
    std::memcpy(name.value, "ppx", 4);
    w1.AddComponentImmediate(e, name);
    Components::PostProcessVolume vol{};
    vol.Weight = 0.5f;
    vol.Priority = 2;
    vol.BlendDistance = 3.0f;
    w1.AddComponentImmediate(e, vol);
    Components::CrtEffect crt{};
    crt.Intensity = 0.8f;
    crt.Scanlines = 0.22f;
    w1.AddComponentImmediate(e, crt);
    Components::ExposureAdjustmentEffect adjust{};
    adjust.Compensation = 1.5f;
    adjust.ClampMin = true;
    adjust.MinEv = 5.0f;
    w1.AddComponentImmediate(e, adjust);
    Components::BloomEffect bloom{};
    bloom.Threshold = 1.3f;
    bloom.Radius = 3.5f;
    w1.AddComponentImmediate(e, bloom);
    Components::VignetteEffect vig{};
    vig.Intensity = 0.35f;
    vig.Color.r = 0.1f;
    vig.Color.b = 0.2f;
    w1.AddComponentImmediate(e, vig);
    Components::DebandEffect deband{};
    deband.ThresholdLsb = 4.0f;
    w1.AddComponentImmediate(e, deband);
    Components::AmbientOcclusionEffect ao{};
    ao.Intensity = 1.5f;
    ao.Radius = 2.25f;
    w1.AddComponentImmediate(e, ao);
    Components::ContrastAdaptiveSharpenEffect cas{};
    cas.Strength = 0.65f;
    cas.StackOrder = 2;
    w1.AddComponentImmediate(e, cas);
    Components::FastBlurEffect blur{};
    blur.Intensity = 0.35f;
    blur.FocusDistance = 18.5f;
    w1.AddComponentImmediate(e, blur);
    Components::HeatDistortionEffect heat{};
    heat.Strength = 5.5f;
    heat.Softness = 1.75f;
    w1.AddComponentImmediate(e, heat);
    Components::ColorFilterEffect filter{};
    filter.BlendMode = Components::ColorFilterBlendMode::Add;
    filter.Color[0] = 0.25f;
    filter.Intensity = 0.8f;
    w1.AddComponentImmediate(e, filter);
    Components::ColorGradeEffect grade{};
    grade.ShadowsColor[1] = 0.05f;
    grade.Contrast = 1.15f;
    w1.AddComponentImmediate(e, grade);
    Components::ChromaticAberrationEffect ca{};
    ca.Intensity = 2.5f;
    ca.LongitudinalIntensity = 3.25f;
    w1.AddComponentImmediate(e, ca);
    Components::DepthOfFieldEffect dof{};
    dof.MaxRadius = 24.5f;
    dof.SamplingQuality = Components::DofSamplingQuality::Quality;
    w1.AddComponentImmediate(e, dof);
    Components::FilmSimulationEffect film{};
    film.FilmFrameRate = 18.0f;
    film.HalationTint[0] = 0.5f;
    film.GateMask = Components::FilmGateMask::Academy137;
    w1.AddComponentImmediate(e, film);
    Components::ShadowSettingsEffect shadow{};
    shadow.Mode = Components::DirectionalShadowMode::RayTraced;
    shadow.MaxShadowDistance = 150.5f;
    w1.AddComponentImmediate(e, shadow);
    ASSERT_TRUE(Scene::WriteSceneFile(w1, scenePath, Scene::SceneWriteOptions{}));

    std::string firstSave;
    {
        std::ifstream in(scenePath, std::ios::binary);
        firstSave.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
    }

    ECS::World w2;
    ASSERT_TRUE(Scene::ReadSceneInto(w2, scenePath, Scene::SceneReadOptions{}));
    const auto e2 = FindByTag(w2, "ppx");
    ASSERT_TRUE(e2.IsValid());
    const auto* crt2 = w2.GetComponent<Components::CrtEffect>(e2);
    ASSERT_NE(crt2, nullptr);
    EXPECT_FLOAT_EQ(crt2->Intensity, 0.8f);
    EXPECT_FLOAT_EQ(crt2->Scanlines, 0.22f);
    const auto* adj2 = w2.GetComponent<Components::ExposureAdjustmentEffect>(e2);
    ASSERT_NE(adj2, nullptr);
    EXPECT_FLOAT_EQ(adj2->Compensation, 1.5f);
    EXPECT_TRUE(adj2->ClampMin);
    EXPECT_FLOAT_EQ(adj2->MinEv, 5.0f);
    const auto* vig2 = w2.GetComponent<Components::VignetteEffect>(e2);
    ASSERT_NE(vig2, nullptr);
    EXPECT_FLOAT_EQ(vig2->Color.r, 0.1f);
    EXPECT_FLOAT_EQ(vig2->Color.b, 0.2f);

    ASSERT_TRUE(Scene::WriteSceneFile(w2, resavePath, Scene::SceneWriteOptions{}));
    std::string secondSave;
    {
        std::ifstream in(resavePath, std::ios::binary);
        secondSave.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
    }
    EXPECT_EQ(firstSave, secondSave);
}

// A scene that predates physical-unit serialization (no intensityUnit/colorTemperature lines) must
// load to the struct defaults: Unitless (anchor-invariant) and colour temperature off. Built by
// saving a real scene then stripping the new lines, so it exercises the actual on-disk format.
TEST(SceneIO, LoadLegacyLightWithoutUnitFields_DefaultsToUnitless)
{
    const auto scenePath = MakeTempPath("light_legacy.scene");

    ECS::World w1;
    const ECS::EntityHandle e = w1.CreateEntity();
    ASSERT_TRUE(e.IsValid());
    w1.AddComponentImmediate(e, Components::MakeSceneEntityTag("legacy"));
    Components::Light l{};
    l.Intensity = 2.0f; // left Unitless / temperature off (the pre-physical-units state)
    w1.AddComponentImmediate(e, l);
    ASSERT_TRUE(Scene::WriteSceneFile(w1, scenePath, Scene::SceneWriteOptions{}));

    // Strip the new physical-authoring lines to emulate a scene saved before they existed.
    {
        std::ifstream in(scenePath, std::ios::binary);
        std::string body((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        in.close();
        std::istringstream iss(body);
        std::ostringstream oss;
        for (std::string line; std::getline(iss, line);)
        {
            if (line.find("intensityUnit") != std::string::npos ||
                line.find("useColorTemperature") != std::string::npos ||
                line.find("colorTemperature") != std::string::npos)
                continue;
            oss << line << "\n";
        }
        std::ofstream out(scenePath, std::ios::binary | std::ios::trunc);
        out << oss.str();
    }

    ECS::World w2;
    ASSERT_TRUE(Scene::ReadSceneInto(w2, scenePath, Scene::SceneReadOptions{}));
    auto e2 = FindByTag(w2, "legacy");
    ASSERT_TRUE(e2.IsValid());
    auto* l2 = w2.GetComponent<Components::Light>(e2);
    ASSERT_NE(l2, nullptr);
    EXPECT_EQ(l2->IntensityUnit, Components::LightUnit::Unitless); // anchor-invariant -> no brightness change
    EXPECT_FALSE(l2->UseColorTemperature);
    EXPECT_FLOAT_EQ(l2->Intensity, 2.0f);
}

TEST(SceneIO, SaveThenLoad_RoundTripAllTerrainGrassSettings)
{
    const auto scenePath = MakeTempPath("terrain_grass_roundtrip.scene");
    Scene::EnsureTerrainSceneSchemasRegistered();
    Scene::EnsureTerrainGrassSceneSchemasRegistered();

    ECS::World w1;
    const ECS::EntityHandle e = w1.CreateEntity();
    ASSERT_TRUE(e.IsValid());
    w1.AddComponentImmediate(e, Components::MakeSceneEntityTag("terrain"));

    Components::Terrain terrain{};
    terrain.MaterialTiling = 7.5f;
    const GUID terrainAssetGuid(GUID::Data{{
        0x10, 0x32, 0x54, 0x76,
        0x98, 0xba,
        0xdc, 0xfe,
        0x01, 0x23,
        0x45, 0x67, 0x89, 0xab, 0xcd, 0xef
    }});
    terrain.TerrainAssetGuid.Set(terrainAssetGuid);
    terrain.TerrainAssetType = 7;
    w1.AddComponentImmediate(e, terrain);

    Components::TerrainGrass grass{};
    // The non-default value, so a dropped key would load as Dither and fail below.
    grass.RenderMode = Components::TerrainGrassRenderMode::Blend;
    grass.BladesPerSquareMeter = 1.75f;
    grass.BladeHeight = 3.25f;
    grass.BladeWidth = 0.075f;
    grass.BladeTilt = 0.4f;
    grass.BladeBend = 0.55f;
    grass.BladeTwist = 0.75f;
    grass.BladeTaperStart = 0.45f;
    grass.TuftFan = 0.9f;
    grass.ClumpSize = 2.25f;
    grass.ClumpHeightVariance = 0.55f;
    grass.ClumpAlignment = 0.8f;
    grass.ClumpTaper = 0.65f;
    grass.HueVariation = 0.7f;
    grass.RootFadeStart = 0.12f;
    grass.RootFadeEnd = 0.83f;
    grass.BladeSegments = 9u;
    grass.RandomScale = 0.42f;
    grass.LayerIndex = 2;
    grass.MaskThreshold = 0.62f;
    grass.Range = 620.0f;
    grass.DensityFalloff = 3.5f;
    grass.PlacementSeed = 11.25f;
    grass.WindStrength = 3.5f;
    grass.WindRestingLean = 0.2f;
    grass.WindFlutterAmount = 0.31f;
    grass.WindFlutterSpeed = 4.6f;
    grass.Brightness = 1.35f;
    grass.RandomBrightness = 0.22f;
    grass.GroundingStrength = 0.25f;
    grass.GroundTintHeight = 0.7f;
    grass.LightBlendHeight = 0.86f;
    grass.CanopyShade = 1.5f;
    grass.GroundDarkening = 0.55f;
    grass.SoilColor = 0xFF112244u;
    grass.Translucency = 0.65f;
    grass.TextureGrass = true;
    grass.TextureCardsPerSquareMeter = 0.73f;
    grass.TextureSize = 1.25f;
    grass.UseSplatRootColor = false;
    grass.RootColor = 0xFF112233u;
    grass.TipColor = 0xFF88AA22u;
    grass.BacklightColor = 0xFFE6F06Au;
    const GUID albedoGuid("00112233-4455-6677-8899-aabbccddeeff");
    const GUID alphaGuid("11112222-3333-4444-5555-666677778888");
    const GUID normalGuid("99998888-7777-6666-5555-444433332222");
    grass.AlbedoTextureAssetGuid.Set(albedoGuid);
    grass.AlphaTextureAssetGuid.Set(alphaGuid);
    grass.NormalTextureAssetGuid.Set(normalGuid);
    grass.AtlasColumns = 4u;
    grass.AtlasRows = 3u;
    grass.AtlasTileCount = 10u;
    grass.AlphaCutoff = 0.41f;
    grass.NormalStrength = 1.2f;
    w1.AddComponentImmediate(e, grass);
    ECS::Entity(&w1, e).SetEnabled<Components::TerrainGrass>(false);

    ASSERT_TRUE(Scene::WriteSceneFile(w1, scenePath, Scene::SceneWriteOptions{}));

    std::string saved;
    ASSERT_TRUE(ReadFile(scenePath, saved));
    EXPECT_NE(saved.find("Terrain.terrainAsset = \"10325476-98ba-dcfe-0123-456789abcdef\""), std::string::npos);
    EXPECT_NE(saved.find("Terrain.terrainAssetType = 7"), std::string::npos);
    EXPECT_NE(saved.find("Terrain.materialTiling = 7.5"), std::string::npos);
    EXPECT_NE(saved.find("TerrainGrass.enabled = false"), std::string::npos);
    EXPECT_NE(saved.find("TerrainGrass.renderMode = Blend"), std::string::npos);
    EXPECT_NE(saved.find("TerrainGrass.bladesPerSquareMeter = 1.75"), std::string::npos);
    EXPECT_NE(saved.find("TerrainGrass.bladeHeight = 3.25"), std::string::npos);
    EXPECT_NE(saved.find("TerrainGrass.bladeWidth = 0.075"), std::string::npos);
    EXPECT_NE(saved.find("TerrainGrass.bladeTilt = 0.4"), std::string::npos);
    EXPECT_NE(saved.find("TerrainGrass.bladeBend = 0.55"), std::string::npos);
    EXPECT_NE(saved.find("TerrainGrass.bladeTwist = 0.75"), std::string::npos);
    EXPECT_NE(saved.find("TerrainGrass.bladeTaperStart = 0.45"), std::string::npos);
    EXPECT_NE(saved.find("TerrainGrass.tuftFan = 0.9"), std::string::npos);
    EXPECT_NE(saved.find("TerrainGrass.clumpSize = 2.25"), std::string::npos);
    EXPECT_NE(saved.find("TerrainGrass.clumpHeightVariance = 0.55"), std::string::npos);
    EXPECT_NE(saved.find("TerrainGrass.clumpAlignment = 0.8"), std::string::npos);
    EXPECT_NE(saved.find("TerrainGrass.clumpTaper = 0.65"), std::string::npos);
    EXPECT_NE(saved.find("TerrainGrass.hueVariation = 0.7"), std::string::npos);
    EXPECT_NE(saved.find("TerrainGrass.bladeSegments = 9"), std::string::npos);
    EXPECT_NE(saved.find("TerrainGrass.randomScale = 0.42"), std::string::npos);
    EXPECT_NE(saved.find("TerrainGrass.layerIndex = 2"), std::string::npos);
    EXPECT_NE(saved.find("TerrainGrass.maskThreshold = 0.62"), std::string::npos);
    EXPECT_NE(saved.find("TerrainGrass.range = 620"), std::string::npos);
    EXPECT_NE(saved.find("TerrainGrass.densityFalloff = 3.5"), std::string::npos);
    EXPECT_NE(saved.find("TerrainGrass.placementSeed = 11.25"), std::string::npos);
    EXPECT_EQ(saved.find("TerrainGrass.windDirection ="), std::string::npos);
    EXPECT_EQ(saved.find("TerrainGrass.windGustSpeed ="), std::string::npos);
    EXPECT_EQ(saved.find("TerrainGrass.windGustScale ="), std::string::npos);
    EXPECT_NE(saved.find("TerrainGrass.windStrength = 3.5"), std::string::npos);
    EXPECT_NE(saved.find("TerrainGrass.windRestingLean = 0.2"), std::string::npos);
    EXPECT_NE(saved.find("TerrainGrass.windFlutterAmount = 0.31"), std::string::npos);
    EXPECT_NE(saved.find("TerrainGrass.windFlutterSpeed = 4.6"), std::string::npos);
    EXPECT_EQ(saved.find("TerrainGrass.windSeed ="), std::string::npos);
    EXPECT_NE(saved.find("TerrainGrass.brightness = 1.35"), std::string::npos);
    EXPECT_NE(saved.find("TerrainGrass.randomBrightness = 0.22"), std::string::npos);
    EXPECT_NE(saved.find("TerrainGrass.groundingStrength = 0.25"), std::string::npos);
    EXPECT_NE(saved.find("TerrainGrass.canopyShade = 1.5"), std::string::npos);
    EXPECT_NE(saved.find("TerrainGrass.groundDarkening = 0.55"), std::string::npos);
    EXPECT_NE(saved.find("TerrainGrass.soilColor = 4279312964"), std::string::npos);
    EXPECT_NE(saved.find("TerrainGrass.translucency = 0.65"), std::string::npos);
    EXPECT_NE(saved.find("TerrainGrass.textureGrass = true"), std::string::npos);
    EXPECT_NE(saved.find("TerrainGrass.textureCardsPerSquareMeter = 0.73"), std::string::npos);
    EXPECT_NE(saved.find("TerrainGrass.textureSize = 1.25"), std::string::npos);
    EXPECT_NE(saved.find("TerrainGrass.useSplatRootColor = false"), std::string::npos);
    EXPECT_NE(saved.find("TerrainGrass.rootColor = 4279312947"), std::string::npos);
    EXPECT_NE(saved.find("TerrainGrass.tipColor = 4287146530"), std::string::npos);
    EXPECT_NE(saved.find("TerrainGrass.backlightColor = 4293324906"), std::string::npos);
    EXPECT_NE(saved.find("TerrainGrass.albedoTexture = &{00112233-4455-6677-8899-aabbccddeeff}"), std::string::npos);
    EXPECT_NE(saved.find("TerrainGrass.alphaTexture = &{11112222-3333-4444-5555-666677778888}"), std::string::npos);
    EXPECT_NE(saved.find("TerrainGrass.normalTexture = &{99998888-7777-6666-5555-444433332222}"), std::string::npos);
    EXPECT_NE(saved.find("TerrainGrass.atlasColumns = 4"), std::string::npos);
    EXPECT_NE(saved.find("TerrainGrass.atlasRows = 3"), std::string::npos);
    EXPECT_NE(saved.find("TerrainGrass.atlasTileCount = 10"), std::string::npos);
    EXPECT_NE(saved.find("TerrainGrass.alphaCutoff = 0.41"), std::string::npos);
    EXPECT_NE(saved.find("TerrainGrass.normalStrength = 1.2"), std::string::npos);
    // The retired root-fade knobs are not emitted at all any more.
    EXPECT_EQ(saved.find("TerrainGrass.rootAlpha"), std::string::npos);

    ECS::World w2;
    const auto readResult = Scene::ReadSceneInto(w2, scenePath, Scene::SceneReadOptions{});
    ASSERT_TRUE(readResult)
        << readResult.Error->message;

    const auto loadedEntity = FindByTag(w2, "terrain");
    ASSERT_TRUE(loadedEntity.IsValid());
    const auto* loaded = w2.GetComponent<Components::Terrain>(loadedEntity);
    ASSERT_NE(loaded, nullptr);
    EXPECT_EQ(loaded->TerrainAssetGuid.ToGuid(), terrainAssetGuid);
    EXPECT_EQ(loaded->TerrainAssetType, 7u);
    EXPECT_FLOAT_EQ(loaded->MaterialTiling, 7.5f);
    const auto* loadedGrass = w2.GetComponent<Components::TerrainGrass>(loadedEntity);
    ASSERT_NE(loadedGrass, nullptr);
    EXPECT_FALSE(ECS::Entity(&w2, loadedEntity).IsEnabled<Components::TerrainGrass>());
    EXPECT_EQ(loadedGrass->RenderMode, Components::TerrainGrassRenderMode::Blend);
    EXPECT_FLOAT_EQ(loadedGrass->BladesPerSquareMeter, 1.75f);
    EXPECT_FLOAT_EQ(loadedGrass->BladeHeight, 3.25f);
    EXPECT_FLOAT_EQ(loadedGrass->BladeWidth, 0.075f);
    EXPECT_FLOAT_EQ(loadedGrass->BladeTilt, 0.4f);
    EXPECT_FLOAT_EQ(loadedGrass->BladeBend, 0.55f);
    EXPECT_FLOAT_EQ(loadedGrass->BladeTwist, 0.75f);
    EXPECT_FLOAT_EQ(loadedGrass->BladeTaperStart, 0.45f);
    EXPECT_FLOAT_EQ(loadedGrass->TuftFan, 0.9f);
    EXPECT_FLOAT_EQ(loadedGrass->ClumpSize, 2.25f);
    EXPECT_FLOAT_EQ(loadedGrass->ClumpHeightVariance, 0.55f);
    EXPECT_FLOAT_EQ(loadedGrass->ClumpAlignment, 0.8f);
    EXPECT_FLOAT_EQ(loadedGrass->ClumpTaper, 0.65f);
    EXPECT_FLOAT_EQ(loadedGrass->HueVariation, 0.7f);
    EXPECT_FLOAT_EQ(loadedGrass->RootFadeStart, 0.12f);
    EXPECT_FLOAT_EQ(loadedGrass->RootFadeEnd, 0.83f);
    EXPECT_EQ(loadedGrass->BladeSegments, 9u);
    EXPECT_FLOAT_EQ(loadedGrass->RandomScale, 0.42f);
    EXPECT_EQ(loadedGrass->LayerIndex, 2u);
    EXPECT_FLOAT_EQ(loadedGrass->MaskThreshold, 0.62f);
    EXPECT_FLOAT_EQ(loadedGrass->Range, 620.0f);
    EXPECT_FLOAT_EQ(loadedGrass->DensityFalloff, 3.5f);
    EXPECT_FLOAT_EQ(loadedGrass->PlacementSeed, 11.25f);
    EXPECT_FLOAT_EQ(loadedGrass->WindStrength, 3.5f);
    EXPECT_FLOAT_EQ(loadedGrass->WindRestingLean, 0.2f);
    EXPECT_FLOAT_EQ(loadedGrass->WindFlutterAmount, 0.31f);
    EXPECT_FLOAT_EQ(loadedGrass->WindFlutterSpeed, 4.6f);
    EXPECT_FLOAT_EQ(loadedGrass->Brightness, 1.35f);
    EXPECT_FLOAT_EQ(loadedGrass->RandomBrightness, 0.22f);
    EXPECT_FLOAT_EQ(loadedGrass->GroundingStrength, 0.25f);
    EXPECT_FLOAT_EQ(loadedGrass->GroundTintHeight, 0.7f);
    EXPECT_FLOAT_EQ(loadedGrass->LightBlendHeight, 0.86f);
    EXPECT_FLOAT_EQ(loadedGrass->CanopyShade, 1.5f);
    EXPECT_FLOAT_EQ(loadedGrass->GroundDarkening, 0.55f);
    EXPECT_EQ(loadedGrass->SoilColor, 0xFF112244u);
    EXPECT_FLOAT_EQ(loadedGrass->Translucency, 0.65f);
    EXPECT_TRUE(loadedGrass->TextureGrass);
    EXPECT_FLOAT_EQ(loadedGrass->TextureCardsPerSquareMeter, 0.73f);
    EXPECT_FLOAT_EQ(loadedGrass->TextureSize, 1.25f);
    EXPECT_FALSE(loadedGrass->UseSplatRootColor);
    EXPECT_EQ(loadedGrass->RootColor, 0xFF112233u);
    EXPECT_EQ(loadedGrass->TipColor, 0xFF88AA22u);
    EXPECT_EQ(loadedGrass->BacklightColor, 0xFFE6F06Au);
    EXPECT_EQ(loadedGrass->AlbedoTextureAssetGuid.ToGuid(), albedoGuid);
    EXPECT_EQ(loadedGrass->AlphaTextureAssetGuid.ToGuid(), alphaGuid);
    EXPECT_EQ(loadedGrass->NormalTextureAssetGuid.ToGuid(), normalGuid);
    EXPECT_EQ(loadedGrass->AtlasColumns, 4u);
    EXPECT_EQ(loadedGrass->AtlasRows, 3u);
    EXPECT_EQ(loadedGrass->AtlasTileCount, 10u);
    EXPECT_FLOAT_EQ(loadedGrass->AlphaCutoff, 0.41f);
    EXPECT_FLOAT_EQ(loadedGrass->NormalStrength, 1.2f);
}

// DebugView is a viewing mode, not authored terrain: the schema applies it (which is
// how the debug server drives the CBT visualizations, ApplyComponentViaSchema) and
// never emits it, so a scene saved with facets on reopens shading normally.
TEST(SceneIO, TerrainDebugViewAppliesWithoutSerializing)
{
    Scene::EnsureTerrainSceneSchemasRegistered();
    const Scene::ISceneComponentSchema* schema = Scene::SceneSchemaRegistry::Find("Terrain");
    ASSERT_NE(schema, nullptr);

    ECS::World w;
    const ECS::EntityHandle e = w.CreateEntity();
    ASSERT_TRUE(e.IsValid());
    Components::Terrain authored{};
    authored.SizeX = 512.0f;
    authored.TargetPixelError = 6.0f;
    w.AddComponentImmediate(e, authored);

    const Scene::SceneReadContext loadCtx{};
    std::string err;
    ASSERT_TRUE(schema->ApplyProperty(w, e, loadCtx, "debugview", "1", &err)) << err;
    const auto* applied = w.GetComponent<Components::Terrain>(e);
    ASSERT_NE(applied, nullptr);
    EXPECT_EQ(applied->DebugView, Components::TerrainDebugView::Facets);
    // The rest of the terrain is untouched by the mode switch.
    EXPECT_FLOAT_EQ(applied->SizeX, 512.0f);
    EXPECT_FLOAT_EQ(applied->TargetPixelError, 6.0f);

    ASSERT_TRUE(schema->ApplyProperty(w, e, loadCtx, "debugview", "2", &err)) << err;
    EXPECT_EQ(w.GetComponent<Components::Terrain>(e)->DebugView,
              Components::TerrainDebugView::AtlasSlots);

    // Out of range fails loudly and leaves the mode where it was — the shader reads
    // this value as its debug branch index.
    EXPECT_FALSE(schema->ApplyProperty(w, e, loadCtx, "debugview", "3", &err));
    EXPECT_EQ(w.GetComponent<Components::Terrain>(e)->DebugView,
              Components::TerrainDebugView::AtlasSlots);

    const Scene::SceneWriteContext saveCtx = Scene::SceneWriteContext::WithoutWorld();
    std::vector<std::string> lines;
    schema->Serialize(w, e, saveCtx, lines);
    ASSERT_FALSE(lines.empty());
    for (const std::string& line : lines)
        EXPECT_EQ(ToLowerAscii(line).find("debugview"), std::string::npos) << line;
}

// The atmosphere share is a share of the planet radius: above 0 and at most 1. A refused value leaves
// the authored share in place, and the message states the range.
TEST(SceneIO, TerrainAtmosphereShareRefusesZeroAndAboveOne)
{
    Scene::EnsureTerrainSceneSchemasRegistered();
    const Scene::ISceneComponentSchema* schema = Scene::SceneSchemaRegistry::Find("Terrain");
    ASSERT_NE(schema, nullptr);

    ECS::World w;
    const ECS::EntityHandle e = w.CreateEntity();
    ASSERT_TRUE(e.IsValid());
    w.AddComponentImmediate(e, Components::Terrain{});

    const Scene::SceneReadContext loadCtx{};
    std::string err;
    ASSERT_TRUE(schema->ApplyProperty(w, e, loadCtx, "atmosphereshare", "1", &err)) << err;
    EXPECT_FLOAT_EQ(w.GetComponent<Components::Terrain>(e)->AtmosphereShare, 1.0f);
    ASSERT_TRUE(schema->ApplyProperty(w, e, loadCtx, "atmosphereshare", "0.1666667", &err)) << err;

    for (const char* refused : {"0", "-0.5", "1.5", "2"})
    {
        err.clear();
        EXPECT_FALSE(schema->ApplyProperty(w, e, loadCtx, "atmosphereshare", refused, &err)) << refused;
        EXPECT_NE(err.find("at most 1"), std::string::npos) << refused << ": " << err;
        EXPECT_FLOAT_EQ(w.GetComponent<Components::Terrain>(e)->AtmosphereShare, 0.1666667f) << refused;
    }
}

// The reader refuses a height in meters at or below 0, and the message states the range. It keeps a height
// above the radius, in any line order, and TerrainECS::AtmosphereHeightMeters reads that height as the radius.
TEST(SceneIO, TerrainAtmosphereHeightRefusesZeroAndReadsAboveTheRadiusAsTheRadius)
{
    Scene::EnsureTerrainSceneSchemasRegistered();
    const Scene::ISceneComponentSchema* schema = Scene::SceneSchemaRegistry::Find("Terrain");
    ASSERT_NE(schema, nullptr);

    ECS::World w;
    const ECS::EntityHandle e = w.CreateEntity();
    ASSERT_TRUE(e.IsValid());
    Components::Terrain spherical{};
    spherical.Domain = Components::TerrainDomain::Spherical;
    spherical.AtmosphereMode = Components::TerrainAtmosphereMode::HeightMeters;
    w.AddComponentImmediate(e, spherical);

    const Scene::SceneReadContext loadCtx{};
    std::string err;
    ASSERT_TRUE(schema->ApplyProperty(w, e, loadCtx, "planetradius", "2000", &err)) << err;
    ASSERT_TRUE(schema->ApplyProperty(w, e, loadCtx, "atmosphereheight", "60", &err)) << err;

    for (const char* refused : {"0", "-5"})
    {
        err.clear();
        EXPECT_FALSE(schema->ApplyProperty(w, e, loadCtx, "atmosphereheight", refused, &err)) << refused;
        EXPECT_NE(err.find("above 0"), std::string::npos) << refused << ": " << err;
        EXPECT_FLOAT_EQ(w.GetComponent<Components::Terrain>(e)->AtmosphereHeight, 60.0f) << refused;
    }

    for (const char* aboveTheRadius : {"2000.5", "1e9"})
    {
        err.clear();
        EXPECT_TRUE(schema->ApplyProperty(w, e, loadCtx, "atmosphereheight", aboveTheRadius, &err))
            << aboveTheRadius << ": " << err;
        EXPECT_FLOAT_EQ(TerrainECS::AtmosphereHeightMeters(*w.GetComponent<Components::Terrain>(e), nullptr), 2000.0f)
            << aboveTheRadius;
    }

    // The height line before the radius line: the height is checked against no radius.
    ASSERT_TRUE(schema->ApplyProperty(w, e, loadCtx, "atmosphereheight", "67000", &err)) << err;
    ASSERT_TRUE(schema->ApplyProperty(w, e, loadCtx, "planetradius", "600000", &err)) << err;
    EXPECT_FLOAT_EQ(TerrainECS::AtmosphereHeightMeters(*w.GetComponent<Components::Terrain>(e), nullptr), 67000.0f);
}

namespace
{

// The lines TerrainSchema writes for `terrain`, and a fresh terrain with those lines applied.
std::vector<std::string> SerializeTerrainLines(const Components::Terrain& terrain)
{
    const Scene::ISceneComponentSchema* schema = Scene::SceneSchemaRegistry::Find("Terrain");
    ECS::World w;
    const ECS::EntityHandle e = w.CreateEntity();
    w.AddComponentImmediate(e, terrain);
    std::vector<std::string> lines;
    schema->Serialize(w, e, Scene::SceneWriteContext::WithoutWorld(), lines);
    return lines;
}

Components::Terrain ApplyTerrainLines(const std::vector<std::string>& lines)
{
    const Scene::ISceneComponentSchema* schema = Scene::SceneSchemaRegistry::Find("Terrain");
    ECS::World w;
    const ECS::EntityHandle e = w.CreateEntity();
    w.AddComponentImmediate(e, Components::Terrain{});
    const std::string prefix = "Terrain.";
    for (const std::string& line : lines)
    {
        const size_t equals = line.find(" = ");
        if (line.rfind(prefix, 0) != 0 || equals == std::string::npos)
            continue;
        const std::string property = ToLowerAscii(line.substr(prefix.size(), equals - prefix.size()));
        std::string err;
        EXPECT_TRUE(schema->ApplyProperty(w, e, Scene::SceneReadContext{}, property, line.substr(equals + 3), &err))
            << line << ": " << err;
    }
    return *w.GetComponent<Components::Terrain>(e);
}

size_t CountLinesWith(const std::vector<std::string>& lines, const std::string& text)
{
    return static_cast<size_t>(
        std::count_if(lines.begin(), lines.end(), [&text](const std::string& line) { return line.find(text) != std::string::npos; }));
}

} // namespace

// Each atmosphere mode round-trips with the value in its own unit. Auto writes neither the mode nor a value.
TEST(SceneIO, TerrainAtmosphereModeRoundTripsWithTheValueInItsUnit)
{
    Scene::EnsureTerrainSceneSchemasRegistered();
    Components::Terrain planet{};
    planet.Domain = Components::TerrainDomain::Spherical;
    planet.PlanetRadius = 2000.0f;

    planet.AtmosphereMode = Components::TerrainAtmosphereMode::Auto;
    std::vector<std::string> lines = SerializeTerrainLines(planet);
    EXPECT_EQ(CountLinesWith(lines, "atmosphere"), 0u);
    EXPECT_EQ(ApplyTerrainLines(lines).AtmosphereMode, Components::TerrainAtmosphereMode::Auto);

    planet.AtmosphereMode = Components::TerrainAtmosphereMode::ShareOfRadius;
    planet.AtmosphereShare = 0.25f;
    lines = SerializeTerrainLines(planet);
    EXPECT_EQ(CountLinesWith(lines, "Terrain.atmosphereMode = 1"), 1u);
    EXPECT_EQ(CountLinesWith(lines, "Terrain.atmosphereShare = 0.25"), 1u);
    EXPECT_EQ(CountLinesWith(lines, "atmosphereHeight"), 0u);
    Components::Terrain read = ApplyTerrainLines(lines);
    EXPECT_EQ(read.AtmosphereMode, Components::TerrainAtmosphereMode::ShareOfRadius);
    EXPECT_FLOAT_EQ(read.AtmosphereShare, 0.25f);

    // Earth's share is written too: the mode says the share is authored.
    planet.AtmosphereShare = Rendering::SkyPlanet::kEarthAtmosphereShare;
    EXPECT_EQ(CountLinesWith(SerializeTerrainLines(planet), "Terrain.atmosphereShare"), 1u);

    planet.AtmosphereMode = Components::TerrainAtmosphereMode::HeightMeters;
    planet.AtmosphereHeight = 60.0f;
    lines = SerializeTerrainLines(planet);
    EXPECT_EQ(CountLinesWith(lines, "Terrain.atmosphereMode = 2"), 1u);
    EXPECT_EQ(CountLinesWith(lines, "Terrain.atmosphereHeight = 60"), 1u);
    EXPECT_EQ(CountLinesWith(lines, "atmosphereShare"), 0u);
    read = ApplyTerrainLines(lines);
    EXPECT_EQ(read.AtmosphereMode, Components::TerrainAtmosphereMode::HeightMeters);
    EXPECT_FLOAT_EQ(read.AtmosphereHeight, 60.0f);
}

// Each Detail Behind Camera value round-trips; the default writes no line.
TEST(SceneIO, TerrainBehindCameraDetailRoundTrips)
{
    Scene::EnsureTerrainSceneSchemasRegistered();
    Components::Terrain terrain{};
    EXPECT_EQ(CountLinesWith(SerializeTerrainLines(terrain), "behindCameraDetail"), 0u);
    EXPECT_EQ(ApplyTerrainLines(SerializeTerrainLines(terrain)).BehindCameraDetail,
              Components::TerrainBehindCameraDetail::ReleaseWhenNeeded);
    for (Components::TerrainBehindCameraDetail detail :
         {Components::TerrainBehindCameraDetail::AlwaysKeep, Components::TerrainBehindCameraDetail::AlwaysRelease})
    {
        terrain.BehindCameraDetail = detail;
        const std::vector<std::string> lines = SerializeTerrainLines(terrain);
        EXPECT_EQ(CountLinesWith(lines, "Terrain.behindCameraDetail = "), 1u);
        EXPECT_EQ(ApplyTerrainLines(lines).BehindCameraDetail, detail);
    }
}

// A planet without a mode line reads as Auto, the default, even when it has a share line.
TEST(SceneIO, TerrainWithoutAnAtmosphereModeReadsAsAuto)
{
    Scene::EnsureTerrainSceneSchemasRegistered();
    const Components::Terrain read = ApplyTerrainLines(
        {"Terrain.domain = 1", "Terrain.planetRadius = 2000", "Terrain.atmosphereShare = 0.25"});
    EXPECT_EQ(read.AtmosphereMode, Components::TerrainAtmosphereMode::Auto);
    EXPECT_FLOAT_EQ(read.AtmosphereShare, 0.25f);
}

// The mode is one of three, and the height in meters is above 0. A refused value states the fix.
TEST(SceneIO, TerrainAtmosphereModeAndHeightRefuseValuesOutOfRange)
{
    Scene::EnsureTerrainSceneSchemasRegistered();
    const Scene::ISceneComponentSchema* schema = Scene::SceneSchemaRegistry::Find("Terrain");
    ASSERT_NE(schema, nullptr);
    ECS::World w;
    const ECS::EntityHandle e = w.CreateEntity();
    w.AddComponentImmediate(e, Components::Terrain{});
    const Scene::SceneReadContext loadCtx{};
    std::string err;
    EXPECT_FALSE(schema->ApplyProperty(w, e, loadCtx, "atmospheremode", "3", &err));
    EXPECT_NE(err.find("2 (height in meters)"), std::string::npos) << err;
    for (const char* refused : {"0", "-60"})
    {
        err.clear();
        EXPECT_FALSE(schema->ApplyProperty(w, e, loadCtx, "atmosphereheight", refused, &err)) << refused;
        EXPECT_NE(err.find("above 0"), std::string::npos) << refused << ": " << err;
    }
    EXPECT_EQ(w.GetComponent<Components::Terrain>(e)->AtmosphereMode, Components::TerrainAtmosphereMode::Auto);
}

// The planet radius is above 0. A refused value states the fix and leaves the radius as it was.
TEST(SceneIO, TerrainPlanetRadiusRefusesZeroAndBelow)
{
    Scene::EnsureTerrainSceneSchemasRegistered();
    const Scene::ISceneComponentSchema* schema = Scene::SceneSchemaRegistry::Find("Terrain");
    ASSERT_NE(schema, nullptr);
    ECS::World w;
    const ECS::EntityHandle e = w.CreateEntity();
    w.AddComponentImmediate(e, Components::Terrain{});
    const float32 radiusBefore = w.GetComponent<Components::Terrain>(e)->PlanetRadius;
    const Scene::SceneReadContext loadCtx{};
    for (const char* refused : {"0", "-2000"})
    {
        std::string err;
        EXPECT_FALSE(schema->ApplyProperty(w, e, loadCtx, "planetradius", refused, &err)) << refused;
        EXPECT_NE(err.find("above 0"), std::string::npos) << refused << ": " << err;
    }
    EXPECT_FLOAT_EQ(w.GetComponent<Components::Terrain>(e)->PlanetRadius, radiusBefore);
}

// The authored water surface height round-trips through TerrainSchema, and an unset one leaves
// no line behind: the sentinel is the lowest float, which the formatter would not reproduce.
TEST(SceneIO, SaveThenLoad_RoundTripTerrainSeaLevel)
{
    Scene::EnsureTerrainSceneSchemasRegistered();

    auto roundTrip = [](const char* fileName, float seaLevel, std::string& outSaved) {
        const auto scenePath = MakeTempPath(fileName);
        ECS::World w1;
        const ECS::EntityHandle e = w1.CreateEntity();
        w1.AddComponentImmediate(e, Components::MakeSceneEntityTag("isle"));
        Components::Terrain terrain{};
        terrain.SeaLevel = seaLevel;
        w1.AddComponentImmediate(e, terrain);
        EXPECT_TRUE(Scene::WriteSceneFile(w1, scenePath, Scene::SceneWriteOptions{}));
        EXPECT_TRUE(ReadFile(scenePath, outSaved));

        ECS::World w2;
        const auto readResult = Scene::ReadSceneInto(w2, scenePath, Scene::SceneReadOptions{});
        EXPECT_TRUE(readResult)
            << readResult.Error->message;
        const auto* loaded = w2.GetComponent<Components::Terrain>(FindByTag(w2, "isle"));
        return loaded ? loaded->SeaLevel : std::numeric_limits<float>::quiet_NaN();
    };

    std::string saved;
    EXPECT_FLOAT_EQ(roundTrip("terrain_sea_level_set.scene", 3.0f, saved), 3.0f);
    EXPECT_NE(saved.find("Terrain.seaLevel = 3"), std::string::npos);

    EXPECT_EQ(roundTrip("terrain_sea_level_unset.scene", Components::kNoTerrainSeaLevel, saved),
              Components::kNoTerrainSeaLevel);
    EXPECT_EQ(saved.find("Terrain.seaLevel"), std::string::npos);
}

// A Function base keeps its height function's name and its seed, the top bit of the seed included.
TEST(SceneIO, SaveThenLoad_RoundTripTerrainHeightFunctionAndSeed)
{
    const auto scenePath = MakeTempPath("terrain_height_function.scene");
    ECS::World w1;
    const ECS::EntityHandle e = w1.CreateEntity();
    w1.AddComponentImmediate(e, Components::MakeSceneEntityTag("isle"));
    w1.AddComponentImmediate(e, MakeName("isle"));
    Components::Terrain terrain{};
    terrain.BaseSource = Components::TerrainBaseSource::Function;
    std::ranges::copy(std::string_view("Islands"), terrain.HeightFunction);
    terrain.BaseSeed = 0x8000000000000042ull;
    w1.AddComponentImmediate(e, terrain);
    ASSERT_TRUE(Scene::WriteSceneFile(w1, scenePath, Scene::SceneWriteOptions{}));
    std::string saved;
    ASSERT_TRUE(ReadFile(scenePath, saved));
    EXPECT_NE(saved.find("Terrain.heightFunction = \"Islands\""), std::string::npos);

    ECS::World w2;
    const auto readResult = Scene::ReadSceneInto(w2, scenePath, Scene::SceneReadOptions{});
    ASSERT_TRUE(readResult) << readResult.Error->message;
    const auto* loaded = w2.GetComponent<Components::Terrain>(FindByTag(w2, "isle"));
    ASSERT_NE(loaded, nullptr);
    EXPECT_EQ(loaded->BaseSource, Components::TerrainBaseSource::Function);
    EXPECT_STREQ(loaded->HeightFunction, "Islands");
    EXPECT_EQ(loaded->BaseSeed, 0x8000000000000042ull);

    ASSERT_TRUE(Scene::WriteSceneFile(w2, scenePath, Scene::SceneWriteOptions{}));
    std::string resaved;
    ASSERT_TRUE(ReadFile(scenePath, resaved));
    EXPECT_EQ(resaved, saved);
}

// A Global volume with a Generated noise effect keeps its mode and preset.
TEST(SceneIO, SaveThenLoad_RoundTripGeneratedNoiseVolume)
{
    const auto scenePath = MakeTempPath("terrain_generated_noise.scene");
    ECS::World w1;
    const ECS::EntityHandle entity = w1.CreateEntity();
    w1.AddComponentImmediate(entity, Components::MakeSceneEntityTag("nz"));
    w1.AddComponentImmediate(entity, MakeName("Terrain Noise"));
    Components::TerrainModifierVolume volume{};
    volume.Shape = Components::TerrainVolumeShape::Global;
    w1.AddComponentImmediate(entity, volume);
    Components::TerrainNoiseEffect noise{};
    noise.Mode = Components::TerrainNoiseMode::Generated;
    noise.Preset = Components::TerrainNoisePreset::Rugged;
    w1.AddComponentImmediate(entity, noise);
    ASSERT_TRUE(Scene::WriteSceneFile(w1, scenePath, Scene::SceneWriteOptions{}));
    std::string saved;
    ASSERT_TRUE(ReadFile(scenePath, saved));
    EXPECT_NE(saved.find("TerrainNoiseEffect.mode = 1"), std::string::npos);
    EXPECT_NE(saved.find("TerrainNoiseEffect.preset = 2"), std::string::npos);

    ECS::World w2;
    const auto readResult = Scene::ReadSceneInto(w2, scenePath, Scene::SceneReadOptions{});
    ASSERT_TRUE(readResult) << readResult.Error->message;
    EXPECT_TRUE(readResult.Degradation.skips.empty());
    const ECS::EntityHandle loadedEntity = FindByTag(w2, "nz");
    const auto* loadedVolume = w2.GetComponent<Components::TerrainModifierVolume>(loadedEntity);
    ASSERT_NE(loadedVolume, nullptr);
    EXPECT_EQ(loadedVolume->Shape, Components::TerrainVolumeShape::Global);
    const auto* loaded = w2.GetComponent<Components::TerrainNoiseEffect>(loadedEntity);
    ASSERT_NE(loaded, nullptr);
    EXPECT_EQ(loaded->Mode, Components::TerrainNoiseMode::Generated);
    EXPECT_EQ(loaded->Preset, Components::TerrainNoisePreset::Rugged);
}

// A base source outside the valid kinds is refused: the load report names them, and the terrain loads
// with a Flat base.
TEST(SceneIO, Load_BaseSourceOutOfRangeIsRefusedWithTheValidKinds)
{
    const auto scenePath = MakeTempPath("terrain_base_source_out_of_range.scene");
    ASSERT_TRUE(WriteFile(scenePath, "[scene name=\"OutOfRange\" version=1]\n"
                                     "\n"
                                     "[entity id=\"isle\"]\n"
                                     "Terrain.sizeX = 512\n"
                                     "Terrain.baseSource = 0\n"));

    ECS::World world;
    const auto readResult = Scene::ReadSceneInto(world, scenePath, Scene::SceneReadOptions{});
    ASSERT_TRUE(readResult) << readResult.Error->message;
    const Scene::SceneDegradation& degradation = readResult.Degradation;
    ASSERT_EQ(degradation.skips.size(), 1u);
    EXPECT_EQ(degradation.skips[0].field, "baseSource");
    EXPECT_NE(degradation.skips[0].message.find("baseSource must be 1 (Heightmap), 2 (Flat) or 3 (Function)"),
              std::string::npos)
        << degradation.skips[0].message;
    const auto* loaded = world.GetComponent<Components::Terrain>(FindByTag(world, "isle"));
    ASSERT_NE(loaded, nullptr);
    EXPECT_EQ(loaded->BaseSource, Components::TerrainBaseSource::Flat);
}

// A Generated noise preset past the last enumerator is refused: the load report names the field.
TEST(SceneIO, Load_GeneratedNoisePresetOutOfRangeIsRefused)
{
    const auto scenePath = MakeTempPath("terrain_noise_preset_out_of_range.scene");
    ASSERT_TRUE(WriteFile(scenePath, "[scene name=\"Preset\" version=1]\n"
                                     "\n"
                                     "[entity id=\"noise\"]\n"
                                     "TerrainModifierVolume.shape = 4\n"
                                     "TerrainNoiseEffect.mode = 1\n"
                                     "TerrainNoiseEffect.preset = 3\n"));

    ECS::World world;
    const auto readResult = Scene::ReadSceneInto(world, scenePath, Scene::SceneReadOptions{});
    ASSERT_TRUE(readResult) << readResult.Error->message;
    const Scene::SceneDegradation& degradation = readResult.Degradation;
    ASSERT_EQ(degradation.skips.size(), 1u);
    EXPECT_EQ(degradation.skips[0].field, "preset");
    EXPECT_NE(degradation.skips[0].message.find("preset must be 0 (Rolling), 1 (Smooth) or 2 (Rugged)"),
              std::string::npos)
        << degradation.skips[0].message;
    const auto* loaded = world.GetComponent<Components::TerrainNoiseEffect>(FindByTag(world, "noise"));
    ASSERT_NE(loaded, nullptr);
    EXPECT_EQ(loaded->Preset, Components::TerrainNoisePreset::Rolling);
}

// A height function name that does not fit the field is refused, never truncated: the load report
// names the field, the line and the limit.
TEST(SceneIO, Load_TerrainHeightFunctionNameTooLongIsRefused)
{
    const auto scenePath = MakeTempPath("terrain_height_function_too_long.scene");
    const std::string name(Components::kTerrainHeightFunctionNameCapacity, 'a');
    ASSERT_TRUE(WriteFile(scenePath, "[scene name=\"Long\" version=1]\n"
                                     "\n"
                                     "[entity id=\"isle\"]\n"
                                     "Terrain.baseSource = 3\n"
                                     "Terrain.heightFunction = \"" +
                                         name + "\"\n"));

    ECS::World world;
    const auto readResult = Scene::ReadSceneInto(world, scenePath, Scene::SceneReadOptions{});
    ASSERT_TRUE(readResult) << readResult.Error->message;
    const Scene::SceneDegradation& degradation = readResult.Degradation;
    ASSERT_EQ(degradation.skips.size(), 1u);
    EXPECT_EQ(degradation.skips[0].component, "Terrain");
    EXPECT_EQ(degradation.skips[0].field, "heightFunction");
    EXPECT_EQ(degradation.skips[0].line, 5);
    EXPECT_NE(degradation.skips[0].message.find("heightFunction must be a name of at most 63 characters"),
              std::string::npos)
        << degradation.skips[0].message;
    const auto* loaded = world.GetComponent<Components::Terrain>(FindByTag(world, "isle"));
    ASSERT_NE(loaded, nullptr);
    EXPECT_STREQ(loaded->HeightFunction, "");
}

// The planet/domain fields round-trip through TerrainSchema; the base relief round-trips
// through its own TerrainPlanetReliefSchema block (relief-unification slice).
TEST(SceneIO, SaveThenLoad_RoundTripPlanetTerrainFields)
{
    const auto scenePath = MakeTempPath("terrain_planet_roundtrip.scene");
    Scene::EnsureTerrainSceneSchemasRegistered();

    ECS::World w1;
    const ECS::EntityHandle e = w1.CreateEntity();
    ASSERT_TRUE(e.IsValid());
    w1.AddComponentImmediate(e, Components::MakeSceneEntityTag("planet"));

    Components::Terrain terrain{};
    terrain.Domain = Components::TerrainDomain::Spherical;
    terrain.PlanetRadius = 5000.0f;
    terrain.TargetPixelError = 6.0f;
    w1.AddComponentImmediate(e, terrain);

    Components::TerrainPlanetRelief relief{};
    relief.Amplitude = 125.0f;
    relief.Frequency = 8.0f;
    relief.Octaves = 4u;
    w1.AddComponentImmediate(e, relief);

    ASSERT_TRUE(Scene::WriteSceneFile(w1, scenePath, Scene::SceneWriteOptions{}));

    std::string saved;
    ASSERT_TRUE(ReadFile(scenePath, saved));
    EXPECT_NE(saved.find("Terrain.domain = 1"), std::string::npos);
    EXPECT_NE(saved.find("Terrain.planetRadius = 5000"), std::string::npos);
    EXPECT_NE(saved.find("Terrain.targetPixelError = 6"), std::string::npos);
    // Relief now serializes as its own component block, NOT as Terrain fields.
    EXPECT_EQ(saved.find("Terrain.planetRelief"), std::string::npos);
    EXPECT_NE(saved.find("TerrainPlanetRelief.amplitude = 125"), std::string::npos);
    EXPECT_NE(saved.find("TerrainPlanetRelief.frequency = 8"), std::string::npos);
    EXPECT_NE(saved.find("TerrainPlanetRelief.octaves = 4"), std::string::npos);
    // Retired fields must not be emitted anymore.
    EXPECT_EQ(saved.find("Terrain.patchGridSize"), std::string::npos);
    EXPECT_EQ(saved.find("Terrain.lodRangeScale"), std::string::npos);

    ECS::World w2;
    const auto readResult = Scene::ReadSceneInto(w2, scenePath, Scene::SceneReadOptions{});
    ASSERT_TRUE(readResult)
        << readResult.Error->message;

    const auto loadedEntity = FindByTag(w2, "planet");
    ASSERT_TRUE(loadedEntity.IsValid());
    const auto* loaded = w2.GetComponent<Components::Terrain>(loadedEntity);
    ASSERT_NE(loaded, nullptr);
    EXPECT_EQ(loaded->Domain, Components::TerrainDomain::Spherical);
    EXPECT_FLOAT_EQ(loaded->PlanetRadius, 5000.0f);
    EXPECT_FLOAT_EQ(loaded->TargetPixelError, 6.0f);

    const auto* loadedRelief = w2.GetComponent<Components::TerrainPlanetRelief>(loadedEntity);
    ASSERT_NE(loadedRelief, nullptr);
    EXPECT_FLOAT_EQ(loadedRelief->Amplitude, 125.0f);
    EXPECT_FLOAT_EQ(loadedRelief->Frequency, 8.0f);
    EXPECT_EQ(loadedRelief->Octaves, 4u);
}

// A planar terrain omits the planet block; the domain still round-trips as 0.
TEST(SceneIO, SaveThenLoad_PlanarTerrainOmitsPlanetBlock)
{
    const auto scenePath = MakeTempPath("terrain_planar_roundtrip.scene");
    Scene::EnsureTerrainSceneSchemasRegistered();

    ECS::World w1;
    const ECS::EntityHandle e = w1.CreateEntity();
    ASSERT_TRUE(e.IsValid());
    w1.AddComponentImmediate(e, Components::MakeSceneEntityTag("flat"));
    Components::Terrain terrain{}; // default: planar
    terrain.SizeX = 512.0f;
    w1.AddComponentImmediate(e, terrain);

    ASSERT_TRUE(Scene::WriteSceneFile(w1, scenePath, Scene::SceneWriteOptions{}));
    std::string saved;
    ASSERT_TRUE(ReadFile(scenePath, saved));
    EXPECT_NE(saved.find("Terrain.domain = 0"), std::string::npos);
    EXPECT_EQ(saved.find("Terrain.planetRadius"), std::string::npos);

    ECS::World w2;
    const auto readResult = Scene::ReadSceneInto(w2, scenePath, Scene::SceneReadOptions{});
    ASSERT_TRUE(readResult)
        << readResult.Error->message;
    const auto* loaded = w2.GetComponent<Components::Terrain>(FindByTag(w2, "flat"));
    ASSERT_NE(loaded, nullptr);
    EXPECT_EQ(loaded->Domain, Components::TerrainDomain::Planar);
}

// A key the TerrainGrass component does not have is a load-report row like any unknown field, and
// the scene loads with the fields it has. A save drops the line.
TEST(SceneIO, Load_TerrainGrassKeysTheComponentDoesNotHaveAreUnknownFieldRows)
{
    Scene::EnsureTerrainGrassSceneSchemasRegistered();
    const auto scenePath = MakeTempPath("terrain_grass_retired_keys.scene");
    const std::string src =
        "[scene name=\"RetiredGrass\" version=1]\n"
        "\n"
        "[entity id=\"grass\"]\n"
        "TerrainGrass.enabled = true\n"
        "TerrainGrass.density = 0.5\n"
        "TerrainGrass.rootAlpha = 0.9\n"
        "TerrainGrass.rootContactAo = 0.5\n"
        "TerrainGrass.randomColor = 4286225971\n"
        "TerrainGrass.shadowStrength = 0.25\n"
        "TerrainGrass.clumpGather = 0.25\n"
        "TerrainGrass.bladeHeight = 3.5\n";

    ECS::World w;
    const Scene::SceneDegradation report = LoadSceneTextWithReport(w, scenePath, src);
    ExpectOnlyUnknownFieldRows(report, scenePath, "grass", "TerrainGrass",
                               {{"density", 5}, {"rootAlpha", 6}, {"rootContactAo", 7}, {"randomColor", 8},
                                {"shadowStrength", 9}, {"clumpGather", 10}});

    const auto* grass = w.GetComponent<Components::TerrainGrass>(FindByTag(w, "grass"));
    ASSERT_NE(grass, nullptr);
    EXPECT_FLOAT_EQ(grass->BladeHeight, 3.5f);

    const auto resavedPath = MakeTempPath("terrain_grass_retired_keys_resaved.scene");
    ASSERT_TRUE(Scene::WriteSceneFile(w, resavedPath, Scene::SceneWriteOptions{}));
    std::string resaved;
    ASSERT_TRUE(ReadFile(resavedPath, resaved));
    for (const char* key : {"density =", "rootAlpha", "rootContactAo", "randomColor", "shadowStrength", "clumpGather"})
        EXPECT_EQ(resaved.find(std::string("TerrainGrass.") + key), std::string::npos) << key;
}

// Each field the physical blade replaced is a load-report row like any unknown field, the fields
// TerrainGrass has still land, and a save does not carry the deleted lines on.
TEST(SceneIO, Load_DeletedTerrainGrassFieldsAreUnknownFieldRows)
{
    Scene::EnsureTerrainGrassSceneSchemasRegistered();
    const auto scenePath = MakeTempPath("terrain_grass_deleted_fields.scene");
    const std::string src =
        "[scene name=\"DeletedGrassFields\" version=1]\n"
        "\n"
        "[entity id=\"deletedfields\"]\n"
        "TerrainGrass.enabled = true\n"
        "TerrainGrass.bladeTilt = 0.3\n"
        "TerrainGrass.maxWidthRatio = 0.5\n"
        "TerrainGrass.rootShade = 0.5\n"
        "TerrainGrass.bladeNormalForm = 0.5\n"
        "TerrainGrass.bladeScatterGain = 0.5\n";

    ECS::World w;
    const Scene::SceneDegradation report = LoadSceneTextWithReport(w, scenePath, src);
    ExpectOnlyUnknownFieldRows(report, scenePath, "deletedfields", "TerrainGrass",
                               {{"maxWidthRatio", 6}, {"rootShade", 7}, {"bladeNormalForm", 8},
                                {"bladeScatterGain", 9}});

    const auto* grass = w.GetComponent<Components::TerrainGrass>(FindByTag(w, "deletedfields"));
    ASSERT_NE(grass, nullptr);
    EXPECT_FLOAT_EQ(grass->BladeTilt, 0.3f);

    const auto resavedPath = MakeTempPath("terrain_grass_deleted_fields_resaved.scene");
    ASSERT_TRUE(Scene::WriteSceneFile(w, resavedPath, Scene::SceneWriteOptions{}));
    std::string resaved;
    ASSERT_TRUE(ReadFile(resavedPath, resaved));
    for (const char* key : {"maxWidthRatio", "rootShade", "bladeNormalForm", "bladeScatterGain"})
        EXPECT_EQ(resaved.find(std::string("TerrainGrass.") + key), std::string::npos) << key;
}

// Root Color is Auto unless a scene authors it: an Auto root is Tip Color in shade (0.4 of its
// luminance in linear light, after the surface's sRGB decode), so a blade darkens toward the ground
// whatever tip a scene sets. An authored root is kept as authored, and Auto survives a save and a load.
TEST(SceneIO, TerrainGrassRootColorIsAutoUnlessAuthoredAndRoundTrips)
{
    const auto scenePath = MakeTempPath("terrain_grass_root_color.scene");
    Scene::EnsureTerrainSceneSchemasRegistered();
    Scene::EnsureTerrainGrassSceneSchemasRegistered();

    // Lakeside's tip, (52, 78, 25), with no root authored; and the same tip with a root authored.
    const std::string src =
        "[scene name=\"RootColor\" version=1]\n"
        "\n"
        "[entity id=\"autoroot\"]\n"
        "TerrainGrass.enabled = true\n"
        "TerrainGrass.tipColor = 4281617945\n"
        "\n"
        "[entity id=\"authoredroot\"]\n"
        "TerrainGrass.enabled = true\n"
        "TerrainGrass.tipColor = 4281617945\n"
        "TerrainGrass.rootColor = 4280497938\n";
    ASSERT_TRUE(WriteFile(scenePath, src));

    ECS::World w;
    const auto readResult = Scene::ReadSceneInto(w, scenePath, Scene::SceneReadOptions{});
    ASSERT_TRUE(readResult)
        << readResult.Error->message;
    const auto* autoGrass = w.GetComponent<Components::TerrainGrass>(FindByTag(w, "autoroot"));
    const auto* authoredGrass = w.GetComponent<Components::TerrainGrass>(FindByTag(w, "authoredroot"));
    ASSERT_NE(autoGrass, nullptr);
    ASSERT_NE(authoredGrass, nullptr);

    EXPECT_EQ(autoGrass->RootColor, Components::kTerrainGrassAutoRootColor);
    // (52, 78, 25) decoded, x 0.4 in linear light, encoded and rounded: (31, 49, 13).
    EXPECT_EQ(Components::TerrainGrassResolvedRootColor(*autoGrass), 0xFF1F310Du);
    EXPECT_EQ(Components::TerrainGrassResolvedRootColor(*authoredGrass), 0xFF233712u);
    // The default component is Auto too, and its root is darker than its tip on every channel.
    const Components::TerrainGrass defaults{};
    const uint32 root = Components::TerrainGrassResolvedRootColor(defaults);
    for (uint32 shift = 0u; shift <= 16u; shift += 8u)
        EXPECT_LT((root >> shift) & 0xFFu, (defaults.TipColor >> shift) & 0xFFu) << "channel " << shift;

    const auto resavedPath = MakeTempPath("terrain_grass_root_color_resaved.scene");
    ASSERT_TRUE(Scene::WriteSceneFile(w, resavedPath, Scene::SceneWriteOptions{}));
    ECS::World reloaded;
    const auto readResult2 = Scene::ReadSceneInto(reloaded, resavedPath, Scene::SceneReadOptions{});
    ASSERT_TRUE(readResult2)
        << readResult2.Error->message;
    const auto* autoAgain = reloaded.GetComponent<Components::TerrainGrass>(FindByTag(reloaded, "autoroot"));
    const auto* authoredAgain = reloaded.GetComponent<Components::TerrainGrass>(FindByTag(reloaded, "authoredroot"));
    ASSERT_NE(autoAgain, nullptr);
    ASSERT_NE(authoredAgain, nullptr);
    EXPECT_EQ(autoAgain->RootColor, Components::kTerrainGrassAutoRootColor) << "Auto did not survive a save";
    EXPECT_EQ(authoredAgain->RootColor, 0xFF233712u);
}

// The grass preset is a scene field like any other: the name a scene writes loads back, and the
// dials it set travel with it. A scene may write the name or the number.
TEST(SceneIO, TerrainGrassPresetRoundTripsThroughTheScene)
{
    const auto scenePath = MakeTempPath("terrain_grass_preset.scene");
    const std::string src =
        "[scene name=\"GrassPreset\" version=1]\n"
        "\n"
        "[entity id=\"steppe\"]\n"
        "TerrainGrass.enabled = true\n"
        "TerrainGrass.preset = steppe\n"
        "\n"
        "[entity id=\"lawn\"]\n"
        "TerrainGrass.enabled = true\n"
        "TerrainGrass.preset = 2\n"
        "\n"
        "[entity id=\"stylized\"]\n"
        "TerrainGrass.enabled = true\n"
        "TerrainGrass.preset = stylized\n";
    ASSERT_TRUE(WriteFile(scenePath, src));

    ECS::World w;
    const auto readResult = Scene::ReadSceneInto(w, scenePath, Scene::SceneReadOptions{});
    ASSERT_TRUE(readResult)
        << readResult.Error->message;
    auto* lawn = w.GetComponentForWrite<Components::TerrainGrass>(FindByTag(w, "lawn"));
    ASSERT_NE(lawn, nullptr);
    EXPECT_EQ(lawn->Preset, Components::TerrainGrassPreset::Lawn);
    TerrainGrass::ApplyTerrainGrassPreset(*lawn, Components::TerrainGrassPreset::Lawn);
    const Components::TerrainGrass picked = *lawn;

    const auto resavedPath = MakeTempPath("terrain_grass_preset_resaved.scene");
    ASSERT_TRUE(Scene::WriteSceneFile(w, resavedPath, Scene::SceneWriteOptions{}));
    std::string saved;
    ASSERT_TRUE(ReadFile(resavedPath, saved));
    EXPECT_NE(saved.find("TerrainGrass.preset = Lawn"), std::string::npos);
    EXPECT_NE(saved.find("TerrainGrass.preset = Steppe"), std::string::npos);
    EXPECT_NE(saved.find("TerrainGrass.preset = Stylized"), std::string::npos);

    ECS::World reloaded;
    const auto readResult2 = Scene::ReadSceneInto(reloaded, resavedPath, Scene::SceneReadOptions{});
    ASSERT_TRUE(readResult2)
        << readResult2.Error->message;
    const auto* lawnAgain = reloaded.GetComponent<Components::TerrainGrass>(FindByTag(reloaded, "lawn"));
    const auto* steppeAgain = reloaded.GetComponent<Components::TerrainGrass>(FindByTag(reloaded, "steppe"));
    ASSERT_NE(lawnAgain, nullptr);
    ASSERT_NE(steppeAgain, nullptr);
    EXPECT_EQ(lawnAgain->Preset, Components::TerrainGrassPreset::Lawn);
    EXPECT_EQ(steppeAgain->Preset, Components::TerrainGrassPreset::Steppe);
    const auto* stylizedAgain = reloaded.GetComponent<Components::TerrainGrass>(FindByTag(reloaded, "stylized"));
    ASSERT_NE(stylizedAgain, nullptr);
    EXPECT_EQ(stylizedAgain->Preset, Components::TerrainGrassPreset::Stylized);
    EXPECT_EQ(lawnAgain->TipColor, picked.TipColor);
    EXPECT_FLOAT_EQ(lawnAgain->BladesPerSquareMeter, picked.BladesPerSquareMeter);
    EXPECT_FLOAT_EQ(lawnAgain->BladeHeight, picked.BladeHeight);
    EXPECT_FLOAT_EQ(lawnAgain->BladeWidth, picked.BladeWidth);
    EXPECT_FLOAT_EQ(lawnAgain->BladeTilt, picked.BladeTilt);
}

using TestLog::CountLinesContaining;
using TestLog::FirstLineContaining;
using TestLog::ScopedEngineLogCapture;

// A key the Terrain component does not have is a load-report row like any unknown field, and the
// terrain loads with the fields it has.
TEST(SceneIO, Load_TerrainKeysTheComponentDoesNotHaveAreUnknownFieldRows)
{
    Scene::EnsureTerrainSceneSchemasRegistered();
    const auto scenePath = MakeTempPath("terrain_retired_keys.scene");
    const std::string src =
        "[scene name=\"RetiredTerrain\" version=1]\n"
        "\n"
        "[entity id=\"terrain\"]\n"
        "Terrain.enabled = true\n"
        "Terrain.sizeX = 512\n"
        "Terrain.patchGridSize = 128\n"
        "Terrain.lodRangeScale = 1\n"
        "Terrain.generateCollision = true\n"
        "Terrain.collisionLodBias = 2\n"
        "Terrain.grassDensity = 0.5\n"
        "Terrain.grassShadowStrength = 0.25\n";

    ECS::World w;
    const Scene::SceneDegradation report = LoadSceneTextWithReport(w, scenePath, src);
    ExpectOnlyUnknownFieldRows(report, scenePath, "terrain", "Terrain",
                               {{"patchGridSize", 6}, {"lodRangeScale", 7}, {"generateCollision", 8},
                                {"collisionLodBias", 9}, {"grassDensity", 10}, {"grassShadowStrength", 11}});

    const auto* terrain = w.GetComponent<Components::Terrain>(FindByTag(w, "terrain"));
    ASSERT_NE(terrain, nullptr);
    EXPECT_FLOAT_EQ(terrain->SizeX, 512.0f);
}

// set_component renders a JSON string as RAW schema text (no quotes), so a per-layer albedo
// arrives as a bare GUID token. Both that and the quoted scene-file form must bind the layer;
// an explicit 0 clears it.
TEST(SceneIO, Load_TerrainLayerAlbedoAcceptsBareAndQuotedGuid)
{
    const auto scenePath = MakeTempPath("terrain_layer_albedo_forms.scene");
    Scene::EnsureTerrainSceneSchemasRegistered();

    // Digit-leading on purpose: the number branch used to swallow "01234567-..." as Int.
    const std::string src =
        "[scene name=\"Layers\" version=1]\n"
        "\n"
        "[entity id=\"terrain\"]\n"
        "Terrain.enabled = true\n"
        "Terrain.layerAlbedo0 = 01234567-89ab-cdef-0123-456789abcdef\n"
        "Terrain.layerAlbedo1 = \"fedcba98-7654-3210-fedc-ba9876543210\"\n"
        "Terrain.layerAlbedo2 = 0\n"
        "Terrain.layerTiling1 = 3.5\n"
        "Terrain.layerHex1 = true\n";
    ASSERT_TRUE(WriteFile(scenePath, src));

    ECS::World w;
    const auto readResult = Scene::ReadSceneInto(w, scenePath, Scene::SceneReadOptions{});
    ASSERT_TRUE(readResult)
        << readResult.Error->message;

    const auto e = FindByTag(w, "terrain");
    ASSERT_TRUE(e.IsValid());
    const auto* loaded = w.GetComponent<Components::Terrain>(e);
    ASSERT_NE(loaded, nullptr);
    EXPECT_EQ(loaded->LayerAlbedoTexture[0].ToGuid(), GUID("01234567-89ab-cdef-0123-456789abcdef"));
    EXPECT_EQ(loaded->LayerAlbedoTexture[1].ToGuid(), GUID("fedcba98-7654-3210-fedc-ba9876543210"));
    EXPECT_TRUE(loaded->LayerAlbedoTexture[2].IsNull());
    EXPECT_FLOAT_EQ(loaded->LayerTiling[1], 3.5f);
    EXPECT_EQ(loaded->LayerHexTiling & 2u, 2u);
}

// The base heightmap reference takes the same two forms as a layer albedo: the quoted scene-file
// GUID and the bare token set_component hands the schema. The bare form used to be refused, so a
// terrain could not be bound to its heightmap over the debug port. An explicit 0 clears it.
TEST(SceneIO, Load_TerrainHeightmapAcceptsBareAndQuotedGuid)
{
    const auto scenePath = MakeTempPath("terrain_heightmap_forms.scene");
    Scene::EnsureTerrainSceneSchemasRegistered();

    const std::string src =
        "[scene name=\"Heightmaps\" version=1]\n"
        "\n"
        "[entity id=\"bare\"]\n"
        "Terrain.baseSource = 1\n"
        "Terrain.terrainAsset = 01234567-89ab-cdef-0123-456789abcdef\n"
        "\n"
        "[entity id=\"quoted\"]\n"
        "Terrain.baseSource = 1\n"
        "Terrain.terrainAsset = \"fedcba98-7654-3210-fedc-ba9876543210\"\n"
        "\n"
        "[entity id=\"cleared\"]\n"
        "Terrain.terrainAsset = \"fedcba98-7654-3210-fedc-ba9876543210\"\n"
        "Terrain.terrainAsset = 0\n";
    ASSERT_TRUE(WriteFile(scenePath, src));

    ECS::World w;
    const auto readResult = Scene::ReadSceneInto(w, scenePath, Scene::SceneReadOptions{});
    ASSERT_TRUE(readResult)
        << readResult.Error->message;

    const auto* bare = w.GetComponent<Components::Terrain>(FindByTag(w, "bare"));
    const auto* quoted = w.GetComponent<Components::Terrain>(FindByTag(w, "quoted"));
    const auto* cleared = w.GetComponent<Components::Terrain>(FindByTag(w, "cleared"));
    ASSERT_NE(bare, nullptr);
    ASSERT_NE(quoted, nullptr);
    ASSERT_NE(cleared, nullptr);
    EXPECT_EQ(bare->TerrainAssetGuid.ToGuid(), GUID("01234567-89ab-cdef-0123-456789abcdef"));
    EXPECT_EQ(quoted->TerrainAssetGuid.ToGuid(), GUID("fedcba98-7654-3210-fedc-ba9876543210"));
    EXPECT_TRUE(cleared->TerrainAssetGuid.IsNull());
}

// GUID's string constructor yields a NULL guid for malformed text instead of throwing, so an
// unvalidated Set would silently UNBIND the layer. The schema must reject it loudly.
TEST(SceneIO, Load_TerrainLayerAlbedoRejectsMalformedGuid)
{
    const auto scenePath = MakeTempPath("terrain_layer_albedo_malformed.scene");
    Scene::EnsureTerrainSceneSchemasRegistered();

    const std::string src =
        "[scene name=\"BadLayer\" version=1]\n"
        "\n"
        "[entity id=\"terrain\"]\n"
        "Terrain.enabled = true\n"
        "Terrain.layerAlbedo0 = \"not-a-guid\"\n";
    ASSERT_TRUE(WriteFile(scenePath, src));

    ECS::World w;
    Scene::SceneReadOptions opts{};
    const Scene::SceneInstantiateResult loadResult = Scene::ReadSceneInto(w, scenePath, opts);
    EXPECT_TRUE(loadResult);
    const Scene::SceneDegradation& degradation = loadResult.Degradation;

    // The value is still rejected — it just costs the property, not the scene. Being named in the
    // census is what stops it clearing the layer silently.
    ASSERT_EQ(degradation.skips.size(), 1u);
    EXPECT_EQ(degradation.skips[0].component, "Terrain");
    EXPECT_EQ(degradation.skips[0].field, "layerAlbedo0");
}

// A paint layer index is a splat CHANNEL the bake indexes, and the splat has exactly
// kMaxTerrainMaterialLayers of them. Scene text is hand-editable and script-writable, so an
// out-of-range value has to be clamped at the door the way the grass layer index already is —
// otherwise it reaches the bake, which used to drop the whole modifier and paint nothing at all.
// Both paint-carrying schemas parse the value independently, so both are checked.
TEST(SceneIO, Load_PaintLayerIndexClampsToTheChannelCount)
{
    const auto scenePath = MakeTempPath("terrain_paint_layer_clamp.scene");
    Scene::EnsureTerrainSceneSchemasRegistered();

    const std::string src =
        "[scene name=\"PaintClamp\" version=1]\n"
        "\n"
        "[entity id=\"paintzone\"]\n"
        "TerrainPaintZone.layerIndex = 250\n"
        "\n"
        "[entity id=\"painteffect\"]\n"
        "TerrainPaintLayerEffect.layerIndex = 4\n";
    ASSERT_TRUE(WriteFile(scenePath, src));

    ECS::World w;
    const auto readResult = Scene::ReadSceneInto(w, scenePath, Scene::SceneReadOptions{});
    ASSERT_TRUE(readResult)
        << readResult.Error->message;

    const uint32 lastChannel = Terrain::kMaxTerrainMaterialLayers - 1u;

    const auto* pz = w.GetComponent<Components::TerrainPaintZone>(FindByTag(w, "paintzone"));
    ASSERT_NE(pz, nullptr);
    EXPECT_EQ(pz->LayerIndex, lastChannel);

    const auto* pe =
        w.GetComponent<Components::TerrainPaintLayerEffect>(FindByTag(w, "painteffect"));
    ASSERT_NE(pe, nullptr);
    EXPECT_EQ(pe->LayerIndex, lastChannel);
}

// In-range values must survive untouched — a clamp that also rewrote legal input would silently
// collapse every painted layer onto one channel, which the test above could not tell apart.
TEST(SceneIO, Load_PaintLayerIndexLeavesInRangeValuesAlone)
{
    const auto scenePath = MakeTempPath("terrain_paint_layer_inrange.scene");
    Scene::EnsureTerrainSceneSchemasRegistered();

    const std::string src =
        "[scene name=\"PaintInRange\" version=1]\n"
        "\n"
        "[entity id=\"painteffect\"]\n"
        "TerrainPaintLayerEffect.layerIndex = 0\n"
        "\n"
        "[entity id=\"paintzone\"]\n"
        "TerrainPaintZone.layerIndex = 2\n";
    ASSERT_TRUE(WriteFile(scenePath, src));

    ECS::World w;
    const auto readResult = Scene::ReadSceneInto(w, scenePath, Scene::SceneReadOptions{});
    ASSERT_TRUE(readResult)
        << readResult.Error->message;

    const auto* pe =
        w.GetComponent<Components::TerrainPaintLayerEffect>(FindByTag(w, "painteffect"));
    ASSERT_NE(pe, nullptr);
    EXPECT_EQ(pe->LayerIndex, 0u);

    const auto* pz = w.GetComponent<Components::TerrainPaintZone>(FindByTag(w, "paintzone"));
    ASSERT_NE(pz, nullptr);
    EXPECT_EQ(pz->LayerIndex, 2u);
}

// A colour zone's lines load into the component, save back as the same lines, and reload equal:
// the zone framing and its payload reference are all the scene holds of it.
TEST(SceneIO, SaveThenLoad_TerrainColorZoneRoundTrips)
{
    const auto scenePath = MakeTempPath("terrain_color_zone.scene");
    Scene::EnsureTerrainSceneSchemasRegistered();

    const std::string src =
        "[scene name=\"ColorZone\" version=1]\n"
        "\n"
        "[entity id=\"yard\"]\n"
        "TerrainColorZone.extentX = 24\n"
        "TerrainColorZone.extentZ = 12.5\n"
        "TerrainColorZone.falloff = 4\n"
        "TerrainColorZone.priority = 1200\n"
        "TerrainColorZone.payload = \"0a1b2c3d-4e5f-6071-8293-a4b5c6d7e8f9\"\n";
    ASSERT_TRUE(WriteFile(scenePath, src));

    ECS::World w;
    const auto readResult = Scene::ReadSceneInto(w, scenePath, Scene::SceneReadOptions{});
    ASSERT_TRUE(readResult)
        << readResult.Error->message;
    const auto* zone = w.GetComponent<Components::TerrainColorZone>(FindByTag(w, "yard"));
    ASSERT_NE(zone, nullptr);
    EXPECT_FLOAT_EQ(zone->ExtentX, 24.0f);
    EXPECT_FLOAT_EQ(zone->ExtentZ, 12.5f);
    EXPECT_FLOAT_EQ(zone->Falloff, 4.0f);
    EXPECT_FLOAT_EQ(zone->Priority, 1200.0f);
    EXPECT_EQ(zone->PayloadRef.ToGuid(), GUID("0a1b2c3d-4e5f-6071-8293-a4b5c6d7e8f9"));

    const auto savedPath = MakeTempPath("terrain_color_zone_saved.scene");
    ASSERT_TRUE(Scene::WriteSceneFile(w, savedPath, Scene::SceneWriteOptions{}));
    std::string saved;
    ASSERT_TRUE(ReadFile(savedPath, saved));
    EXPECT_NE(saved.find("TerrainColorZone.extentX = 24"), std::string::npos) << saved;
    EXPECT_NE(saved.find("TerrainColorZone.extentZ = 12.5"), std::string::npos);
    EXPECT_NE(saved.find("TerrainColorZone.falloff = 4"), std::string::npos);
    EXPECT_NE(saved.find("TerrainColorZone.priority = 1200"), std::string::npos);
    EXPECT_NE(saved.find("TerrainColorZone.payload = \"0a1b2c3d-4e5f-6071-8293-a4b5c6d7e8f9\""),
              std::string::npos);

    ECS::World reloaded;
    const auto readResult2 = Scene::ReadSceneInto(reloaded, savedPath, Scene::SceneReadOptions{});
    ASSERT_TRUE(readResult2)
        << readResult2.Error->message;
    const auto* again = reloaded.GetComponent<Components::TerrainColorZone>(FindByTag(reloaded, "yard"));
    ASSERT_NE(again, nullptr);
    EXPECT_FLOAT_EQ(again->ExtentZ, 12.5f);
    EXPECT_EQ(again->PayloadRef.ToGuid(), zone->PayloadRef.ToGuid());
}

// The tests above cover the PARSE side only. The layer authoring UI writes these fields, and the
// schema emits per-layer lines only when they differ from the default — so a serialize-side gap
// would drop a user's layer authoring at the next load with nothing failing. Author all twelve
// per-layer fields plus the global tiling, save, reload, compare.
TEST(SceneIO, SaveThenLoad_TerrainMaterialLayersRoundTrip)
{
    const auto scenePath = MakeTempPath("terrain_material_layers_roundtrip.scene");
    Scene::EnsureTerrainSceneSchemasRegistered();

    static constexpr const char* kLayerGuids[4] = {
        "f78498e7-2643-4d6e-a345-d96c7bede21e",
        "f0d2ab62-d04a-4d09-be27-b0ea9573dc68",
        "98356aeb-6cbe-48f4-a62a-f8622ab5cb35",
        "7305db25-159f-44dc-bd58-2699954a00b4",
    };
    // Distinct per layer: a serializer that wrote one layer's value into every slot would pass an
    // all-equal fixture.
    constexpr float kLayerTilings[4] = {0.5f, 2.0f, 3.25f, 8.0f};
    constexpr uint32 kHexMask = (1u << 1) | (1u << 3); // per-layer bits, not a global flag

    ECS::World w1;
    const ECS::EntityHandle e = w1.CreateEntity();
    ASSERT_TRUE(e.IsValid());
    w1.AddComponentImmediate(e, Components::MakeSceneEntityTag("layer"));
    Components::Terrain terrain{};
    terrain.MaterialTiling = 3.0f;
    for (uint32 i = 0; i < 4; ++i)
    {
        terrain.LayerAlbedoTexture[i].Set(GUID(kLayerGuids[i]));
        terrain.LayerTiling[i] = kLayerTilings[i];
    }
    terrain.LayerHexTiling = kHexMask;
    w1.AddComponentImmediate(e, terrain);

    ASSERT_TRUE(Scene::WriteSceneFile(w1, scenePath, Scene::SceneWriteOptions{}));

    ECS::World w2;
    const auto readResult = Scene::ReadSceneInto(w2, scenePath, Scene::SceneReadOptions{});
    ASSERT_TRUE(readResult)
        << readResult.Error->message;
    const auto* loaded = w2.GetComponent<Components::Terrain>(FindByTag(w2, "layer"));
    ASSERT_NE(loaded, nullptr);

    EXPECT_FLOAT_EQ(loaded->MaterialTiling, 3.0f);
    for (uint32 i = 0; i < 4; ++i)
    {
        EXPECT_EQ(loaded->LayerAlbedoTexture[i].ToGuid(), GUID(kLayerGuids[i])) << "layer " << i;
        EXPECT_FLOAT_EQ(loaded->LayerTiling[i], kLayerTilings[i]) << "layer " << i;
    }
    EXPECT_EQ(loaded->LayerHexTiling, kHexMask);
}

// The material library reference is what carries a terrain's authored materials across a
// save/load, so a serializer that dropped it would lose every material the user authored and
// silently fall the terrain back to the built-in palette.
TEST(SceneIO, SaveThenLoad_TerrainMaterialLibraryRoundTrips)
{
    const auto scenePath = MakeTempPath("terrain_material_library_roundtrip.scene");
    Scene::EnsureTerrainSceneSchemasRegistered();

    static constexpr const char* kLibraryGuid = "3f0f7b4a-6a2c-4a3e-9d67-1c4a0b2e5f81";

    ECS::World w1;
    const ECS::EntityHandle e = w1.CreateEntity();
    ASSERT_TRUE(e.IsValid());
    w1.AddComponentImmediate(e, Components::MakeSceneEntityTag("matlib"));
    Components::Terrain terrain{};
    terrain.MaterialLibraryGuid.Set(GUID(kLibraryGuid));
    w1.AddComponentImmediate(e, terrain);

    ASSERT_TRUE(Scene::WriteSceneFile(w1, scenePath, Scene::SceneWriteOptions{}));
    std::string saved;
    ASSERT_TRUE(ReadFile(scenePath, saved));
    EXPECT_NE(saved.find("Terrain.materialLibrary"), std::string::npos);

    ECS::World w2;
    const auto readResult = Scene::ReadSceneInto(w2, scenePath, Scene::SceneReadOptions{});
    ASSERT_TRUE(readResult)
        << readResult.Error->message;
    const auto* loaded = w2.GetComponent<Components::Terrain>(FindByTag(w2, "matlib"));
    ASSERT_NE(loaded, nullptr);
    EXPECT_EQ(loaded->MaterialLibraryGuid.ToGuid(), GUID(kLibraryGuid));
}

// Which material each channel role shades with is authored per terrain, so a serializer that
// dropped it would silently re-point every role at the identity slot and repaint the terrain.
TEST(SceneIO, SaveThenLoad_TerrainLayerRoleSlotsRoundTrip)
{
    const auto scenePath = MakeTempPath("terrain_layer_roles_roundtrip.scene");
    Scene::EnsureTerrainSceneSchemasRegistered();

    // Distinct per role and none of them the identity default: a serializer that wrote one role's
    // slot into every entry, or that skipped the field and left the defaults, would both fail.
    constexpr uint8 kRoleSlots[4] = {7u, 0u, 255u, 12u};

    ECS::World w1;
    const ECS::EntityHandle e = w1.CreateEntity();
    ASSERT_TRUE(e.IsValid());
    w1.AddComponentImmediate(e, Components::MakeSceneEntityTag("roles"));
    Components::Terrain terrain{};
    for (uint32 i = 0; i < 4; ++i)
        terrain.LayerRoleSlot[i] = kRoleSlots[i];
    w1.AddComponentImmediate(e, terrain);

    ASSERT_TRUE(Scene::WriteSceneFile(w1, scenePath, Scene::SceneWriteOptions{}));

    ECS::World w2;
    const auto readResult = Scene::ReadSceneInto(w2, scenePath, Scene::SceneReadOptions{});
    ASSERT_TRUE(readResult)
        << readResult.Error->message;
    const auto* loaded = w2.GetComponent<Components::Terrain>(FindByTag(w2, "roles"));
    ASSERT_NE(loaded, nullptr);
    for (uint32 i = 0; i < 4; ++i)
        EXPECT_EQ(loaded->LayerRoleSlot[i], kRoleSlots[i]) << "role " << i;
}

// The identity binding is what an unmigrated terrain carries, so it writes no line at all — the
// same "only non-default lines serialize" rule the per-layer fields follow.
TEST(SceneIO, SaveThenLoad_TerrainDefaultLayerRolesWriteNoLines)
{
    const auto scenePath = MakeTempPath("terrain_default_layer_roles.scene");
    Scene::EnsureTerrainSceneSchemasRegistered();

    ECS::World w1;
    const ECS::EntityHandle e = w1.CreateEntity();
    ASSERT_TRUE(e.IsValid());
    w1.AddComponentImmediate(e, Components::MakeSceneEntityTag("ident"));
    w1.AddComponentImmediate(e, Components::Terrain{});

    ASSERT_TRUE(Scene::WriteSceneFile(w1, scenePath, Scene::SceneWriteOptions{}));
    std::string saved;
    ASSERT_TRUE(ReadFile(scenePath, saved));
    EXPECT_EQ(saved.find("Terrain.layerRole"), std::string::npos);
}

// SCENES ON DISK CARRY THE OLD KEY. `layerRole<i>` is what saves today; `classifierRole<i>`
// is the name it shipped under, and an unknown property does not degrade gracefully here --
// it fails the WHOLE scene load (SceneIO's ApplyProperties returns false), and a failed load
// is SILENT, leaving the previously-open world rendering with nothing on screen to say so.
//
// Both keys must therefore land the VALUE in the right slot. Accepting-and-ignoring the old
// one would be worse than the failure it replaces: the terrain would load with the identity
// binding and silently shade with different materials than the author chose.
//
// Modelled on the real carriers this was found on (ComposedIsland.scene classifierRole2 = 4,
// ComposedIsland-mintgate.scene classifierRole3 = 5).
TEST(SceneIO, Load_TerrainAcceptsTheLegacyClassifierRoleKeyAndMapsItsValue)
{
    const auto scenePath = MakeTempPath("terrain_legacy_classifier_role.scene");
    Scene::EnsureTerrainSceneSchemasRegistered();

    const std::string src =
        "[scene name=\"LegacyRole\" version=1]\n"
        "\n"
        "[entity id=\"t\"]\n"
        "Terrain.classifierRole2 = 4\n"
        "Terrain.classifierRole3 = 5\n";
    ASSERT_TRUE(WriteFile(scenePath, src));

    ECS::World w;
    const auto readResult = Scene::ReadSceneInto(w, scenePath, Scene::SceneReadOptions{});
    ASSERT_TRUE(readResult)
        << "a scene carrying the shipped key name must still load: "
        << readResult.Error->message;

    const auto* loaded = w.GetComponent<Components::Terrain>(FindByTag(w, "t"));
    ASSERT_NE(loaded, nullptr);
    // The VALUES, not just a successful load: role 2 -> slot 4, role 3 -> slot 5, and the
    // untouched roles keep the identity default. Accept-and-ignore would leave all four at
    // identity and pass a load-only assertion.
    EXPECT_EQ(loaded->LayerRoleSlot[0], 0u);
    EXPECT_EQ(loaded->LayerRoleSlot[1], 1u);
    EXPECT_EQ(loaded->LayerRoleSlot[2], 4u) << "the legacy key loaded but its value was dropped";
    EXPECT_EQ(loaded->LayerRoleSlot[3], 5u) << "the legacy key loaded but its value was dropped";
}

// The alias is READ-ONLY: a save rewrites the file under the current name, so a scene migrates
// off the old key the first time it is saved rather than carrying it forever.
TEST(SceneIO, SaveThenLoad_TerrainRoleSlotsSaveUnderTheCurrentKeyName)
{
    const auto scenePath = MakeTempPath("terrain_role_key_migrates_on_save.scene");
    Scene::EnsureTerrainSceneSchemasRegistered();

    ECS::World w1;
    const ECS::EntityHandle e = w1.CreateEntity();
    ASSERT_TRUE(e.IsValid());
    w1.AddComponentImmediate(e, Components::MakeSceneEntityTag("mig"));
    Components::Terrain terrain{};
    terrain.LayerRoleSlot[2] = 4u;
    w1.AddComponentImmediate(e, terrain);

    ASSERT_TRUE(Scene::WriteSceneFile(w1, scenePath, Scene::SceneWriteOptions{}));
    std::string saved;
    ASSERT_TRUE(ReadFile(scenePath, saved));
    EXPECT_NE(saved.find("Terrain.layerRole2"), std::string::npos);
    EXPECT_EQ(saved.find("Terrain.classifierRole"), std::string::npos)
        << "saving must migrate the key, not re-emit the legacy name";
}

// A slot ID is 8-bit by construction, so a wider value is malformed rather than clampable:
// clamping would bind the role to slot 255 and shade with a material the author never chose.
TEST(SceneIO, Load_TerrainLayerRoleRejectsOutOfRangeSlot)
{
    const auto scenePath = MakeTempPath("terrain_layer_role_out_of_range.scene");
    Scene::EnsureTerrainSceneSchemasRegistered();

    const std::string src =
        "[scene name=\"BadRole\" version=1]\n"
        "\n"
        "[entity id=\"t\"]\n"
        "Terrain.layerRole1 = 256\n";
    ASSERT_TRUE(WriteFile(scenePath, src));

    ECS::World w;
    Scene::SceneReadOptions opts{};
    const Scene::SceneInstantiateResult loadResult = Scene::ReadSceneInto(w, scenePath, opts);
    EXPECT_TRUE(loadResult);
    const Scene::SceneDegradation& degradation = loadResult.Degradation;

    // Still not clamped to 255 — the assignment is skipped and censused rather than coerced.
    ASSERT_EQ(degradation.skips.size(), 1u);
    EXPECT_EQ(degradation.skips[0].component, "Terrain");
    EXPECT_EQ(degradation.skips[0].field, "layerRole1");
}

// A terrain with no library writes no library line — the same "only non-default lines serialize"
// rule the per-layer fields follow, so an unmigrated scene's block stays exactly as it was.
TEST(SceneIO, SaveThenLoad_TerrainWithoutLibraryWritesNoLibraryLine)
{
    const auto scenePath = MakeTempPath("terrain_no_material_library.scene");
    Scene::EnsureTerrainSceneSchemasRegistered();

    ECS::World w1;
    const ECS::EntityHandle e = w1.CreateEntity();
    ASSERT_TRUE(e.IsValid());
    w1.AddComponentImmediate(e, Components::MakeSceneEntityTag("nolib"));
    w1.AddComponentImmediate(e, Components::Terrain{});

    ASSERT_TRUE(Scene::WriteSceneFile(w1, scenePath, Scene::SceneWriteOptions{}));
    std::string saved;
    ASSERT_TRUE(ReadFile(scenePath, saved));
    EXPECT_EQ(saved.find("Terrain.materialLibrary"), std::string::npos);
}

// Malformed library text must FAIL the load rather than Set: GUID's string constructor yields a
// NULL guid for it, so an unvalidated Set would silently drop the terrain's whole material list.
TEST(SceneIO, Load_TerrainMaterialLibraryRejectsMalformedGuid)
{
    const auto scenePath = MakeTempPath("terrain_material_library_bad_guid.scene");
    Scene::EnsureTerrainSceneSchemasRegistered();

    const std::string src =
        "[scene name=\"BadLib\" version=1]\n"
        "\n"
        "[entity id=\"t\"]\n"
        "Terrain.materialLibrary = \"not-a-guid\"\n";
    ASSERT_TRUE(WriteFile(scenePath, src));

    ECS::World w;
    Scene::SceneReadOptions opts{};
    const Scene::SceneInstantiateResult readResult = Scene::ReadSceneInto(w, scenePath, opts);
    EXPECT_TRUE(readResult);
    const Scene::SceneDegradation& degradation = readResult.Degradation;

    // Still not Set from malformed text — skipped and censused, so it cannot silently drop the
    // terrain's whole material list.
    ASSERT_EQ(degradation.skips.size(), 1u);
    EXPECT_EQ(degradation.skips[0].component, "Terrain");
    EXPECT_EQ(degradation.skips[0].field, "materialLibrary");
}

// An untextured terrain writes no per-layer lines at all — the property the schema's
// "only non-default lines serialize" rule exists for, and the state the inspector card presents
// as the built-in tint fallback.
TEST(SceneIO, SaveThenLoad_UntexturedTerrainWritesNoLayerLines)
{
    const auto scenePath = MakeTempPath("terrain_untextured_layers.scene");
    Scene::EnsureTerrainSceneSchemasRegistered();

    ECS::World w1;
    const ECS::EntityHandle e = w1.CreateEntity();
    ASSERT_TRUE(e.IsValid());
    w1.AddComponentImmediate(e, Components::MakeSceneEntityTag("plain"));
    w1.AddComponentImmediate(e, Components::Terrain{});

    ASSERT_TRUE(Scene::WriteSceneFile(w1, scenePath, Scene::SceneWriteOptions{}));
    std::string saved;
    ASSERT_TRUE(ReadFile(scenePath, saved));
    EXPECT_EQ(saved.find("Terrain.layerAlbedo"), std::string::npos);
    EXPECT_EQ(saved.find("Terrain.layerTiling"), std::string::npos);
    EXPECT_EQ(saved.find("Terrain.layerHex"), std::string::npos);
}

// No schema reads a TerrainCBT block: it is a component no registered type is named, which the load
// warns about and keeps, and its values do not reach the Terrain on the same entity.
TEST(SceneIO, Load_ATerrainCBTBlockIsAComponentNoTypeRegisters)
{
    Scene::EnsureTerrainSceneSchemasRegistered();
    const auto scenePath = MakeTempPath("terrain_cbt_block.scene");
    const std::string src =
        "[scene name=\"TerrainCBTBlock\" version=1]\n"
        "\n"
        "[entity id=\"planet\"]\n"
        "Terrain.enabled = true\n"
        "TerrainCBT.Domain = Spherical\n"
        "TerrainCBT.PlanetRadius = 5000\n";

    std::vector<std::string> logLines;
    TestLog::ScopedEngineLogCapture capture(&logLines, Logger::LogLevel::Warning);
    Logger::Log::Warning("SceneIO TerrainCBT capture self test");
    Logger::Log::Flush();
    ASSERT_EQ(TestLog::CountLinesContaining(logLines, "SceneIO TerrainCBT capture self test"), 1u)
        << "the capture is not receiving engine warnings";
    capture.Clear();

    ECS::World w;
    const Scene::SceneDegradation report = LoadSceneTextWithReport(w, scenePath, src);
    Logger::Log::Flush();
    EXPECT_TRUE(report.skips.empty());
    EXPECT_EQ(TestLog::CountLinesContaining(logLines, "no registered type is named 'TerrainCBT'"), 1u);

    const auto e = FindByTag(w, "planet");
    const auto* terrain = w.GetComponent<Components::Terrain>(e);
    ASSERT_NE(terrain, nullptr);
    EXPECT_EQ(terrain->Domain, Components::TerrainDomain::Planar);
    EXPECT_EQ(w.GetComponent<Components::TerrainPlanetRelief>(e), nullptr);
    ASSERT_EQ(w.GetUnresolvedComponents().Map().count(e), 1u);
    EXPECT_EQ(w.GetUnresolvedComponents().Map().at(e).front().Name, "TerrainCBT");
}

// The discriminating relief-unification fixture: a scene from the immediately-prior era
// carries the relief as Terrain.planetRelief* fields (not a separate block). Post-slice
// the Terrain component has no such fields, so without in-place migration the planet
// would render with the default relief. This must fold each legacy field into the
// companion TerrainPlanetRelief component on the SAME entity, byte-exact, and a re-save
// must emit the component block (never the retired Terrain keys).
TEST(SceneIO, Load_LegacyTerrainReliefFieldsMigrateIntoComponent)
{
    const auto scenePath = MakeTempPath("terrain_relief_field_migration.scene");
    Scene::EnsureTerrainSceneSchemasRegistered();

    const std::string src =
        "[scene name=\"LegacyReliefFields\" version=1]\n"
        "\n"
        "[entity id=\"planet\"]\n"
        "Terrain.enabled = true\n"
        "Terrain.domain = 1\n"
        "Terrain.planetRadius = 5000\n"
        "Terrain.planetReliefAmplitude = 125\n"
        "Terrain.planetReliefFrequency = 8\n"
        "Terrain.planetReliefOctaves = 4\n";
    ASSERT_TRUE(WriteFile(scenePath, src));

    ECS::World w;
    const auto readResult = Scene::ReadSceneInto(w, scenePath, Scene::SceneReadOptions{});
    ASSERT_TRUE(readResult)
        << readResult.Error->message;

    const auto e = FindByTag(w, "planet");
    ASSERT_TRUE(e.IsValid());
    const auto* loaded = w.GetComponent<Components::Terrain>(e);
    ASSERT_NE(loaded, nullptr);
    EXPECT_EQ(loaded->Domain, Components::TerrainDomain::Spherical);
    EXPECT_FLOAT_EQ(loaded->PlanetRadius, 5000.0f);

    const auto* relief = w.GetComponent<Components::TerrainPlanetRelief>(e);
    ASSERT_NE(relief, nullptr) << "legacy Terrain.planetRelief* must migrate into the component";
    EXPECT_FLOAT_EQ(relief->Amplitude, 125.0f);
    EXPECT_FLOAT_EQ(relief->Frequency, 8.0f);
    EXPECT_EQ(relief->Octaves, 4u);

    // Re-save: the retired Terrain keys are gone; the component block carries the relief.
    const auto resavePath = MakeTempPath("terrain_relief_field_migration_resave.scene");
    ASSERT_TRUE(Scene::WriteSceneFile(w, resavePath, Scene::SceneWriteOptions{}));
    std::string resaved;
    ASSERT_TRUE(ReadFile(resavePath, resaved));
    EXPECT_EQ(resaved.find("Terrain.planetRelief"), std::string::npos);
    EXPECT_NE(resaved.find("TerrainPlanetRelief.amplitude = 125"), std::string::npos);
}

TEST(SceneIO, SaveThenLoad_RoundTripHeightFogEffectCamelCaseProperties)
{
    const auto scenePath = MakeTempPath("height_fog.scene");

    ECS::World w1;
    const ECS::EntityHandle e = w1.CreateEntity();
    ASSERT_TRUE(e.IsValid());
    w1.AddComponentImmediate(e, Components::MakeSceneEntityTag("post"));

    Components::HeightFogEffect fog{};
    fog.Enabled = true;
    fog.Preset = Components::HeightFogPreset::MountainValley;
    fog.Intensity = 1.0f;
    fog.Density = 0.47f;
    fog.MaxOpacity = 0.68f;
    fog.DistanceFogEnabled = false;
    fog.MinDistance = 2.0f;
    fog.SmoothLength = 3.0f;
    fog.MaxDistance = 640.0f;
    fog.LayerMode = Components::HeightFogLayerMode::Additive;
    fog.HeightFogEnabled = true;
    fog.BaseHeight = 4.0f;
    fog.TransitionLength = 120.0f;
    fog.HorizonHeightOffset = 33.0f;
    fog.HorizonHeightBlendStart = 210.0f;
    fog.HorizonHeightBlendEnd = 620.0f;
    fog.AxisMode = Components::HeightFogAxisMode::Custom;
    fog.CustomAxis[0] = 0.1f;
    fog.CustomAxis[1] = 0.9f;
    fog.CustomAxis[2] = 0.2f;
    fog.Emissive[0] = 0.48f;
    fog.Emissive[1] = 0.54f;
    fog.Emissive[2] = 0.60f;
    fog.GradientMode = Components::HeightFogGradientMode::MainLight;
    fog.GradientStrength = 0.38f;
    fog.GradientLowColor[0] = 0.2f;
    fog.GradientLowColor[1] = 0.3f;
    fog.GradientLowColor[2] = 0.4f;
    fog.GradientHighColor[0] = 0.7f;
    fog.GradientHighColor[1] = 0.8f;
    fog.GradientHighColor[2] = 0.9f;
    fog.TrackDirectionalLight = false;
    fog.SunDirection[0] = 0.35f;
    fog.SunDirection[1] = -0.65f;
    fog.SunDirection[2] = 0.68f;
    fog.SunColor[0] = 1.0f;
    fog.SunColor[1] = 0.82f;
    fog.SunColor[2] = 0.58f;
    fog.SunIntensity = 1.0f;
    fog.Phase = -0.5f;
    fog.PhaseWeight0 = 1.0f;
    fog.PhaseWeight1 = 0.0f;
    fog.NoiseEnabled = true;
    fog.NoiseScale = 44.0f;
    fog.NoiseStrength = 0.27f;
    fog.NoiseVelocity[0] = 0.01f;
    fog.NoiseVelocity[1] = 0.02f;
    fog.NoiseVelocity[2] = 0.03f;
    fog.NoiseContrast = 1.7f;
    fog.NoiseMin = 0.12f;
    fog.NoiseMax = 0.84f;
    fog.NoiseFadeStart = 140.0f;
    fog.NoiseFadeEnd = 500.0f;
    fog.UseTimeOfDay = true;
    fog.SkyEnabled = true;
    fog.SkyPower = 1.0f;
    fog.SkyFillStart = 0.0f;
    fog.SkyFillEnd = 1.0f;
    fog.SkyHorizonOffset = 0.07f;
    fog.SkyBottomStrength = 0.18f;
    fog.ColorMode = Components::HeightFogColorMode::FixedColor;
    fog.FogGlowEnabled = true;
    fog.FogGlowQualityLevel = Components::FogGlowQuality::Cinematic;
    fog.FogGlowIntensity = 0.42f;
    fog.FogGlowRadius = 4.5f;
    fog.FogGlowOctaves = 7;
    fog.FogGlowScatter = 0.73f;
    fog.FogGlowThreshold = 1.2f;
    fog.FogGlowKnee = 0.35f;
    fog.FogGlowFadeStart = 0.08f;
    fog.FogGlowFadeEnd = 0.66f;
    fog.FogGlowTint[0] = 1.1f;
    fog.FogGlowTint[1] = 0.8f;
    fog.FogGlowTint[2] = 0.6f;
    fog.FogGlowAntiFlicker = false;
    w1.AddComponentImmediate(e, fog);

    ASSERT_TRUE(Scene::WriteSceneFile(w1, scenePath, Scene::SceneWriteOptions{}));
    std::string saved;
    ASSERT_TRUE(ReadFile(scenePath, saved));
    EXPECT_NE(saved.find("HeightFogEffect.layerMode = 1"), std::string::npos);
    EXPECT_NE(saved.find("HeightFogEffect.horizonHeightOffset = 33"), std::string::npos);
    EXPECT_NE(saved.find("HeightFogEffect.noiseMin = 0.12"), std::string::npos);
    EXPECT_NE(saved.find("HeightFogEffect.skyBottomStrength = 0.18"), std::string::npos);
    EXPECT_NE(saved.find("HeightFogEffect.colorMode = 0"), std::string::npos);
    EXPECT_NE(saved.find("HeightFogEffect.fogGlowOctaves = 7"), std::string::npos);
    EXPECT_NE(saved.find("HeightFogEffect.fogGlowQuality = 3"), std::string::npos);

    ECS::World w2;
    const auto readResult = Scene::ReadSceneInto(w2, scenePath, Scene::SceneReadOptions{});
    ASSERT_TRUE(readResult)
        << readResult.Error->message;

    const auto h = FindByTag(w2, "post");
    ASSERT_TRUE(h.IsValid());
    const auto* loaded = w2.GetComponent<Components::HeightFogEffect>(h);
    ASSERT_NE(loaded, nullptr);
    EXPECT_TRUE(loaded->Enabled);
    EXPECT_EQ(loaded->Preset, fog.Preset);
    EXPECT_FLOAT_EQ(loaded->Intensity, fog.Intensity);
    EXPECT_FLOAT_EQ(loaded->Density, fog.Density);
    EXPECT_FLOAT_EQ(loaded->MaxOpacity, fog.MaxOpacity);
    EXPECT_EQ(loaded->DistanceFogEnabled, fog.DistanceFogEnabled);
    EXPECT_FLOAT_EQ(loaded->MinDistance, fog.MinDistance);
    EXPECT_FLOAT_EQ(loaded->SmoothLength, fog.SmoothLength);
    EXPECT_FLOAT_EQ(loaded->MaxDistance, fog.MaxDistance);
    EXPECT_EQ(loaded->LayerMode, fog.LayerMode);
    EXPECT_EQ(loaded->HeightFogEnabled, fog.HeightFogEnabled);
    EXPECT_FLOAT_EQ(loaded->BaseHeight, fog.BaseHeight);
    EXPECT_FLOAT_EQ(loaded->TransitionLength, fog.TransitionLength);
    EXPECT_FLOAT_EQ(loaded->HorizonHeightOffset, fog.HorizonHeightOffset);
    EXPECT_FLOAT_EQ(loaded->HorizonHeightBlendStart, fog.HorizonHeightBlendStart);
    EXPECT_FLOAT_EQ(loaded->HorizonHeightBlendEnd, fog.HorizonHeightBlendEnd);
    EXPECT_EQ(loaded->AxisMode, fog.AxisMode);
    EXPECT_FLOAT_EQ(loaded->CustomAxis[0], fog.CustomAxis[0]);
    EXPECT_FLOAT_EQ(loaded->CustomAxis[1], fog.CustomAxis[1]);
    EXPECT_FLOAT_EQ(loaded->CustomAxis[2], fog.CustomAxis[2]);
    EXPECT_FLOAT_EQ(loaded->Emissive[0], fog.Emissive[0]);
    EXPECT_FLOAT_EQ(loaded->Emissive[1], fog.Emissive[1]);
    EXPECT_FLOAT_EQ(loaded->Emissive[2], fog.Emissive[2]);
    EXPECT_EQ(loaded->GradientMode, fog.GradientMode);
    EXPECT_FLOAT_EQ(loaded->GradientStrength, fog.GradientStrength);
    EXPECT_FLOAT_EQ(loaded->GradientLowColor[0], fog.GradientLowColor[0]);
    EXPECT_FLOAT_EQ(loaded->GradientLowColor[1], fog.GradientLowColor[1]);
    EXPECT_FLOAT_EQ(loaded->GradientLowColor[2], fog.GradientLowColor[2]);
    EXPECT_FLOAT_EQ(loaded->GradientHighColor[0], fog.GradientHighColor[0]);
    EXPECT_FLOAT_EQ(loaded->GradientHighColor[1], fog.GradientHighColor[1]);
    EXPECT_FLOAT_EQ(loaded->GradientHighColor[2], fog.GradientHighColor[2]);
    EXPECT_EQ(loaded->TrackDirectionalLight, fog.TrackDirectionalLight);
    EXPECT_FLOAT_EQ(loaded->SunDirection[0], fog.SunDirection[0]);
    EXPECT_FLOAT_EQ(loaded->SunDirection[1], fog.SunDirection[1]);
    EXPECT_FLOAT_EQ(loaded->SunDirection[2], fog.SunDirection[2]);
    EXPECT_FLOAT_EQ(loaded->SunColor[0], fog.SunColor[0]);
    EXPECT_FLOAT_EQ(loaded->SunColor[1], fog.SunColor[1]);
    EXPECT_FLOAT_EQ(loaded->SunColor[2], fog.SunColor[2]);
    EXPECT_FLOAT_EQ(loaded->SunIntensity, fog.SunIntensity);
    EXPECT_FLOAT_EQ(loaded->SunIntensityScale, fog.SunIntensityScale);
    EXPECT_FLOAT_EQ(loaded->Phase, fog.Phase);
    EXPECT_FLOAT_EQ(loaded->PhaseWeight0, fog.PhaseWeight0);
    EXPECT_FLOAT_EQ(loaded->PhaseWeight1, fog.PhaseWeight1);
    EXPECT_EQ(loaded->NoiseEnabled, fog.NoiseEnabled);
    EXPECT_FLOAT_EQ(loaded->NoiseScale, fog.NoiseScale);
    EXPECT_FLOAT_EQ(loaded->NoiseStrength, fog.NoiseStrength);
    EXPECT_FLOAT_EQ(loaded->NoiseVelocity[0], fog.NoiseVelocity[0]);
    EXPECT_FLOAT_EQ(loaded->NoiseVelocity[1], fog.NoiseVelocity[1]);
    EXPECT_FLOAT_EQ(loaded->NoiseVelocity[2], fog.NoiseVelocity[2]);
    EXPECT_FLOAT_EQ(loaded->NoiseContrast, fog.NoiseContrast);
    EXPECT_FLOAT_EQ(loaded->NoiseMin, fog.NoiseMin);
    EXPECT_FLOAT_EQ(loaded->NoiseMax, fog.NoiseMax);
    EXPECT_FLOAT_EQ(loaded->NoiseFadeStart, fog.NoiseFadeStart);
    EXPECT_FLOAT_EQ(loaded->NoiseFadeEnd, fog.NoiseFadeEnd);
    EXPECT_EQ(loaded->UseTimeOfDay, fog.UseTimeOfDay);
    EXPECT_EQ(loaded->SkyEnabled, fog.SkyEnabled);
    EXPECT_FLOAT_EQ(loaded->SkyPower, fog.SkyPower);
    EXPECT_FLOAT_EQ(loaded->SkyFillStart, fog.SkyFillStart);
    EXPECT_FLOAT_EQ(loaded->SkyFillEnd, fog.SkyFillEnd);
    EXPECT_FLOAT_EQ(loaded->SkyHorizonOffset, fog.SkyHorizonOffset);
    EXPECT_FLOAT_EQ(loaded->SkyBottomStrength, fog.SkyBottomStrength);
    EXPECT_EQ(loaded->ColorMode, fog.ColorMode);
    EXPECT_EQ(loaded->FogGlowEnabled, fog.FogGlowEnabled);
    EXPECT_EQ(loaded->FogGlowQualityLevel, fog.FogGlowQualityLevel);
    EXPECT_FLOAT_EQ(loaded->FogGlowIntensity, fog.FogGlowIntensity);
    EXPECT_FLOAT_EQ(loaded->FogGlowRadius, fog.FogGlowRadius);
    EXPECT_EQ(loaded->FogGlowOctaves, fog.FogGlowOctaves);
    EXPECT_FLOAT_EQ(loaded->FogGlowScatter, fog.FogGlowScatter);
    EXPECT_FLOAT_EQ(loaded->FogGlowThreshold, fog.FogGlowThreshold);
    EXPECT_FLOAT_EQ(loaded->FogGlowKnee, fog.FogGlowKnee);
    EXPECT_FLOAT_EQ(loaded->FogGlowFadeStart, fog.FogGlowFadeStart);
    EXPECT_FLOAT_EQ(loaded->FogGlowFadeEnd, fog.FogGlowFadeEnd);
    EXPECT_FLOAT_EQ(loaded->FogGlowTint[0], fog.FogGlowTint[0]);
    EXPECT_FLOAT_EQ(loaded->FogGlowTint[1], fog.FogGlowTint[1]);
    EXPECT_FLOAT_EQ(loaded->FogGlowTint[2], fog.FogGlowTint[2]);
    EXPECT_EQ(loaded->FogGlowAntiFlicker, fog.FogGlowAntiFlicker);
}

TEST(SceneIO, SaveThenLoad_RoundTripVolumetricFogEffectCamelCaseProperties)
{
    const auto scenePath = MakeTempPath("volumetric_fog.scene");

    ECS::World w1;
    const ECS::EntityHandle e = w1.CreateEntity();
    ASSERT_TRUE(e.IsValid());
    w1.AddComponentImmediate(e, Components::MakeSceneEntityTag("vfog"));

    Components::VolumetricFogEffect fog{};
    fog.Enabled = false;
    fog.Intensity = 0.7f;
    fog.MaxDistance = 512.0f;
    fog.XYCellSizePixels = 12;
    fog.ZSliceCount = 96;
    fog.DepthDistribution = 1.9f;
    fog.Density = 0.05f;
    fog.BaseHeight = 3.0f;
    fog.HeightFalloff = 40.0f;
    fog.SkyFade = 0.65f;
    fog.Albedo[0] = 0.6f;
    fog.Albedo[1] = 0.5f;
    fog.Albedo[2] = 0.4f;
    fog.Emission[0] = 0.1f;
    fog.Emission[1] = 0.2f;
    fog.Emission[2] = 0.3f;
    fog.Anisotropy = 0.4f;
    fog.TrackDirectionalLight = false;
    fog.SunIntensityScale = 1.5f;
    fog.SunScatteringTint[0] = 0.9f;
    fog.SunScatteringTint[1] = 0.6f;
    fog.SunScatteringTint[2] = 0.3f;
    fog.AmbientScatteringTint[0] = 0.2f;
    fog.AmbientScatteringTint[1] = 0.3f;
    fog.AmbientScatteringTint[2] = 0.5f;
    fog.NoiseEnabled = false;
    fog.NoiseScale = 55.0f;
    fog.NoiseStrength = 0.4f;
    fog.NoiseVelocity[0] = 0.01f;
    fog.NoiseVelocity[1] = 0.02f;
    fog.NoiseVelocity[2] = 0.03f;
    fog.NoiseContrast = 1.6f;
    fog.NoiseChannelWeights[0] = 0.5f;
    fog.NoiseChannelWeights[1] = 0.3f;
    fog.NoiseChannelWeights[2] = 0.15f;
    fog.NoiseChannelWeights[3] = 0.05f;
    fog.DensityThreshold = 0.1f;
    fog.DensityThresholdSoftness = 0.25f;
    fog.DensityMode = Components::VolumetricFogDensityMode::Subtractive;
    fog.GradientMode = Components::VolumetricFogGradientMode::ScreenY;
    fog.GradientStrength = 0.5f;
    fog.GradientLowTint[0] = 0.2f;
    fog.GradientLowTint[1] = 0.3f;
    fog.GradientLowTint[2] = 0.4f;
    fog.GradientHighTint[0] = 0.7f;
    fog.GradientHighTint[1] = 0.8f;
    fog.GradientHighTint[2] = 0.9f;
    fog.TemporalEnabled = false;
    fog.TemporalBlend = 0.85f;
    fog.JitterStrength = 0.6f;
    fog.JitterMotion = true;
    fog.CompositeDepthBias = 0.02f;
    fog.ShadowBias = 0.01f;
    fog.FogGlowEnabled = true;
    fog.FogGlowQualityLevel = Components::FogGlowQuality::Cinematic;
    fog.FogGlowIntensity = 0.42f;
    fog.FogGlowRadius = 4.5f;
    fog.FogGlowOctaves = 7;
    fog.FogGlowScatter = 0.55f;
    fog.FogGlowThreshold = 1.2f;
    fog.FogGlowKnee = 0.35f;
    fog.FogGlowFadeStart = 0.08f;
    fog.FogGlowFadeEnd = 0.66f;
    fog.FogGlowTint[0] = 1.1f;
    fog.FogGlowTint[1] = 0.8f;
    fog.FogGlowTint[2] = 0.6f;
    fog.FogGlowAntiFlicker = false;
    w1.AddComponentImmediate(e, fog);

    ASSERT_TRUE(Scene::WriteSceneFile(w1, scenePath, Scene::SceneWriteOptions{}));
    std::string saved;
    ASSERT_TRUE(ReadFile(scenePath, saved));
    EXPECT_NE(saved.find("VolumetricFogEffect.densityMode = 1"), std::string::npos);
    EXPECT_NE(saved.find("VolumetricFogEffect.gradientMode = 4"), std::string::npos);
    EXPECT_NE(saved.find("VolumetricFogEffect.fogGlowEnabled = true"), std::string::npos);
    EXPECT_NE(saved.find("VolumetricFogEffect.fogGlowQuality = 3"), std::string::npos);
    EXPECT_NE(saved.find("VolumetricFogEffect.fogGlowOctaves = 7"), std::string::npos);
    EXPECT_NE(saved.find("VolumetricFogEffect.fogGlowRadius = 4.5"), std::string::npos);
    EXPECT_NE(saved.find("VolumetricFogEffect.fogGlowAntiFlicker = false"), std::string::npos);

    ECS::World w2;
    const auto readResult = Scene::ReadSceneInto(w2, scenePath, Scene::SceneReadOptions{});
    ASSERT_TRUE(readResult)
        << readResult.Error->message;

    const auto h = FindByTag(w2, "vfog");
    ASSERT_TRUE(h.IsValid());
    const auto* loaded = w2.GetComponent<Components::VolumetricFogEffect>(h);
    ASSERT_NE(loaded, nullptr);
    EXPECT_EQ(loaded->Enabled, fog.Enabled);
    EXPECT_FLOAT_EQ(loaded->Intensity, fog.Intensity);
    EXPECT_FLOAT_EQ(loaded->MaxDistance, fog.MaxDistance);
    EXPECT_EQ(loaded->XYCellSizePixels, fog.XYCellSizePixels);
    EXPECT_EQ(loaded->ZSliceCount, fog.ZSliceCount);
    EXPECT_FLOAT_EQ(loaded->DepthDistribution, fog.DepthDistribution);
    EXPECT_FLOAT_EQ(loaded->Density, fog.Density);
    EXPECT_FLOAT_EQ(loaded->BaseHeight, fog.BaseHeight);
    EXPECT_FLOAT_EQ(loaded->HeightFalloff, fog.HeightFalloff);
    EXPECT_FLOAT_EQ(loaded->SkyFade, fog.SkyFade);
    EXPECT_FLOAT_EQ(loaded->Albedo[0], fog.Albedo[0]);
    EXPECT_FLOAT_EQ(loaded->Albedo[1], fog.Albedo[1]);
    EXPECT_FLOAT_EQ(loaded->Albedo[2], fog.Albedo[2]);
    EXPECT_FLOAT_EQ(loaded->Emission[0], fog.Emission[0]);
    EXPECT_FLOAT_EQ(loaded->Emission[1], fog.Emission[1]);
    EXPECT_FLOAT_EQ(loaded->Emission[2], fog.Emission[2]);
    EXPECT_FLOAT_EQ(loaded->Anisotropy, fog.Anisotropy);
    EXPECT_EQ(loaded->TrackDirectionalLight, fog.TrackDirectionalLight);
    EXPECT_FLOAT_EQ(loaded->SunIntensityScale, fog.SunIntensityScale);
    EXPECT_FLOAT_EQ(loaded->SunScatteringTint[0], fog.SunScatteringTint[0]);
    EXPECT_FLOAT_EQ(loaded->SunScatteringTint[1], fog.SunScatteringTint[1]);
    EXPECT_FLOAT_EQ(loaded->SunScatteringTint[2], fog.SunScatteringTint[2]);
    EXPECT_FLOAT_EQ(loaded->AmbientScatteringTint[0], fog.AmbientScatteringTint[0]);
    EXPECT_FLOAT_EQ(loaded->AmbientScatteringTint[1], fog.AmbientScatteringTint[1]);
    EXPECT_FLOAT_EQ(loaded->AmbientScatteringTint[2], fog.AmbientScatteringTint[2]);
    EXPECT_EQ(loaded->NoiseEnabled, fog.NoiseEnabled);
    EXPECT_FLOAT_EQ(loaded->NoiseScale, fog.NoiseScale);
    EXPECT_FLOAT_EQ(loaded->NoiseStrength, fog.NoiseStrength);
    EXPECT_FLOAT_EQ(loaded->NoiseVelocity[0], fog.NoiseVelocity[0]);
    EXPECT_FLOAT_EQ(loaded->NoiseVelocity[1], fog.NoiseVelocity[1]);
    EXPECT_FLOAT_EQ(loaded->NoiseVelocity[2], fog.NoiseVelocity[2]);
    EXPECT_FLOAT_EQ(loaded->NoiseContrast, fog.NoiseContrast);
    EXPECT_FLOAT_EQ(loaded->NoiseChannelWeights[0], fog.NoiseChannelWeights[0]);
    EXPECT_FLOAT_EQ(loaded->NoiseChannelWeights[1], fog.NoiseChannelWeights[1]);
    EXPECT_FLOAT_EQ(loaded->NoiseChannelWeights[2], fog.NoiseChannelWeights[2]);
    EXPECT_FLOAT_EQ(loaded->NoiseChannelWeights[3], fog.NoiseChannelWeights[3]);
    EXPECT_FLOAT_EQ(loaded->DensityThreshold, fog.DensityThreshold);
    EXPECT_FLOAT_EQ(loaded->DensityThresholdSoftness, fog.DensityThresholdSoftness);
    EXPECT_EQ(loaded->DensityMode, fog.DensityMode);
    EXPECT_EQ(loaded->GradientMode, fog.GradientMode);
    EXPECT_FLOAT_EQ(loaded->GradientStrength, fog.GradientStrength);
    EXPECT_FLOAT_EQ(loaded->GradientLowTint[0], fog.GradientLowTint[0]);
    EXPECT_FLOAT_EQ(loaded->GradientLowTint[1], fog.GradientLowTint[1]);
    EXPECT_FLOAT_EQ(loaded->GradientLowTint[2], fog.GradientLowTint[2]);
    EXPECT_FLOAT_EQ(loaded->GradientHighTint[0], fog.GradientHighTint[0]);
    EXPECT_FLOAT_EQ(loaded->GradientHighTint[1], fog.GradientHighTint[1]);
    EXPECT_FLOAT_EQ(loaded->GradientHighTint[2], fog.GradientHighTint[2]);
    EXPECT_EQ(loaded->TemporalEnabled, fog.TemporalEnabled);
    EXPECT_FLOAT_EQ(loaded->TemporalBlend, fog.TemporalBlend);
    EXPECT_FLOAT_EQ(loaded->JitterStrength, fog.JitterStrength);
    EXPECT_EQ(loaded->JitterMotion, fog.JitterMotion);
    EXPECT_FLOAT_EQ(loaded->CompositeDepthBias, fog.CompositeDepthBias);
    EXPECT_FLOAT_EQ(loaded->ShadowBias, fog.ShadowBias);
    // FogGlow* fields — the untested-before-this-change surface (gap 1).
    EXPECT_EQ(loaded->FogGlowEnabled, fog.FogGlowEnabled);
    EXPECT_EQ(loaded->FogGlowQualityLevel, fog.FogGlowQualityLevel);
    EXPECT_FLOAT_EQ(loaded->FogGlowIntensity, fog.FogGlowIntensity);
    EXPECT_FLOAT_EQ(loaded->FogGlowRadius, fog.FogGlowRadius);
    EXPECT_EQ(loaded->FogGlowOctaves, fog.FogGlowOctaves);
    EXPECT_FLOAT_EQ(loaded->FogGlowScatter, fog.FogGlowScatter);
    EXPECT_FLOAT_EQ(loaded->FogGlowThreshold, fog.FogGlowThreshold);
    EXPECT_FLOAT_EQ(loaded->FogGlowKnee, fog.FogGlowKnee);
    EXPECT_FLOAT_EQ(loaded->FogGlowFadeStart, fog.FogGlowFadeStart);
    EXPECT_FLOAT_EQ(loaded->FogGlowFadeEnd, fog.FogGlowFadeEnd);
    EXPECT_FLOAT_EQ(loaded->FogGlowTint[0], fog.FogGlowTint[0]);
    EXPECT_FLOAT_EQ(loaded->FogGlowTint[1], fog.FogGlowTint[1]);
    EXPECT_FLOAT_EQ(loaded->FogGlowTint[2], fog.FogGlowTint[2]);
    EXPECT_EQ(loaded->FogGlowAntiFlicker, fog.FogGlowAntiFlicker);
}

TEST(SceneIO, SaveThenLoad_RoundTripFilmSimulationEffectGrainAndGateModes)
{
    const auto scenePath = MakeTempPath("film_simulation.scene");

    ECS::World w1;
    const ECS::EntityHandle e = w1.CreateEntity();
    ASSERT_TRUE(e.IsValid());
    w1.AddComponentImmediate(e, Components::MakeSceneEntityTag("film"));

    Components::FilmSimulationEffect film{};
    film.Enabled = false;
    film.FilmFrameRate = 30.0f;
    film.HalationEnabled = false;
    film.HalationIntensity = 1.5f;
    film.HalationRadius = 5.0f;
    film.HalationTint[0] = 0.9f;
    film.HalationTint[1] = 0.2f;
    film.HalationTint[2] = 0.05f;
    film.GrainEnabled = false;
    // Non-default grain mode (default is Filmic) is the primary coverage gap (gap 2):
    // FidelityFXFast round-trips only if serialize emits and deserialize applies it.
    film.GrainMode = Components::FilmGrainMode::FidelityFXFast;
    film.GrainIntensity = 0.6f;
    film.GrainSize = 4.5f;
    film.GrainSmooth = false;
    film.GrainDensity = 0.8f;
    film.GrainShadowResponse = 0.7f;
    film.GrainMidtoneResponse = 0.9f;
    film.GrainHighlightResponse = 0.5f;
    film.GrainColored = false;
    film.HairEnabled = false;
    film.HairAmount = 0.5f;
    film.HairIntensity = 1.0f;
    film.HairWidth = 2.0f;
    film.HairLength = 300.0f;
    film.HairRandomSize = 0.5f;
    film.HairCurl = 0.4f;
    film.HairCurlRandomness = 0.6f;
    film.ScratchesEnabled = false;
    film.ScratchAmount = 0.4f;
    film.ScratchIntensity = 0.5f;
    film.ScratchWidth = 1.0f;
    film.ScratchLength = 0.5f;
    film.DustEnabled = false;
    film.DustAmount = 3.0f;
    film.DustIntensity = 0.7f;
    film.DustSize = 5.0f;
    film.DustRandomSize = 0.5f;
    film.GateWeaveEnabled = false;
    film.GateWeaveHorizontal = 0.5f;
    film.GateWeaveVertical = 0.3f;
    film.GateWeaveRotation = 0.12f;
    // Non-default gate mask (default is RoundedGate) — the other enum with no
    // prior round-trip coverage.
    film.GateMask = Components::FilmGateMask::Anamorphic239;
    film.GateMaskFeather = 6.0f;
    film.GateMaskRoundness = 0.05f;
    w1.AddComponentImmediate(e, film);

    ASSERT_TRUE(Scene::WriteSceneFile(w1, scenePath, Scene::SceneWriteOptions{}));
    std::string saved;
    ASSERT_TRUE(ReadFile(scenePath, saved));
    EXPECT_NE(saved.find("FilmSimulationEffect.grainMode = 0"), std::string::npos);
    EXPECT_NE(saved.find("FilmSimulationEffect.gateMask = 4"), std::string::npos);
    EXPECT_NE(saved.find("FilmSimulationEffect.enabled = false"), std::string::npos);
    EXPECT_NE(saved.find("FilmSimulationEffect.grainSize = 4.5"), std::string::npos);

    ECS::World w2;
    const auto readResult = Scene::ReadSceneInto(w2, scenePath, Scene::SceneReadOptions{});
    ASSERT_TRUE(readResult)
        << readResult.Error->message;

    const auto h = FindByTag(w2, "film");
    ASSERT_TRUE(h.IsValid());
    const auto* loaded = w2.GetComponent<Components::FilmSimulationEffect>(h);
    ASSERT_NE(loaded, nullptr);
    EXPECT_EQ(loaded->Enabled, film.Enabled);
    EXPECT_FLOAT_EQ(loaded->FilmFrameRate, film.FilmFrameRate);
    EXPECT_EQ(loaded->HalationEnabled, film.HalationEnabled);
    EXPECT_FLOAT_EQ(loaded->HalationIntensity, film.HalationIntensity);
    EXPECT_FLOAT_EQ(loaded->HalationRadius, film.HalationRadius);
    EXPECT_FLOAT_EQ(loaded->HalationTint[0], film.HalationTint[0]);
    EXPECT_FLOAT_EQ(loaded->HalationTint[1], film.HalationTint[1]);
    EXPECT_FLOAT_EQ(loaded->HalationTint[2], film.HalationTint[2]);
    EXPECT_EQ(loaded->GrainEnabled, film.GrainEnabled);
    EXPECT_EQ(loaded->GrainMode, film.GrainMode);
    EXPECT_FLOAT_EQ(loaded->GrainIntensity, film.GrainIntensity);
    EXPECT_FLOAT_EQ(loaded->GrainSize, film.GrainSize);
    EXPECT_EQ(loaded->GrainSmooth, film.GrainSmooth);
    EXPECT_FLOAT_EQ(loaded->GrainDensity, film.GrainDensity);
    EXPECT_FLOAT_EQ(loaded->GrainShadowResponse, film.GrainShadowResponse);
    EXPECT_FLOAT_EQ(loaded->GrainMidtoneResponse, film.GrainMidtoneResponse);
    EXPECT_FLOAT_EQ(loaded->GrainHighlightResponse, film.GrainHighlightResponse);
    EXPECT_EQ(loaded->GrainColored, film.GrainColored);
    EXPECT_EQ(loaded->HairEnabled, film.HairEnabled);
    EXPECT_FLOAT_EQ(loaded->HairAmount, film.HairAmount);
    EXPECT_FLOAT_EQ(loaded->HairIntensity, film.HairIntensity);
    EXPECT_FLOAT_EQ(loaded->HairWidth, film.HairWidth);
    EXPECT_FLOAT_EQ(loaded->HairLength, film.HairLength);
    EXPECT_FLOAT_EQ(loaded->HairRandomSize, film.HairRandomSize);
    EXPECT_FLOAT_EQ(loaded->HairCurl, film.HairCurl);
    EXPECT_FLOAT_EQ(loaded->HairCurlRandomness, film.HairCurlRandomness);
    EXPECT_EQ(loaded->ScratchesEnabled, film.ScratchesEnabled);
    EXPECT_FLOAT_EQ(loaded->ScratchAmount, film.ScratchAmount);
    EXPECT_FLOAT_EQ(loaded->ScratchIntensity, film.ScratchIntensity);
    EXPECT_FLOAT_EQ(loaded->ScratchWidth, film.ScratchWidth);
    EXPECT_FLOAT_EQ(loaded->ScratchLength, film.ScratchLength);
    EXPECT_EQ(loaded->DustEnabled, film.DustEnabled);
    EXPECT_FLOAT_EQ(loaded->DustAmount, film.DustAmount);
    EXPECT_FLOAT_EQ(loaded->DustIntensity, film.DustIntensity);
    EXPECT_FLOAT_EQ(loaded->DustSize, film.DustSize);
    EXPECT_FLOAT_EQ(loaded->DustRandomSize, film.DustRandomSize);
    EXPECT_EQ(loaded->GateWeaveEnabled, film.GateWeaveEnabled);
    EXPECT_FLOAT_EQ(loaded->GateWeaveHorizontal, film.GateWeaveHorizontal);
    EXPECT_FLOAT_EQ(loaded->GateWeaveVertical, film.GateWeaveVertical);
    EXPECT_FLOAT_EQ(loaded->GateWeaveRotation, film.GateWeaveRotation);
    EXPECT_EQ(loaded->GateMask, film.GateMask);
    EXPECT_FLOAT_EQ(loaded->GateMaskFeather, film.GateMaskFeather);
    EXPECT_FLOAT_EQ(loaded->GateMaskRoundness, film.GateMaskRoundness);
}

TEST(HeightFogPresets, ApplyPresetDoesNotCarryPreviousPresetState)
{
    Components::HeightFogEffect fog{};
    Components::ApplyHeightFogPreset(fog, Components::HeightFogPreset::GroundMist);
    ASSERT_TRUE(fog.NoiseEnabled);
    ASSERT_NE(fog.NoiseVelocity[0], 0.0f);

    fog.AxisMode = Components::HeightFogAxisMode::Custom;
    fog.CustomAxis[0] = 1.0f;
    fog.CustomAxis[1] = 0.0f;
    fog.CustomAxis[2] = 0.0f;
    fog.PhaseWeight1 = 5.0f;

    Components::ApplyHeightFogPreset(fog, Components::HeightFogPreset::MountainValley);

    EXPECT_EQ(fog.Preset, Components::HeightFogPreset::MountainValley);
    EXPECT_EQ(fog.AxisMode, Components::HeightFogAxisMode::WorldY);
    EXPECT_FALSE(fog.NoiseEnabled);
    EXPECT_EQ(fog.LayerMode, Components::HeightFogLayerMode::Dominant);
    EXPECT_FLOAT_EQ(fog.NoiseFadeEnd, 0.0f);
    EXPECT_FLOAT_EQ(fog.NoiseVelocity[0], 0.0f);
    EXPECT_FLOAT_EQ(fog.NoiseVelocity[1], 0.0f);
    EXPECT_FLOAT_EQ(fog.NoiseVelocity[2], 0.0f);
    EXPECT_FLOAT_EQ(fog.PhaseWeight1, 0.0f);
    EXPECT_FLOAT_EQ(fog.SkyPower, 1.45f);
}

// An old scene's upgrade is loud, not quiet: a component block whose type no module registers warns
// once, and each key a registered component no longer has is a line of the load report.
TEST(SceneIO, Load_AnUnregisteredComponentWarnsOnceAndEachDroppedFieldIsReported)
{
    const auto scenePath = MakeTempPath("upgrade_path_warnings.scene");
    const std::string src =
        "[scene name=\"Upgrade\" version=1]\n"
        "\n"
        "[entity id=\"old_emitter\"]\n"
        "ParticleEmitter3D.Amount = 1000\n"
        "ParticleEmitter3D.fixedFps = 60\n"
        "ParticleEmitter3D.lifetime = 2\n"
        "ParticleEmitter3D.transformAlign = 1\n"
        "RetiredEffectSettings.amount = 1000\n"
        "RetiredEffectSettings.gravity = (0, -1, 0)\n";
    ASSERT_TRUE(WriteFile(scenePath, src));

    std::vector<std::string> logLines;
    ScopedEngineLogCapture capture(&logLines, Logger::LogLevel::Warning);
    Logger::Log::Warning("SceneIO warning capture self test");
    Logger::Log::Flush();
    ASSERT_EQ(CountLinesContaining(logLines, "SceneIO warning capture self test"), 1u)
        << "the capture is not receiving engine warnings; every count below would be a false zero";
    capture.Clear();

    ECS::World w;
    const auto readResult = Scene::ReadSceneInto(w, scenePath, Scene::SceneReadOptions{});
    ASSERT_TRUE(readResult)
        << readResult.Error->message;
    Logger::Log::Flush();

    std::string dump;
    for (const auto& line : logLines)
        dump += "\n  | " + line;
    EXPECT_EQ(CountLinesContaining(logLines, "no registered type is named 'RetiredEffectSettings'"), 1u)
        << "an unregistered component warns once" << dump;
    EXPECT_EQ(CountLinesContaining(logLines, "ParticleEmitter3D has no field named"), 3u) << dump;
    for (const char* key : {"'fixedFps'", "'lifetime'", "'transformAlign'"})
        EXPECT_EQ(CountLinesContaining(logLines, std::string("has no field named ") + key), 1u) << key << dump;

    // A build without C# scripting can never register a C# component, so its warning keeps the data
    // and names the build that edits it instead of asking for the component's removal.
    const std::string unregistered = FirstLineContaining(logLines, "no registered type is named 'RetiredEffectSettings'");
#if GE_ENABLE_SCRIPTING
    EXPECT_NE(unregistered.find("remove it from the scene"), std::string::npos) << unregistered;
#else
    EXPECT_EQ(unregistered.find("remove"), std::string::npos) << unregistered;
    EXPECT_NE(unregistered.find("open the scene in an editor built with scripting"), std::string::npos) << unregistered;
#endif

    const auto entity = FindByTag(w, "old_emitter");
    ASSERT_TRUE(entity.IsValid());
    const auto* emitter = w.GetComponent<Components::ParticleEmitter3D>(entity);
    ASSERT_NE(emitter, nullptr);
    EXPECT_EQ(emitter->Amount, 1000u) << "the fields the component still has are applied";
}

TEST(SceneIO, SaveThenLoad_RoundTripParticleComponents)
{
    const auto scenePath = MakeTempPath("reference_particles_roundtrip.scene");

    ECS::World w1;
    const ECS::EntityHandle e = w1.CreateEntity();
    ASSERT_TRUE(e.IsValid());
    w1.AddComponentImmediate(e, Components::MakeSceneEntityTag("gpup"));
    const ECS::EntityHandle child = w1.CreateEntity();
    w1.AddComponentImmediate(child, Components::MakeSceneEntityTag("kid"));
    w1.AddComponentImmediate(child, Components::ParticleEmitter3D{});

    Components::ParticleEmitter3D emitter;
    emitter.Emitting = false;
    emitter.Amount = 64u;
    emitter.PrewarmSeconds = 0.25f;
    emitter.SimulationSpeed = 1.75f;
    emitter.Dimension = Components::ParticleEmitterDimension::World2D;
    emitter.LocalSpace = true;
    emitter.TicksPerSecond = 60u;
    emitter.Interpolate = false;
    emitter.Seed = 99u;
    const GUID stack = GUID::Derive(GUID::Null(), "particle/stack");
    emitter.Stack.Set(stack);
    emitter.SubEmitters[2].Emitter = child;
    emitter.Targets[1].Entity = child;
    w1.AddComponentImmediate(e, emitter);

    ASSERT_TRUE(Scene::WriteSceneFile(w1, scenePath, Scene::SceneWriteOptions{}));

    std::string saved;
    ASSERT_TRUE(ReadFile(scenePath, saved));
    EXPECT_NE(saved.find("ParticleEmitter3D.Amount = 64"), std::string::npos) << saved;
    EXPECT_NE(saved.find("ParticleEmitter3D.Dimension = World2D"), std::string::npos) << saved;
    EXPECT_NE(saved.find("ParticleEmitter3D.Stack = "), std::string::npos) << saved;
    EXPECT_NE(saved.find("ParticleEmitter3D.SubEmitters2.Emitter = "), std::string::npos) << saved;
    EXPECT_NE(saved.find("ParticleEmitter3D.Targets1.Entity = "), std::string::npos) << saved;

    ECS::World w2;
    const auto readResult = Scene::ReadSceneInto(w2, scenePath, Scene::SceneReadOptions{});
    ASSERT_TRUE(readResult)
        << readResult.Error->message;

    const auto loadedEntity = FindByTag(w2, "gpup");
    const auto loadedChild = FindByTag(w2, "kid");
    ASSERT_TRUE(loadedEntity.IsValid());
    ASSERT_TRUE(loadedChild.IsValid());
    const auto* loadedEmitter = w2.GetComponent<Components::ParticleEmitter3D>(loadedEntity);
    ASSERT_NE(loadedEmitter, nullptr);

    EXPECT_EQ(loadedEmitter->Stack.ToGuid(), stack);
    EXPECT_EQ(loadedEmitter->Emitting, emitter.Emitting);
    EXPECT_EQ(loadedEmitter->Amount, emitter.Amount);
    EXPECT_FLOAT_EQ(loadedEmitter->PrewarmSeconds, emitter.PrewarmSeconds);
    EXPECT_FLOAT_EQ(loadedEmitter->SimulationSpeed, emitter.SimulationSpeed);
    EXPECT_EQ(loadedEmitter->Dimension, emitter.Dimension);
    EXPECT_EQ(loadedEmitter->LocalSpace, emitter.LocalSpace);
    EXPECT_EQ(loadedEmitter->TicksPerSecond, emitter.TicksPerSecond);
    EXPECT_EQ(loadedEmitter->Interpolate, emitter.Interpolate);
    EXPECT_EQ(loadedEmitter->Seed, emitter.Seed);
    EXPECT_EQ(loadedEmitter->SubEmitters[2].Emitter, loadedChild);
    for (const uint32 slot : {0u, 1u, 3u})
        EXPECT_FALSE(loadedEmitter->SubEmitters[slot].Emitter.IsValid()) << slot;
    EXPECT_EQ(loadedEmitter->Targets[1].Entity, loadedChild);
    for (const uint32 slot : {0u, 2u, 3u})
        EXPECT_FALSE(loadedEmitter->Targets[slot].Entity.IsValid()) << slot;
}

TEST(SceneIO, Save_EntitySectionsFollowHierarchyDepthFirstNotLexicalTagOrder)
{
    const auto scenePath = MakeTempPath("hierarchy_order.scene");

    ECS::World w;
    const ECS::EntityHandle parent = w.CreateEntity();
    const ECS::EntityHandle child = w.CreateEntity();
    ASSERT_TRUE(parent.IsValid() && child.IsValid());

    w.AddComponentImmediate(parent, Components::MakeSceneEntityTag("zzz"));
    w.AddComponentImmediate(child, Components::MakeSceneEntityTag("aaa"));

    Components::HierarchyOrder ho{};
    ho.order = 0;
    w.AddComponentImmediate(parent, ho);

    Components::HierarchyOrder hc{};
    hc.order = 0;
    w.AddComponentImmediate(child, hc);

    Components::Parent p{};
    p.Entity = parent;
    w.AddComponentImmediate(child, p);

    ASSERT_TRUE(Scene::WriteSceneFile(w, scenePath, Scene::SceneWriteOptions{}));

    std::string saved;
    ASSERT_TRUE(ReadFile(scenePath, saved));
    // Match prefix only — child entity blocks include `parent="..."` after the id attr.
    const size_t posParent = saved.find("[entity id=\"zzz\"");
    const size_t posChild = saved.find("[entity id=\"aaa\"");
    ASSERT_NE(posParent, std::string::npos);
    ASSERT_NE(posChild, std::string::npos);
    EXPECT_LT(posParent, posChild) << ".scene entity sections should depth-first traverse (parent before child), "
                                      "not sort lexically by SceneEntityTag (which would put aaa before zzz)";
}

TEST(SceneIO, Save_PreservesLeadingCommentBlock)
{
    const auto scenePath = MakeTempPath("preserve_comment.scene");
    const std::string initial =
        "; Top comment\n"
        "; Another comment\n"
        "\n"
        "[scene name=\"Old\" version=1]\n"
        "\n"
        "[entity id=\"root\"]\n"
        "Name.value = \"Root\"\n";
    ASSERT_TRUE(WriteFile(scenePath, initial));

    ECS::World w;
    const ECS::EntityHandle e = w.CreateEntity();
    ASSERT_TRUE(e.IsValid());
    w.AddComponentImmediate(e, Components::MakeSceneEntityTag("root"));
    Components::Name nm{};
    std::memset(nm.value, 0, sizeof(nm.value));
    std::memcpy(nm.value, "Root", 4);
    w.AddComponentImmediate(e, nm);

    ASSERT_TRUE(Scene::WriteSceneFile(w, scenePath, Scene::SceneWriteOptions{}));

    std::string saved;
    ASSERT_TRUE(ReadFile(scenePath, saved));
    EXPECT_TRUE(saved.rfind("; Top comment", 0) == 0);
}

TEST(SceneIO, Validate_DuplicateEntityIdFailsLoad)
{
    const auto scenePath = MakeTempPath("dupe.scene");
    const std::string src =
        "[scene name=\"Dupe\" version=1]\n"
        "\n"
        "[entity id=\"a\"]\n"
        "[entity id=\"a\"]\n";
    ASSERT_TRUE(WriteFile(scenePath, src));

    ECS::World world;
    EXPECT_FALSE(Scene::ReadSceneInto(world, scenePath, Scene::SceneReadOptions{}));
}

TEST(SceneIO, Validate_CycleFailsLoad)
{
    const auto scenePath = MakeTempPath("cycle.scene");
    const std::string src =
        "[scene name=\"Cycle\" version=1]\n"
        "\n"
        "[entity id=\"a\" parent=\"b\"]\n"
        "[entity id=\"b\" parent=\"a\"]\n";
    ASSERT_TRUE(WriteFile(scenePath, src));

    ECS::World world;
    EXPECT_FALSE(Scene::ReadSceneInto(world, scenePath, Scene::SceneReadOptions{}));
}

TEST(SceneIO, PrefabInstance_InstantiatesWithPrefixAndOverrides)
{
    const auto dir = std::filesystem::temp_directory_path() / "GameEngine_SceneIOTests";
    const auto bpPath = (dir / "bp.prefab").lexically_normal();
    const auto scenePath = (dir / "bp_scene.scene").lexically_normal();

    const std::string bp =
        "[prefab name=\"BP\" version=1]\n"
        "\n"
        "[entity id=\"root\"]\n"
        "Name.value = \"BP\"\n"
        "\n"
        "[entity id=\"child\" parent=\"root\"]\n"
        "Name.value = \"Child\"\n";
    ASSERT_TRUE(WriteFile(bpPath, bp));

    const std::string scene =
        "[scene name=\"S\" version=1]\n"
        "[resource id=\"bp\" path=\"bp.prefab\"]\n"
        "\n"
        "[prefab id=\"inst\" source=\"bp\"]\n"
        "Transform.position = (5, 0, 0)\n";
    ASSERT_TRUE(WriteFile(scenePath, scene));

    ECS::World world;
    ASSERT_TRUE(Scene::ReadSceneInto(world, scenePath, Scene::SceneReadOptions{}));

    auto inst = FindByTag(world, "inst");
    auto instChild = FindByTag(world, "inst.child");
    ASSERT_TRUE(inst.IsValid());
    ASSERT_TRUE(instChild.IsValid());

    auto* p = world.GetComponent<Components::Parent>(instChild);
    ASSERT_NE(p, nullptr);
    EXPECT_EQ(p->Entity, inst);
}

TEST(SceneIO, Save_PreservesPrefabInstanceAndRemovalDirectives)
{
    const auto dir = std::filesystem::temp_directory_path() / "GameEngine_SceneIOTests";
    const auto bpPath = (dir / "bp_remove.prefab").lexically_normal();
    const auto scenePath = (dir / "bp_remove_scene.scene").lexically_normal();
    const auto outPath = (dir / "bp_remove_scene_out.scene").lexically_normal();

    const std::string bp =
        "[prefab name=\"BP\" version=1]\n"
        "\n"
        "[entity id=\"root\"]\n"
        "Name.value = \"BP\"\n"
        "DebugMarker.value = 1\n"
        "\n"
        "[entity id=\"child\" parent=\"root\"]\n"
        "Name.value = \"Child\"\n";
    ASSERT_TRUE(WriteFile(bpPath, bp));

    const std::string scene =
        "[scene name=\"S\" version=1]\n"
        "[resource id=\"bp\" path=\"bp_remove.prefab\"]\n"
        "\n"
        "[prefab id=\"inst\" source=\"bp\"]\n"
        "-DebugMarker\n";
    ASSERT_TRUE(WriteFile(scenePath, scene));

    ECS::World world;
    // The saver writes an instance's source path from the asset database.
    FakeAssetResolver resolver;
    resolver.SetRoot(dir);
    Scene::SceneReadOptions loadOptions{};
    loadOptions.AssetResolver = &resolver;
    ASSERT_TRUE(Scene::ReadSceneInto(world, scenePath, loadOptions));

    // Save back out and ensure we didn't flatten the prefab's child entities and we kept removals.
    Scene::SceneWriteOptions so{};
    so.preservePrefabInstances = true;
    so.assetResolver = &resolver;
    ASSERT_TRUE(Scene::WriteSceneFile(world, outPath, so));

    std::string saved;
    ASSERT_TRUE(ReadFile(outPath, saved));
    EXPECT_NE(saved.find("[prefab id=\"inst\""), std::string::npos);
    EXPECT_NE(saved.find("-DebugMarker"), std::string::npos);
    EXPECT_EQ(saved.find("[entity id=\"inst.child\""), std::string::npos);
}

// Writes the prefab `prefabFile` and the scene `sceneFile` under the test folder, loads the scene
// through `resolver` into `world`, saves it with its instances to `<sceneFile stem>_out.scene`, and
// loads that into `reloaded`. `savedText` receives the saved file.
static void LoadSaveAndReloadPrefabScene(const std::vector<std::pair<std::string, std::string>>& prefabs,
                                         const std::string& sceneFile, const std::string& scene,
                                         FakeAssetResolver& resolver, ECS::World& world,
                                         const std::function<void(ECS::World&)>& edit, ECS::World& reloaded,
                                         std::string& savedText)
{
    for (const auto& [file, text] : prefabs)
        ASSERT_TRUE(WriteFile(MakeTempPath(file.c_str()), text));
    const auto scenePath = MakeTempPath(sceneFile.c_str());
    ASSERT_TRUE(WriteFile(scenePath, scene));
    resolver.SetRoot(scenePath.parent_path());
    Scene::SceneReadOptions loadOptions{};
    loadOptions.AssetResolver = &resolver;
    const auto readResult = Scene::ReadSceneInto(world, scenePath, loadOptions);
    ASSERT_TRUE(readResult) << readResult.Error->message;
    edit(world);

    const auto outPath = MakeTempPath((scenePath.stem().string() + "_out.scene").c_str());
    std::filesystem::remove(outPath);
    Scene::SceneWriteOptions saveOptions{};
    saveOptions.preservePrefabInstances = true;
    saveOptions.assetResolver = &resolver;
    const auto writeResult = Scene::WriteSceneFile(world, outPath, saveOptions);
    ASSERT_TRUE(writeResult) << writeResult.Error->message;
    ASSERT_TRUE(ReadFile(outPath, savedText));
    const auto readResult2 = Scene::ReadSceneInto(reloaded, outPath, loadOptions);
    ASSERT_TRUE(readResult2)
        << readResult2.Error->message << "\n"
        << savedText;
}

// Saves the `reloaded` world of LoadSaveAndReloadPrefabScene over the file that it came from.
static std::string SaveReloadedPrefabScene(ECS::World& reloaded, const std::string& sceneFile, FakeAssetResolver& resolver)
{
    const auto outPath = MakeTempPath((std::filesystem::path(sceneFile).stem().string() + "_out.scene").c_str());
    EXPECT_TRUE(Scene::WriteSceneFile(reloaded, outPath, {.assetResolver = &resolver}));
    std::string saved;
    EXPECT_TRUE(ReadFile(outPath, saved));
    return saved;
}

// The ids of all entities, as the Hierarchy lists them with every row open.
static std::vector<std::string> IdsInHierarchyOrder(ECS::World& world)
{
    std::vector<ECS::EntityHandle> rows;
    world.Query<ECS::Read<Components::SceneEntityTag>>().IncludeDisabled().Each(
        [&rows](ECS::EntityHandle entity, const Components::SceneEntityTag&) { rows.push_back(entity); });
    std::sort(rows.begin(), rows.end(), [&world](ECS::EntityHandle a, ECS::EntityHandle b)
              { return Components::PrecedesInHierarchy(world, a, b); });
    std::vector<std::string> ids;
    for (const ECS::EntityHandle row : rows)
        ids.emplace_back(world.GetComponent<Components::SceneEntityTag>(row)->View());
    return ids;
}

static const std::vector<std::pair<std::string, std::string>> kPlacesPrefab = {
    {"places_crate.prefab", "[prefab version=1]\n[entity id=\"root\"]\n[entity id=\"lid\" parent=\"root\"]\n"}};
static const std::string kPlacesScene = "[scene name=\"S\" version=1]\n[resource id=\"p\" path=\"places_crate.prefab\"]\n";

// The sections of a file stand in the order of the Hierarchy, and a load follows it, so a save adds no place.
TEST(SceneIO, Save_AFileInTheOrderOfTheHierarchyGetsNoPlaces)
{
    FakeAssetResolver resolver;
    ECS::World world;
    ECS::World reloaded;
    std::string saved;
    LoadSaveAndReloadPrefabScene(kPlacesPrefab, "places_none.scene",
                                 kPlacesScene + "[entity id=\"house\"]\n[entity id=\"door\" parent=\"house\"]\n"
                                                "[entity id=\"window\" parent=\"house\"]\n[entity id=\"road\"]\n"
                                                "[prefab id=\"chest\" source=\"p\" parent=\"house\"]\n"
                                                "[prefab id=\"crate\" source=\"p\"]\n",
                                 resolver, world, [](ECS::World&) {}, reloaded, saved);
    EXPECT_EQ(saved.find("HierarchyOrder"), std::string::npos) << saved;
    EXPECT_EQ(IdsInHierarchyOrder(reloaded), (std::vector<std::string>{"house", "door", "window", "chest", "chest.lid",
                                                                       "road", "crate", "crate.lid"}))
        << saved;
    EXPECT_EQ(SaveReloadedPrefabScene(reloaded, "places_none.scene", resolver), saved);
}

// A person drags the rows under the house into each order that they can have. The file holds the [prefab] sections
// behind the [entity] ones, and the next open lists the rows in the order of the drag.
TEST(SceneIO, Save_EachOrderOfTheRowsStaysThroughALoad)
{
    std::vector<std::string> order = {"bed", "chest", "crate", "desk"};
    do
    {
        SCOPED_TRACE(::testing::PrintToString(order));
        FakeAssetResolver resolver;
        ECS::World world;
        ECS::World reloaded;
        std::string saved;
        LoadSaveAndReloadPrefabScene(kPlacesPrefab, "places_each.scene",
                                     kPlacesScene + "[entity id=\"house\"]\n[entity id=\"bed\" parent=\"house\"]\n"
                                                    "[entity id=\"desk\" parent=\"house\"]\n"
                                                    "[prefab id=\"chest\" source=\"p\" parent=\"house\"]\n"
                                                    "[prefab id=\"crate\" source=\"p\" parent=\"house\"]\n",
                                     resolver, world,
                                     [&order](ECS::World& w) {
                                         std::int32_t place = 0;
                                         for (const std::string& id : order)
                                             w.AddComponentImmediate(FindByTag(w, id), Components::HierarchyOrder{place++});
                                     },
                                     reloaded, saved);
        std::vector<std::string> expected = {"house"};
        for (const std::string& id : order)
        {
            expected.push_back(id);
            if (id.starts_with('c'))
                expected.push_back(id + ".lid");
        }
        EXPECT_EQ(IdsInHierarchyOrder(reloaded), expected) << saved;
        EXPECT_EQ(SaveReloadedPrefabScene(reloaded, "places_each.scene", resolver), saved);
    } while (std::next_permutation(order.begin(), order.end()));
}

// The file has no section for the parts of an instance, so it holds the places of the objects that stand among them. A
// person drags the two objects to each pair of rows. The scene can also remove a part of the instance.
TEST(SceneIO, Save_ObjectsAmongThePartsOfAnInstanceStayThere)
{
    const auto isPart = [](const std::string& id) { return id.starts_with("box."); };
    for (const bool hasArm : {true, false})
    {
        std::vector<std::string> order = {"box.lid", "box.tray", "coin", "gem"};
        if (hasArm)
            order.insert(order.begin(), "box.arm");
        do
        {
            // The prefab says how its parts follow each other: arm, lid, tray.
            std::vector<std::string> parts;
            std::ranges::copy_if(order, std::back_inserter(parts), isPart);
            if (!std::ranges::is_sorted(parts))
                continue;
            SCOPED_TRACE(::testing::PrintToString(order));
            FakeAssetResolver resolver;
            ECS::World world;
            ECS::World reloaded;
            std::string saved;
            LoadSaveAndReloadPrefabScene(
                {{"places_box.prefab", "[prefab version=1]\n[entity id=\"root\"]\n[entity id=\"arm\" parent=\"root\"]\n"
                                       "[entity id=\"lid\" parent=\"root\"]\n[entity id=\"tray\" parent=\"root\"]\n"}},
                "places_parts.scene",
                std::string("[scene name=\"S\" version=1]\n[resource id=\"p\" path=\"places_box.prefab\"]\n"
                            "[entity id=\"coin\" parent=\"box\"]\n[entity id=\"gem\" parent=\"box\"]\n"
                            "[prefab id=\"box\" source=\"p\"]\n") +
                    (hasArm ? "" : "-entity arm\n"),
                resolver, world,
                [&order](ECS::World& w) {
                    std::int32_t place = 0;
                    for (const std::string& id : order)
                        w.AddComponentImmediate(FindByTag(w, id), Components::HierarchyOrder{place++});
                },
                reloaded, saved);
            std::vector<std::string> expected = order;
            expected.insert(expected.begin(), "box");
            EXPECT_EQ(IdsInHierarchyOrder(reloaded), expected) << saved;
            EXPECT_EQ(SaveReloadedPrefabScene(reloaded, "places_parts.scene", resolver), saved);
        } while (std::next_permutation(order.begin(), order.end()));
    }
}

// The prefab gets more parts while no scene is open. An object that stands behind all parts stays behind the new ones, and
// one between two parts keeps its row.
TEST(SceneIO, Load_AnObjectBehindAllPartsStaysLastWhenThePrefabHasMoreParts)
{
    const std::string prefab = "[prefab version=1]\n[entity id=\"root\"]\n[entity id=\"lid\" parent=\"root\"]\n"
                               "[entity id=\"tray\" parent=\"root\"]\n";
    FakeAssetResolver resolver;
    ECS::World world;
    ECS::World reloaded;
    std::string saved;
    LoadSaveAndReloadPrefabScene({{"places_grown.prefab", prefab}}, "places_grown.scene",
                                 "[scene name=\"S\" version=1]\n[resource id=\"p\" path=\"places_grown.prefab\"]\n"
                                 "[entity id=\"gem\" parent=\"box.lid\"]\n"
                                 "[entity id=\"coin\" parent=\"box\"]\nHierarchyOrder.order = 10\n"
                                 "[entity id=\"flag\" parent=\"box\"]\nHierarchyOrder.order = 30\n"
                                 "[prefab id=\"box\" source=\"p\"]\n",
                                 resolver, world, [](ECS::World&) {}, reloaded, saved);
    EXPECT_EQ(IdsInHierarchyOrder(reloaded),
              (std::vector<std::string>{"box", "box.lid", "gem", "coin", "box.tray", "flag"}))
        << saved;
    EXPECT_EQ(SaveReloadedPrefabScene(reloaded, "places_grown.scene", resolver), saved);

    ASSERT_TRUE(WriteFile(MakeTempPath("places_grown.prefab"), prefab + "[entity id=\"knob\" parent=\"lid\"]\n"
                                                                        "[entity id=\"hinge\" parent=\"root\"]\n"));
    ECS::World opened;
    const auto readResult = Scene::ReadSceneInto(opened, MakeTempPath("places_grown_out.scene"), {.AssetResolver = &resolver});
    ASSERT_TRUE(readResult) << readResult.Error->message;
    EXPECT_EQ(IdsInHierarchyOrder(opened), (std::vector<std::string>{"box", "box.lid", "box.lid.knob", "gem", "coin",
                                                                     "box.tray", "box.hinge", "flag"}))
        << saved;
    EXPECT_EQ(SaveReloadedPrefabScene(opened, "places_grown.scene", resolver), saved);
}

// Each prefab numbers its parts by its own file, so an instance lists them as the prefab does when it is open alone.
TEST(SceneIO, Load_ThePartsOfANestedPrefabStandAsInItsFile)
{
    const struct
    {
        const char* Name;
        std::vector<std::pair<std::string, std::string>> Prefabs;
        std::vector<std::string> Expected;
    } cases[] = {
        {"the place of the root in its own file is not the place of an instance",
         {{"places_box.prefab", "[prefab version=1]\n[entity id=\"root\"]\nHierarchyOrder.order = 0\n"},
          {"places_outer.prefab", "[prefab version=1]\n[resource id=\"b\" path=\"places_box.prefab\"]\n[entity id=\"root\"]\n"
                                  "[entity id=\"front\" parent=\"root\"]\n"
                                  "[entity id=\"back\" parent=\"root\"]\nHierarchyOrder.order = 30\n"
                                  "[prefab id=\"one\" source=\"b\" parent=\"root\"]\nHierarchyOrder.order = 10\n"
                                  "[prefab id=\"two\" source=\"b\" parent=\"root\"]\n"}},
         {"shelf", "shelf.front", "shelf.one", "shelf.two", "shelf.back"}},
        {"an object of a variant stands in front of a part of its base",
         {{"places_base.prefab", "[prefab version=1]\n[entity id=\"root\"]\n[entity id=\"left\" parent=\"root\"]\n"
                                 "[entity id=\"right\" parent=\"root\"]\n"},
          {"places_outer.prefab", "[prefab version=1]\n[resource id=\"b\" path=\"places_base.prefab\"]\n"
                                  "[prefab id=\"root\" source=\"b\"]\n"
                                  "[entity id=\"own\" parent=\"root\"]\nHierarchyOrder.order = 0\n"}},
         {"shelf", "shelf.own", "shelf.left", "shelf.right"}},
    };
    for (const auto& [name, prefabs, expected] : cases)
    {
        SCOPED_TRACE(name);
        FakeAssetResolver resolver;
        ECS::World world;
        ECS::World reloaded;
        std::string saved;
        LoadSaveAndReloadPrefabScene(prefabs, "places_nested.scene",
                                     "[scene name=\"S\" version=1]\n[resource id=\"p\" path=\"places_outer.prefab\"]\n"
                                     "[prefab id=\"shelf\" source=\"p\"]\n",
                                     resolver, world, [](ECS::World&) {}, reloaded, saved);
        EXPECT_EQ(IdsInHierarchyOrder(world), expected);
        EXPECT_EQ(IdsInHierarchyOrder(reloaded), expected) << saved;
    }
}

// A script, a spawn or a tool makes an object and an instance without a HierarchyOrder. They stand last, and the file
// says so with a place line where the order of its sections does not tell it. The save gives them no component.
TEST(SceneIO, Save_WhatHasNoPlaceInTheWorldIsSavedLast)
{
    FakeAssetResolver resolver;
    ECS::World world;
    ECS::World reloaded;
    std::string saved;
    LoadSaveAndReloadPrefabScene(
        kPlacesPrefab, "places_made.scene",
        kPlacesScene + "[entity id=\"road\"]\n[prefab id=\"crate\" source=\"p\"]\n", resolver, world,
        [](ECS::World& w)
        {
            w.RemoveComponentImmediate<Components::HierarchyOrder>(FindByTag(w, "crate"));
            w.AddComponentImmediate(w.CreateEntity(), Components::MakeSceneEntityTag("made"));
        },
        reloaded, saved);

    const std::vector<std::string> rows{"road", "crate", "crate.lid", "made"};
    ASSERT_EQ(IdsInHierarchyOrder(world), rows);
    EXPECT_EQ(IdsInHierarchyOrder(reloaded), rows) << saved;
    for (const char* const id : {"crate", "made"})
        EXPECT_FALSE(world.HasComponent<Components::HierarchyOrder>(FindByTag(world, id))) << id;
}

// An edit to a child of an instance is saved as an override at the child's address, so it survives
// a save and a load, and the child is not written as an entity of the scene.
TEST(SceneIO, PrefabInstanceChildEditSurvivesSaveAndLoad)
{
    FakeAssetResolver resolver;
    ECS::World world;
    ECS::World reloaded;
    std::string saved;
    LoadSaveAndReloadPrefabScene(
        {{"child_edit.prefab", "[prefab version=1]\n"
                               "[entity id=\"root\"]\n"
                               "Name.value = \"Crate\"\n"
                               "[entity id=\"lid\" parent=\"root\"]\n"
                               "Name.value = \"Lid\"\n"
                               "Transform.position = (0, 1, 0)\n"}},
        "child_edit.scene",
        "[scene name=\"S\" version=1]\n"
        "[resource id=\"p\" path=\"child_edit.prefab\"]\n"
        "[prefab id=\"crate2\" source=\"p\"]\n"
        "Transform.position = (5, 0, 0)\n",
        resolver, world,
        [](ECS::World& w) {
            auto* lid = w.GetComponentForWrite<Components::Transform>(FindByTag(w, "crate2.lid"));
            ASSERT_NE(lid, nullptr);
            lid->Translate(0.0f, 1.0f, 0.0f);
        },
        reloaded, saved);

    EXPECT_EQ(saved.find("[entity id=\"crate2.lid\""), std::string::npos) << saved;
    const auto* lid = reloaded.GetComponent<Components::Transform>(FindByTag(reloaded, "crate2.lid"));
    ASSERT_NE(lid, nullptr) << saved;
    EXPECT_DOUBLE_EQ(lid->GetPosition().Y, 2.0) << saved;
}

// A child's material that the instance clears is saved as a cleared override and stays cleared
// after a load, rather than coming back from the prefab.
TEST(SceneIO, PrefabInstanceChildClearedMaterialStaysClearedAfterSaveAndLoad)
{
    FakeAssetResolver resolver;
    ECS::World world;
    ECS::World reloaded;
    std::string saved;
    LoadSaveAndReloadPrefabScene(
        {{"cleared_material.prefab",
          "[prefab version=1]\n"
          "[entity id=\"root\"]\n"
          "Name.value = \"Crate\"\n"
          "[entity id=\"lid\" parent=\"root\"]\n"
          "Name.value = \"Lid\"\n"
          "MeshRenderer.material = [path=\"Materials/Oak.material\" guid=\"aaaaaaaa-bbbb-cccc-dddd-eeeeeeeeeeee\"]\n"}},
        "cleared_material.scene",
        "[scene name=\"S\" version=1]\n"
        "[resource id=\"p\" path=\"cleared_material.prefab\"]\n"
        "[prefab id=\"crate\" source=\"p\"]\n",
        resolver, world,
        [](ECS::World& w) {
            auto* renderer = w.GetComponentForWrite<Components::MeshRenderer>(FindByTag(w, "crate.lid"));
            ASSERT_NE(renderer, nullptr);
            ASSERT_FALSE(renderer->materialAssetGuid.IsNull());
            renderer->materialAssetGuid.Clear();
        },
        reloaded, saved);

    EXPECT_NE(saved.find("lid/MeshRenderer.material = 0\n"), std::string::npos) << saved;
    const auto* renderer = reloaded.GetComponent<Components::MeshRenderer>(FindByTag(reloaded, "crate.lid"));
    ASSERT_NE(renderer, nullptr) << saved;
    EXPECT_TRUE(renderer->materialAssetGuid.IsNull()) << saved;
}

// A plain save writes no line for a terrain without water, so the instance has to say that it cleared the level.
TEST(SceneIO, PrefabInstanceClearedSeaLevelStaysClearedAfterSaveAndLoad)
{
    FakeAssetResolver resolver;
    ECS::World world;
    ECS::World reloaded;
    std::string saved;
    LoadSaveAndReloadPrefabScene(
        {{"sea_level.prefab",
          "[prefab version=1]\n"
          "[entity id=\"root\"]\n"
          "Name.value = \"Island\"\n"
          "Terrain.seaLevel = 12\n"}},
        "sea_level.scene",
        "[scene name=\"S\" version=1]\n"
        "[resource id=\"p\" path=\"sea_level.prefab\"]\n"
        "[prefab id=\"island\" source=\"p\"]\n",
        resolver, world,
        [](ECS::World& w) {
            auto* terrain = w.GetComponentForWrite<Components::Terrain>(FindByTag(w, "island"));
            ASSERT_NE(terrain, nullptr);
            ASSERT_EQ(terrain->SeaLevel, 12.0f);
            terrain->SeaLevel = Components::kNoTerrainSeaLevel;
        },
        reloaded, saved);

    const auto* terrain = reloaded.GetComponent<Components::Terrain>(FindByTag(reloaded, "island"));
    ASSERT_NE(terrain, nullptr) << saved;
    EXPECT_EQ(terrain->SeaLevel, Components::kNoTerrainSeaLevel) << saved;
}

// Writes the prefab files and the scene under the test folder and loads the scene; returns the load
// error (empty when the load succeeds). `report` receives the load report.
static Scene::SceneIOError LoadPrefabSceneError(const std::vector<std::pair<std::string, std::string>>& prefabs,
                                        const std::string& sceneFile, const std::string& scene,
                                        ECS::World& world, Scene::SceneDegradation* report = nullptr)
{
    for (const auto& [file, text] : prefabs)
        EXPECT_TRUE(WriteFile(MakeTempPath(file.c_str()), text));
    const auto scenePath = MakeTempPath(sceneFile.c_str());
    EXPECT_TRUE(WriteFile(scenePath, scene));
    Scene::SceneInstantiateResult loaded = Scene::ReadSceneInto(world, scenePath);
    if (report)
        *report = std::move(loaded.Degradation);
    return loaded.Error.value_or(Scene::SceneIOError{});
}

static std::string EntityName(ECS::World& world, ECS::EntityHandle h)
{
    const auto* name = world.GetComponent<Components::Name>(h);
    return name ? std::string(name->View()) : std::string();
}

static const char* const kOverrideKindsPrefab = "[prefab version=1]\n"
                                                "[entity id=\"root\"]\n"
                                                "Name.value = \"Crate\"\n"
                                                "[entity id=\"lid\" parent=\"root\"]\n"
                                                "Name.value = \"Lid\"\n"
                                                "DebugMarker.value = 1\n"
                                                "[entity id=\"handle\" parent=\"lid\"]\n"
                                                "Name.value = \"Handle\"\n"
                                                "[entity id=\"hinge\" parent=\"root\"]\n"
                                                "Name.value = \"Hinge\"\n";

// Each of the five override kinds on a child of an instance is saved in its one spelling and
// survives a load: a changed field, an added component, a removed component, an entity added under
// a child, and a removed child.
TEST(SceneIO, PrefabInstanceOverridesOfEveryKindRoundTrip)
{
    FakeAssetResolver resolver;
    ECS::World world;
    ECS::World reloaded;
    std::string saved;
    LoadSaveAndReloadPrefabScene(
        {{"override_kinds.prefab", kOverrideKindsPrefab}}, "override_kinds.scene",
        "[scene name=\"S\" version=1]\n"
        "[resource id=\"p\" path=\"override_kinds.prefab\"]\n"
        "[prefab id=\"crate2\" source=\"p\"]\n",
        resolver, world,
        [](ECS::World& w) {
            const ECS::EntityHandle lid = FindByTag(w, "crate2.lid");
            w.AddComponentImmediate(lid, MakeName("Lid 2"));
            w.RemoveComponentImmediate<DebugMarker>(lid);
            w.AddComponentImmediate(FindByTag(w, "crate2.hinge"), DebugMarker{3.0f});
            w.DestroyEntityImmediate(FindByTag(w, "crate2.lid.handle"));
            const ECS::EntityHandle rope = w.CreateEntity();
            w.AddComponentImmediate(rope, MakeName("Rope"));
            w.AddComponentImmediate(rope, Components::Parent{lid});
        },
        reloaded, saved);

    EXPECT_NE(saved.find("lid/Name.value = \"Lid 2\"\n"), std::string::npos) << saved;
    EXPECT_NE(saved.find("+hinge/DebugMarker\nhinge/DebugMarker.value = 3"), std::string::npos) << saved;
    EXPECT_NE(saved.find("-lid/DebugMarker\n"), std::string::npos) << saved;
    EXPECT_NE(saved.find("-entity lid.handle\n"), std::string::npos) << saved;
    EXPECT_NE(saved.find("[entity id=\"rope\" parent=\"crate2.lid\"]"), std::string::npos) << saved;
    EXPECT_EQ(saved.find("hinge/Name"), std::string::npos) << "a field equal to the prefab's writes no line\n" << saved;

    const ECS::EntityHandle lid = FindByTag(reloaded, "crate2.lid");
    EXPECT_EQ(EntityName(reloaded, lid), "Lid 2");
    EXPECT_EQ(reloaded.GetComponent<DebugMarker>(lid), nullptr);
    const auto* marker = reloaded.GetComponent<DebugMarker>(FindByTag(reloaded, "crate2.hinge"));
    ASSERT_NE(marker, nullptr) << saved;
    EXPECT_FLOAT_EQ(marker->value, 3.0f);
    EXPECT_FALSE(FindByTag(reloaded, "crate2.lid.handle").IsValid()) << saved;
    const auto* ropeParent = reloaded.GetComponent<Components::Parent>(FindByTag(reloaded, "rope"));
    ASSERT_NE(ropeParent, nullptr) << saved;
    EXPECT_EQ(ropeParent->Entity, lid);
}

// A component with no fields added to an instance saves as its "+" line alone and survives a load.
TEST(SceneIO, PrefabInstanceAddedTagComponentRoundTrips)
{
    FakeAssetResolver resolver;
    ECS::World world;
    ECS::World reloaded;
    std::string saved;
    LoadSaveAndReloadPrefabScene(
        {{"added_tag.prefab", kOverrideKindsPrefab}}, "added_tag.scene",
        "[scene name=\"S\" version=1]\n"
        "[resource id=\"p\" path=\"added_tag.prefab\"]\n"
        "[prefab id=\"crate2\" source=\"p\"]\n",
        resolver, world,
        [](ECS::World& w) {
            w.AddComponentImmediate(FindByTag(w, "crate2.hinge"), Components::TemplateGroundPlaceholder{});
        },
        reloaded, saved);

    EXPECT_NE(saved.find("+hinge/TemplateGroundPlaceholder\n"), std::string::npos) << saved;
    EXPECT_EQ(saved.find("\nhinge/TemplateGroundPlaceholder"), std::string::npos) << saved;
    EXPECT_TRUE(reloaded.HasComponent<Components::TemplateGroundPlaceholder>(FindByTag(reloaded, "crate2.hinge")))
        << saved;
}

// Two components of a game have one short name. An instance adds one and removes the other: both lines have the full
// name of their component, and the load reads them.
TEST(SceneIO, AnAddedAndARemovedComponentWithOneShortNameRoundTrip)
{
    const TestUtils::ScopedGameModule game;
    const ECS::Test::RelayoutComponent combat = game.AddComponent("SceneIOCombat::SceneIOShield");
    const ECS::Test::RelayoutComponent vehicles = game.AddComponent("SceneIOVehicles::SceneIOShield");
    FakeAssetResolver resolver;
    ECS::World world;
    ECS::World reloaded;
    std::string saved;
    LoadSaveAndReloadPrefabScene(
        {{"full_names.prefab", "[prefab version=1]\n"
                               "[entity id=\"root\"]\n"
                               "Name.value = \"Crate\"\n"
                               "[entity id=\"lid\" parent=\"root\"]\n"
                               "SceneIOVehicles::SceneIOShield.Value = 2\n"}},
        "full_names.scene",
        "[scene name=\"S\" version=1]\n"
        "[resource id=\"p\" path=\"full_names.prefab\"]\n"
        "[prefab id=\"crate\" source=\"p\"]\n",
        resolver, world,
        [&combat, &vehicles](ECS::World& w)
        {
            const ECS::EntityHandle lid = FindByTag(w, "crate.lid");
            EXPECT_EQ(vehicles.Get(w, lid), std::vector<float>{2.0f});
            EXPECT_TRUE(combat.Set(w, lid, {5.0f}));
            EXPECT_TRUE(w.RemoveComponentByTypeIdImmediate(lid, vehicles.Id()));
        },
        reloaded, saved);

    EXPECT_NE(saved.find("\n+lid/SceneIOCombat::SceneIOShield\n"), std::string::npos) << saved;
    EXPECT_NE(saved.find("\n-lid/SceneIOVehicles::SceneIOShield\n"), std::string::npos) << saved;
    const ECS::EntityHandle lid = FindByTag(reloaded, "crate.lid");
    EXPECT_EQ(combat.Get(reloaded, lid), std::vector<float>{5.0f}) << saved;
    EXPECT_FALSE(reloaded.HasComponent(lid, vehicles.Id())) << saved;
}

// A script reload moves a component to another namespace. The instances in the world keep the old type, and the prefab
// gives its component to the new one. A save writes only the value that an instance changed, and after a restart each
// value is on the new component.
TEST(SceneIO, AReloadThatMovesAComponentOfAPrefabWritesNoOverride)
{
    struct Case
    {
        std::string_view Module;
        std::string Old;
        std::string Moved;
    };
    for (const Case& game : {Case{"ScopedGameModule", "SceneIOCombat::SceneIOMoved", "SceneIOVitals::SceneIOMoved"},
                             Case{ECS::kManagedModuleId, "SceneIOCombat.SceneIOMoved", "SceneIOVitals.SceneIOMoved"}})
    {
        SCOPED_TRACE(game.Module);
        FakeAssetResolver resolver;
        const auto prefabPath = MakeTempPath("moved_component.prefab");
        const auto scenePath = MakeTempPath("moved_component.scene");
        resolver.SetRoot(scenePath.parent_path());
        ASSERT_TRUE(WriteFile(prefabPath, "[prefab version=1]\n[entity id=\"root\"]\nSceneIOMoved.Value = 3\n"));
        ASSERT_TRUE(WriteFile(scenePath, "[scene name=\"S\" version=1]\n"
                                         "[resource id=\"p\" path=\"moved_component.prefab\"]\n"
                                         "[prefab id=\"guard\" source=\"p\"]\n"
                                         "[prefab id=\"captain\" source=\"p\"]\n"
                                         "SceneIOMoved.Value = 5\n"));
        Scene::SceneReadOptions readOptions{};
        readOptions.AssetResolver = &resolver;
        std::string saved;
        {
            const TestUtils::ScopedGameModule before(game.Module, 1);
            const TestUtils::ScopedGameModule after(game.Module, 2);
            const ECS::Test::RelayoutComponent old = before.AddComponent(game.Old);
            ECS::World world;
            const auto readResult = Scene::ReadSceneInto(world, scenePath, readOptions);
            ASSERT_TRUE(readResult) << readResult.Error->message;
            (void)after.AddComponent(game.Moved);
            ASSERT_EQ(old.Get(world, FindByTag(world, "guard")), std::vector<float>{3.0f});

            Scene::SceneWriteOptions writeOptions{};
            writeOptions.assetResolver = &resolver;
            const auto writeResult = Scene::WriteSceneFile(world, scenePath, writeOptions);
            ASSERT_TRUE(writeResult) << writeResult.Error->message;
            ASSERT_TRUE(ReadFile(scenePath, saved));
        }
        EXPECT_EQ(saved.find("\n+"), std::string::npos) << saved;
        EXPECT_EQ(saved.find("\n-"), std::string::npos) << saved;
        const std::size_t changedValue = saved.find("\nSceneIOMoved.Value = 5\n");
        ASSERT_NE(changedValue, std::string::npos) << saved;
        EXPECT_EQ(saved.find("SceneIOMoved"), changedValue + 1) << saved;
        EXPECT_EQ(saved.rfind("SceneIOMoved"), changedValue + 1) << saved;

        const TestUtils::ScopedGameModule restarted(game.Module, 1);
        const ECS::Test::RelayoutComponent moved = restarted.AddComponent(game.Moved);
        ECS::World reopened;
        const auto readResult = Scene::ReadSceneInto(reopened, scenePath, readOptions);
        ASSERT_TRUE(readResult) << readResult.Error->message;
        EXPECT_EQ(moved.Get(reopened, FindByTag(reopened, "guard")), std::vector<float>{3.0f}) << saved;
        EXPECT_EQ(moved.Get(reopened, FindByTag(reopened, "captain")), std::vector<float>{5.0f}) << saved;
    }
}

// An override whose address names no entity of the prefab is a load-report row, and so are the
// removal of a component no module registers and the removal of a component the entity does not
// have; the load goes on.
TEST(SceneIO, OrphanedOverrideAndUnknownRemovalAreLoadReportRows)
{
    ECS::World world;
    Scene::SceneDegradation report;
    const std::string error = LoadPrefabSceneError({{"orphan.prefab", kOverrideKindsPrefab}}, "orphan.scene",
                                                   "[scene name=\"S\" version=1]\n"
                                                   "[resource id=\"p\" path=\"orphan.prefab\"]\n"
                                                   "[prefab id=\"inst\" source=\"p\"]\n"
                                                   "ghost/Name.value = \"Ghost\"\n"
                                                   "-lid/NoSuchComponent\n"
                                                   "-lid.handle/DebugMarker\n",
                                                   world, &report).message;
    ASSERT_EQ(error, "");
    ASSERT_EQ(report.skips.size(), 3u);
    EXPECT_EQ(report.skips[0].entityId, "inst.ghost");
    EXPECT_EQ(report.skips[0].line, 4);
    EXPECT_NE(report.skips[0].message.find("names \"ghost\", which the prefab does not have"), std::string::npos)
        << report.skips[0].message;
    EXPECT_EQ(report.skips[1].line, 5);
    EXPECT_NE(report.skips[1].message.find("removes a component no loaded module registers"), std::string::npos)
        << report.skips[1].message;
    EXPECT_EQ(report.skips[2].line, 6);
    EXPECT_NE(report.skips[2].message.find("'-lid.handle/DebugMarker' removes a component the entity does not have. "
                                           "Delete the line."),
              std::string::npos)
        << report.skips[2].message;
    EXPECT_FALSE(report.skips[2].preserved);
    EXPECT_EQ(EntityName(world, FindByTag(world, "inst.lid")), "Lid");
    // Only the line whose address names no entity is an orphaned override, with its address and field.
    EXPECT_EQ(report.skips[0].kind, Scene::SceneDegradation::SkipKind::OrphanedOverride);
    EXPECT_EQ(report.skips[0].address, "ghost");
    EXPECT_EQ(report.skips[0].component, "Name");
    EXPECT_EQ(report.skips[0].field, "value");
    EXPECT_EQ(report.skips[1].kind, Scene::SceneDegradation::SkipKind::Unapplied);
    EXPECT_EQ(report.skips[2].kind, Scene::SceneDegradation::SkipKind::Unapplied);
    EXPECT_TRUE(report.skips[1].address.empty());
}

// A component and a component that it requires directly (ECS/RequiredComponents.h), each with the token that a
// scene file names it by.
struct NamedRequirement
{
    ECS::ComponentTypeId Requirer = 0;
    ECS::ComponentTypeId Required = 0;
    std::string RequirerToken;
    std::string RequiredToken;
};

// Every requirement that the registered components declare and that a scene file can name on both sides.
static std::vector<NamedRequirement> RequirementsAFileCanName()
{
    Scene::EnsureBuiltInSchemasRegistered();
    std::vector<NamedRequirement> out;
    for (const auto& [requirer, handler] : ECS::ComponentRegistry::GetAllHandlers())
    {
        const ECS::ComponentRegistry::ComponentInfo* info = ECS::ComponentRegistry::GetComponentInfo(requirer);
        const std::string_view requirerToken = Scene::SceneSchemaRegistry::SchemaTokenForComponentType(requirer);
        if (!info || requirerToken.empty())
            continue;
        for (const ECS::ComponentTypeId required : info->Required)
        {
            const std::string_view requiredToken = Scene::SceneSchemaRegistry::SchemaTokenForComponentType(required);
            if (!requiredToken.empty())
                out.push_back({requirer, required, std::string(requirerToken), std::string(requiredToken)});
        }
    }
    return out;
}

// A prefab whose child "lid" holds `token` from a bare line, with its default values.
static std::string PrefabWithLidHolding(std::string_view token)
{
    return "[prefab version=1]\n"
           "[entity id=\"root\"]\n"
           "Name.value = \"Crate\"\n"
           "[entity id=\"lid\" parent=\"root\"]\n"
           "Name.value = \"Lid\"\n" +
           std::string(token) + "\n";
}

// A scene with one instance "inst" of `stem`.prefab and the override lines `body`.
static std::string SceneWithInstanceOf(const std::string& stem, const std::string& body)
{
    return "[scene name=\"S\" version=1]\n[resource id=\"p\" path=\"" + stem + ".prefab\"]\n" +
           "[prefab id=\"inst\" source=\"p\"]\n" + body;
}

// A removal of a component that another component of the member requires is a load-report row that names the
// member, both components and the fix; the load goes on and the member keeps the component. The test covers every
// requirement that the registered components declare and a scene file can name.
TEST(SceneIO, OverrideThatRemovesARequiredComponentIsALoadReportRow)
{
    const std::vector<NamedRequirement> requirements = RequirementsAFileCanName();
    ASSERT_FALSE(requirements.empty());
    std::string covered;
    for (const NamedRequirement& requirement : requirements)
        covered += requirement.RequirerToken + ">" + requirement.RequiredToken + " ";
    RecordProperty("requirements", covered);
    for (const NamedRequirement& requirement : requirements)
    {
        SCOPED_TRACE(requirement.RequirerToken + " requires " + requirement.RequiredToken);
        const std::string stem = "requires_" + requirement.RequirerToken + "_" + requirement.RequiredToken;
        ECS::World world;
        Scene::SceneDegradation report;
        const std::string error =
            LoadPrefabSceneError({{stem + ".prefab", PrefabWithLidHolding(requirement.RequirerToken)}},
                                 stem + ".scene", SceneWithInstanceOf(stem, "-lid/" + requirement.RequiredToken + "\n"),
                                 world, &report)
                .message;
        ASSERT_EQ(error, "");
        const ECS::EntityHandle lid = FindByTag(world, "inst.lid");
        ASSERT_TRUE(world.HasComponent(lid, requirement.Requirer));
        EXPECT_TRUE(world.HasComponent(lid, requirement.Required));
        ASSERT_EQ(report.skips.size(), 1u);
        const Scene::SceneDegradation::Skip& row = report.skips[0];
        EXPECT_EQ(row.entityId, "inst.lid");
        EXPECT_EQ(row.component, requirement.RequiredToken);
        EXPECT_EQ(row.line, 4);
        EXPECT_EQ(row.kind, Scene::SceneDegradation::SkipKind::Unapplied);
        EXPECT_FALSE(row.preserved);
        EXPECT_EQ(row.message, "'-lid/" + requirement.RequiredToken + "' removes " + requirement.RequiredToken +
                                   ", which " + requirement.RequirerToken + " of this entity requires. Delete the line.");
    }
}

// A member that lost a component and a component that it required saves a removal line for each, and the save
// loads back without either, in the order that the save writes the lines. The test covers every requirement that
// the registered components declare and a scene file can name.
TEST(SceneIO, MemberThatLostARequirerAndItsRequirementLoadsBackWithoutBoth)
{
    const std::vector<NamedRequirement> requirements = RequirementsAFileCanName();
    ASSERT_FALSE(requirements.empty());
    for (const NamedRequirement& requirement : requirements)
    {
        SCOPED_TRACE(requirement.RequirerToken + " requires " + requirement.RequiredToken);
        const std::string stem = "lost_" + requirement.RequirerToken + "_" + requirement.RequiredToken;
        FakeAssetResolver resolver;
        ECS::World world;
        ECS::World reloaded;
        std::string saved;
        LoadSaveAndReloadPrefabScene(
            {{stem + ".prefab", PrefabWithLidHolding(requirement.RequirerToken)}}, stem + ".scene",
            SceneWithInstanceOf(stem, ""), resolver, world,
            [&requirement](ECS::World& w) {
                const ECS::EntityHandle lid = FindByTag(w, "inst.lid");
                ASSERT_TRUE(w.RemoveComponentByTypeIdImmediate(lid, requirement.Requirer));
                ASSERT_TRUE(w.RemoveComponentByTypeIdImmediate(lid, requirement.Required));
            },
            reloaded, saved);
        EXPECT_NE(saved.find("-lid/" + requirement.RequirerToken + "\n"), std::string::npos) << saved;
        EXPECT_NE(saved.find("-lid/" + requirement.RequiredToken + "\n"), std::string::npos) << saved;
        const ECS::EntityHandle lid = FindByTag(reloaded, "inst.lid");
        ASSERT_TRUE(lid.IsValid()) << saved;
        EXPECT_FALSE(reloaded.HasComponent(lid, requirement.Requirer)) << saved;
        EXPECT_FALSE(reloaded.HasComponent(lid, requirement.Required)) << saved;
    }
}

// Two lines that remove the same component of a member remove it once, and the second line is the row of a
// component that the entity does not have. The test covers a reflected schema and a hand-written schema.
TEST(SceneIO, SecondLineThatRemovesTheSameComponentIsALoadReportRow)
{
    for (const std::string token : {"CrtEffect", "BoxColliderShape"})
    {
        SCOPED_TRACE(token);
        const std::string stem = "removed_twice_" + token;
        ECS::World world;
        Scene::SceneDegradation report;
        const std::string error =
            LoadPrefabSceneError({{stem + ".prefab", PrefabWithLidHolding(token)}}, stem + ".scene",
                                 SceneWithInstanceOf(stem, "-lid/" + token + "\n-lid/" + token + "\n"), world, &report)
                .message;
        ASSERT_EQ(error, "");
        const ECS::EntityHandle lid = FindByTag(world, "inst.lid");
        ASSERT_TRUE(lid.IsValid());
        EXPECT_FALSE(Scene::SceneSchemaRegistry::Find(token)->IsPresent(world, lid));
        ASSERT_EQ(report.skips.size(), 1u);
        const Scene::SceneDegradation::Skip& row = report.skips[0];
        EXPECT_EQ(row.entityId, "inst.lid");
        EXPECT_EQ(row.line, 5);
        EXPECT_EQ(row.kind, Scene::SceneDegradation::SkipKind::Unapplied);
        EXPECT_FALSE(row.preserved);
        EXPECT_EQ(row.message, "'-lid/" + token + "' removes a component the entity does not have. Delete the line.");
    }
}

// A section removes a chain of three requirements (SphereColliderShape requires PhysicsCollider, which requires
// Transform) in the line order that needs three passes, with no row.
TEST(SceneIO, RemovalLinesOfAChainOfThreeRequirementsApplyInAnyOrder)
{
    ECS::World world;
    Scene::SceneDegradation report;
    const std::string error =
        LoadPrefabSceneError({{"chain_of_three.prefab", PrefabWithLidHolding("SphereColliderShape")}},
                             "chain_of_three.scene",
                             SceneWithInstanceOf("chain_of_three",
                                                 "-lid/Transform\n-lid/PhysicsCollider\n-lid/SphereColliderShape\n"),
                             world, &report)
            .message;
    ASSERT_EQ(error, "");
    EXPECT_TRUE(report.skips.empty());
    const ECS::EntityHandle lid = FindByTag(world, "inst.lid");
    ASSERT_TRUE(lid.IsValid());
    for (const char* token : {"SphereColliderShape", "PhysicsCollider", "Transform"})
        EXPECT_FALSE(Scene::SceneSchemaRegistry::Find(token)->IsPresent(world, lid)) << token;
}

// An override line under a child that the same instance removes is its own kind of load-report row: the
// prefab has the child, so the line is not an orphaned override.
TEST(SceneIO, OverrideUnderARemovedChildIsNotAnOrphanedOverride)
{
    ECS::World world;
    Scene::SceneDegradation report;
    const std::string error = LoadPrefabSceneError({{"removed.prefab", kOverrideKindsPrefab}}, "removed.scene",
                                                   "[scene name=\"S\" version=1]\n"
                                                   "[resource id=\"p\" path=\"removed.prefab\"]\n"
                                                   "[prefab id=\"inst\" source=\"p\"]\n"
                                                   "-entity lid\n"
                                                   "lid/DebugMarker.value = 2\n"
                                                   "lid.handle/Name.value = \"Grip\"\n"
                                                   "ghost/Name.value = \"Ghost\"\n",
                                                   world, &report).message;
    ASSERT_EQ(error, "");
    ASSERT_EQ(report.skips.size(), 3u);
    EXPECT_FALSE(FindByTag(world, "inst.lid").IsValid());
    EXPECT_EQ(report.skips[0].kind, Scene::SceneDegradation::SkipKind::UnderRemovedEntity);
    EXPECT_EQ(report.skips[0].address, "lid");
    EXPECT_EQ(report.skips[1].kind, Scene::SceneDegradation::SkipKind::UnderRemovedEntity);
    EXPECT_EQ(report.skips[1].address, "lid.handle");
    EXPECT_NE(report.skips[1].message.find("a child that this instance removes"), std::string::npos)
        << report.skips[1].message;
    EXPECT_EQ(report.skips[2].kind, Scene::SceneDegradation::SkipKind::OrphanedOverride);
    EXPECT_EQ(report.skips[2].address, "ghost");
    // The save guard counts only the orphaned override: the lines under the removed child agree with the instance.
    EXPECT_FALSE(Scene::SkipIsOutstanding(world, report.skips[0]));
    EXPECT_FALSE(Scene::SkipIsOutstanding(world, report.skips[1]));
    EXPECT_EQ(Scene::OutstandingSkipCount(world, report), 1u);
}

// A component line after a doubled separator and a removed entity whose address holds the separator
// are refused with the fix, never read as a component named "/Name".
TEST(SceneIO, OverrideAddressWithTheSeparatorTwiceIsRefused)
{
    ECS::World world;
    const std::string doubled = LoadPrefabSceneError({{"double_slash.prefab", kOverrideKindsPrefab}},
                                                     "double_slash.scene",
                                                     "[scene name=\"S\" version=1]\n"
                                                     "[resource id=\"p\" path=\"double_slash.prefab\"]\n"
                                                     "[prefab id=\"inst\" source=\"p\"]\n"
                                                     "lid//Name.value = \"x\"\n",
                                                     world).message;
    EXPECT_NE(doubled.find("Line 4: 'lid//Name.value' has two '/'. Write lid/Name.value."), std::string::npos)
        << doubled;

    const std::string removed = LoadPrefabSceneError({{"slash_entity.prefab", kOverrideKindsPrefab}},
                                                     "slash_entity.scene",
                                                     "[scene name=\"S\" version=1]\n"
                                                     "[resource id=\"p\" path=\"slash_entity.prefab\"]\n"
                                                     "[prefab id=\"inst\" source=\"p\"]\n"
                                                     "-entity lid/handle\n",
                                                     world).message;
    EXPECT_NE(removed.find("Line 4: the address \"lid/handle\" does not read."), std::string::npos) << removed;
}

// Loads a scene with the [prefab] section `instance` and its lines `body`, placing kOverrideKindsPrefab
// from `stem`.prefab; returns the load error message.
static std::string LoadInstanceOfOverrideKindsPrefab(const std::string& stem, const std::string& instance,
                                                     const std::string& body)
{
    ECS::World world;
    return LoadPrefabSceneError({{stem + ".prefab", kOverrideKindsPrefab}}, stem + ".scene",
                                "[scene name=\"S\" version=1]\n[resource id=\"p\" path=\"" + stem +
                                    ".prefab\"]\n" + instance + body,
                                world).message;
}

// A "-entity" line with no address, a line that writes the root's address with a '/' in front, and
// a source written with '#' are refused with the fix.
TEST(SceneIO, RemovedEntityWithNoAddressRootSeparatorAndHashSourceStateTheFix)
{
    const std::string instance = "[prefab id=\"inst\" source=\"p\"]\n";

    const std::string noAddress = LoadInstanceOfOverrideKindsPrefab("no_address", instance, "-entity\n");
    EXPECT_NE(noAddress.find("Line 4: '-entity' names no entity. Write -entity address, as in -entity lid.handle."),
              std::string::npos)
        << noAddress;

    const std::string rootSeparator =
        LoadInstanceOfOverrideKindsPrefab("root_separator", instance, "/Name.value = \"R\"\n");
    EXPECT_NE(rootSeparator.find("Line 4: the root's lines take no address."), std::string::npos) << rootSeparator;

    const std::string hashSource =
        LoadInstanceOfOverrideKindsPrefab("hash_source", "[prefab id=\"inst\" source=\"#p\"]\n", "");
    EXPECT_NE(hashSource.find("A source names a [resource] id without '#': source=\"p\""), std::string::npos)
        << hashSource;
}

// A section that adds and removes one component at one address is refused with both lines.
TEST(SceneIO, AddAndRemoveOfOneComponentIsRefused)
{
    ECS::World world;
    const std::string both = LoadPrefabSceneError({{"add_remove.prefab", kOverrideKindsPrefab}}, "add_remove.scene",
                                                  "[scene name=\"S\" version=1]\n"
                                                  "[resource id=\"p\" path=\"add_remove.prefab\"]\n"
                                                  "[prefab id=\"inst\" source=\"p\"]\n"
                                                  "+lid/DebugMarker\n"
                                                  "-lid/DebugMarker\n",
                                                  world).message;
    EXPECT_NE(both.find("Line 4 adds DebugMarker to \"lid\" and line 5 removes it. Keep one of the two lines."),
              std::string::npos)
        << both;
}

// The name of a component alone in the section of an instance is a row of the load report. The scene opens, and the
// instance keeps what the prefab has.
TEST(SceneIO, ANameOfAComponentAloneInAnInstanceIsARowOfTheLoadReport)
{
    ECS::World world;
    Scene::SceneDegradation report;
    const std::string error = LoadPrefabSceneError({{"bare_line.prefab", kOverrideKindsPrefab}}, "bare_line.scene",
                                                   "[scene name=\"S\" version=1]\n"
                                                   "[resource id=\"p\" path=\"bare_line.prefab\"]\n"
                                                   "[prefab id=\"inst\" source=\"p\"]\n"
                                                   "DebugMarker\n"
                                                   "lid/DebugMarker\n"
                                                   "/DebugMarker\n"
                                                   "lid/Name.value = \"Cover\"\n",
                                                   world, &report).message;
    ASSERT_EQ(error, "");
    ASSERT_EQ(report.skips.size(), 3u);
    EXPECT_EQ(report.skips[2].message.rfind("'/DebugMarker' is not an assignment", 0), 0u) << report.skips[2].message;
    for (std::size_t index = 0; index < 2; ++index)
    {
        const std::string text = index == 0 ? "DebugMarker" : "lid/DebugMarker";
        const Scene::SceneDegradation::Skip& row = report.skips[index];
        EXPECT_EQ(row.line, 4 + static_cast<int>(index));
        EXPECT_EQ(row.message.rfind("'" + text + "' is only the name of a component", 0), 0u) << row.message;
        EXPECT_NE(row.message.find("write +" + text + " in the section of the prefab instance"), std::string::npos)
            << row.message;
    }
    const Scene::ISceneComponentSchema* marker = Scene::SceneSchemaRegistry::Find("DebugMarker");
    EXPECT_FALSE(marker->IsPresent(world, FindByTag(world, "inst")));
    EXPECT_TRUE(marker->IsPresent(world, FindByTag(world, "inst.lid")));
    EXPECT_EQ(EntityName(world, FindByTag(world, "inst.lid")), "Cover");
}

// A prefab holds an instance of another prefab, with its own override line; a scene's instance
// edits a field two levels down. Each entity's scene identity is its full path, and the edit
// survives a save and a load as one addressed line.
TEST(SceneIO, NestedPrefabInstanceTwoDeepRoundTrips)
{
    const std::pair<std::string, std::string> wheel{"nested_wheel.prefab", "[prefab version=1]\n"
                                                                           "[entity id=\"root\"]\n"
                                                                           "Name.value = \"Wheel\"\n"
                                                                           "[entity id=\"hub\" parent=\"root\"]\n"
                                                                           "Name.value = \"Hub\"\n"};
    const std::pair<std::string, std::string> cart{"nested_cart.prefab",
                                                   "[prefab version=1]\n"
                                                   "[resource id=\"wheel\" path=\"nested_wheel.prefab\"]\n"
                                                   "[entity id=\"root\"]\n"
                                                   "Name.value = \"Cart\"\n"
                                                   "[prefab id=\"wheel_l\" source=\"wheel\" parent=\"root\"]\n"
                                                   "hub/Name.value = \"Left hub\"\n"};
    FakeAssetResolver resolver;
    ECS::World world;
    ECS::World reloaded;
    std::string saved;
    LoadSaveAndReloadPrefabScene(
        {wheel, cart}, "nested.scene",
        "[scene name=\"S\" version=1]\n"
        "[resource id=\"p\" path=\"nested_cart.prefab\"]\n"
        "[prefab id=\"cart2\" source=\"p\"]\n",
        resolver, world,
        [](ECS::World& w) {
            EXPECT_EQ(EntityName(w, FindByTag(w, "cart2.wheel_l.hub")), "Left hub");
            EXPECT_NE(w.GetComponent<Components::PrefabInstance>(FindByTag(w, "cart2.wheel_l")), nullptr);
            w.AddComponentImmediate(FindByTag(w, "cart2.wheel_l.hub"), MakeName("Edited hub"));
        },
        reloaded, saved);

    EXPECT_NE(saved.find("wheel_l.hub/Name.value = \"Edited hub\"\n"), std::string::npos) << saved;
    EXPECT_EQ(saved.find("[entity"), std::string::npos) << saved;
    EXPECT_EQ(EntityName(reloaded, FindByTag(reloaded, "cart2.wheel_l.hub")), "Edited hub") << saved;
    const auto* hubParent = reloaded.GetComponent<Components::Parent>(FindByTag(reloaded, "cart2.wheel_l.hub"));
    ASSERT_NE(hubParent, nullptr);
    EXPECT_EQ(hubParent->Entity, FindByTag(reloaded, "cart2.wheel_l"));
}

// A variant is a prefab whose root is an instance of another prefab: its lines override the base,
// it may add entities under the base's, and a variant of a variant applies both layers.
TEST(SceneIO, VariantChainAppliesEachLayer)
{
    const std::pair<std::string, std::string> base{"variant_base.prefab", "[prefab version=1]\n"
                                                                          "[entity id=\"root\"]\n"
                                                                          "Name.value = \"Base\"\n"
                                                                          "[entity id=\"lid\" parent=\"root\"]\n"
                                                                          "Name.value = \"Lid\"\n"
                                                                          "DebugMarker.value = 1\n"};
    const std::pair<std::string, std::string> middle{"variant_middle.prefab",
                                                     "[prefab version=1]\n"
                                                     "[resource id=\"base\" path=\"variant_base.prefab\"]\n"
                                                     "[prefab id=\"root\" source=\"base\"]\n"
                                                     "lid/DebugMarker.value = 2\n"
                                                     "[entity id=\"knob\" parent=\"root.lid\"]\n"
                                                     "Name.value = \"Knob\"\n"};
    const std::pair<std::string, std::string> top{"variant_top.prefab",
                                                  "[prefab version=1]\n"
                                                  "[resource id=\"middle\" path=\"variant_middle.prefab\"]\n"
                                                  "[prefab id=\"root\" source=\"middle\"]\n"
                                                  "Name.value = \"Top\"\n"};
    FakeAssetResolver resolver;
    ECS::World world;
    ECS::World reloaded;
    std::string saved;
    LoadSaveAndReloadPrefabScene({base, middle, top}, "variant.scene",
                                 "[scene name=\"S\" version=1]\n"
                                 "[resource id=\"p\" path=\"variant_top.prefab\"]\n"
                                 "[prefab id=\"v\" source=\"p\"]\n",
                                 resolver, world, [](ECS::World&) {}, reloaded, saved);

    for (ECS::World* w : {&world, &reloaded})
    {
        EXPECT_EQ(EntityName(*w, FindByTag(*w, "v")), "Top") << saved;
        const auto* marker = w->GetComponent<DebugMarker>(FindByTag(*w, "v.lid"));
        ASSERT_NE(marker, nullptr) << saved;
        EXPECT_FLOAT_EQ(marker->value, 2.0f);
        EXPECT_EQ(EntityName(*w, FindByTag(*w, "v.lid.knob")), "Knob") << saved;
    }
    EXPECT_EQ(saved.find("lid/"), std::string::npos) << "an unedited variant writes no override\n" << saved;
}

// A prefab that holds itself through another did not load, and the row has the chain.
TEST(SceneIO, PrefabCycleIsReportedWithTheChain)
{
    ECS::World world;
    Scene::SceneDegradation report;
    const Scene::SceneIOError error = LoadPrefabSceneError(
        {{"cycle_a.prefab", "[prefab version=1]\n[resource id=\"b\" path=\"cycle_b.prefab\"]\n"
                            "[entity id=\"root\"]\n[prefab id=\"b1\" source=\"b\" parent=\"root\"]\n"},
         {"cycle_b.prefab", "[prefab version=1]\n[resource id=\"a\" path=\"cycle_a.prefab\"]\n"
                            "[entity id=\"root\"]\n[prefab id=\"a1\" source=\"a\" parent=\"root\"]\n"}},
        "cycle.scene",
        "[scene name=\"S\" version=1]\n[resource id=\"p\" path=\"cycle_a.prefab\"]\n[prefab id=\"inst\" source=\"p\"]\n",
        world, &report);
    ASSERT_EQ(error.message, "");
    EXPECT_EQ(world.GetEntityCount(), 1u);
    ASSERT_EQ(report.skips.size(), 1u);
    EXPECT_NE(report.skips[0].message.find("cycle_b.prefab:4: Prefab cycle: cycle_a.prefab places cycle_b.prefab "
                                           "places cycle_a.prefab."),
              std::string::npos)
        << report.skips[0].message;
    EXPECT_EQ(report.skips[0].file.filename(), "cycle.scene");
    EXPECT_EQ(report.skips[0].line, 3);
}

// A subscene loop that does not go through the root scene ends at the section that closes it.
TEST(SceneIO, SubsceneLoopEndsAtTheSectionThatClosesIt)
{
    ECS::World world;
    Scene::SceneDegradation report;
    const Scene::SceneIOError error = LoadPrefabSceneError(
        {{"sub_loop_b.scene", "[scene name=\"B\" version=1]\n[resource id=\"c\" path=\"sub_loop_c.scene\"]\n"
                              "[subscene id=\"next\" source=\"c\"]\nenabled = true\n"},
         {"sub_loop_c.scene", "[scene name=\"C\" version=1]\n[resource id=\"b\" path=\"sub_loop_b.scene\"]\n"
                              "[subscene id=\"back\" source=\"b\"]\nenabled = true\n"}},
        "sub_loop.scene",
        "[scene name=\"S\" version=1]\n[resource id=\"b\" path=\"sub_loop_b.scene\"]\n"
        "[subscene id=\"area\" source=\"b\"]\nenabled = true\n",
        world, &report);
    ASSERT_EQ(error.message, "");
    EXPECT_TRUE(FindByTag(world, "area.next.back").IsValid());
    EXPECT_EQ(world.GetEntityCount(), 3u);
    ASSERT_EQ(report.skips.size(), 1u);
    EXPECT_NE(report.skips[0].message.find("sub_loop_c.scene:3: Scene cycle: sub_loop_b.scene places sub_loop_c.scene "
                                           "places sub_loop_b.scene."),
              std::string::npos)
        << report.skips[0].message;
    EXPECT_EQ(report.skips[0].file.filename(), "sub_loop_c.scene");
    EXPECT_EQ(report.skips[0].line, 3);
}

// Two instances of one prefab give their children two scene identities.
TEST(SceneIO, TwoInstancesOfOnePrefabGiveDistinctTags)
{
    ECS::World world;
    ASSERT_EQ(LoadPrefabSceneError({{"two_instances.prefab", kOverrideKindsPrefab}}, "two_instances.scene",
                                   "[scene name=\"S\" version=1]\n"
                                   "[resource id=\"p\" path=\"two_instances.prefab\"]\n"
                                   "[prefab id=\"a\" source=\"p\"]\n"
                                   "[prefab id=\"b\" source=\"p\"]\n",
                                   world).message,
              "");
    const ECS::EntityHandle a = FindByTag(world, "a.lid.handle");
    const ECS::EntityHandle b = FindByTag(world, "b.lid.handle");
    ASSERT_TRUE(a.IsValid());
    ASSERT_TRUE(b.IsValid());
    EXPECT_NE(a, b);
}

// A component no module registers, authored inside a prefab, is kept on every placed instance with
// its fields, so a save of the scene and a later build that registers the type both still see it.
TEST(SceneIO, AnUnknownComponentInAPrefabIsKeptOnEveryInstance)
{
    ECS::World world;
    ASSERT_EQ(LoadPrefabSceneError({{"unknown_component.prefab", "[prefab version=1]\n"
                                                                 "[entity id=\"root\"]\n"
                                                                 "[entity id=\"spring\" parent=\"root\"]\n"
                                                                 "Jumpable.height = 2.5\n"
                                                                 "Jumpable.charge = \"full\"\n"}},
                                   "unknown_component.scene",
                                   "[scene name=\"S\" version=1]\n"
                                   "[resource id=\"p\" path=\"unknown_component.prefab\"]\n"
                                   "[prefab id=\"a\" source=\"p\"]\n"
                                   "[prefab id=\"b\" source=\"p\"]\n",
                                   world).message,
              "");
    const ECS::UnresolvedComponentStore* store = world.TryGetUnresolvedComponents();
    ASSERT_NE(store, nullptr);
    for (const char* tag : {"a.spring", "b.spring"})
    {
        const ECS::EntityHandle spring = FindByTag(world, tag);
        ASSERT_TRUE(spring.IsValid()) << tag;
        const auto components = store->Map().find(spring);
        ASSERT_NE(components, store->Map().end()) << tag;
        ASSERT_EQ(components->second.size(), 1u) << tag;
        EXPECT_EQ(components->second[0].Name, "Jumpable") << tag;
        ASSERT_EQ(components->second[0].Props.size(), 2u) << tag;
        EXPECT_EQ(components->second[0].Props[0], (std::pair<std::string, std::string>{"height", "2.5"})) << tag;
        EXPECT_EQ(components->second[0].Props[1], (std::pair<std::string, std::string>{"charge", "\"full\""})) << tag;
    }
}

// An override on an entity with a long path saves at the address that its parent chain gives and survives a load.
TEST(SceneIO, OverrideAtASeventyCharacterPathRoundTrips)
{
    const std::string first(40, 'a');
    const std::string second(20, 'b');
    FakeAssetResolver resolver;
    ECS::World world;
    ECS::World reloaded;
    std::string saved;
    const std::string path = "inst." + first + "." + second + ".lamp";
    ASSERT_EQ(path.size(), 71u);
    LoadSaveAndReloadPrefabScene(
        {{"long_path.prefab", "[prefab version=1]\n[entity id=\"root\"]\n[entity id=\"" + first +
                                  "\" parent=\"root\"]\n[entity id=\"" + second + "\" parent=\"" + first +
                                  "\"]\n[entity id=\"lamp\" parent=\"" + second + "\"]\nName.value = \"Lamp\"\n"}},
        "long_path.scene",
        "[scene name=\"S\" version=1]\n[resource id=\"p\" path=\"long_path.prefab\"]\n[prefab id=\"inst\" source=\"p\"]\n",
        resolver, world,
        [&path](ECS::World& w) {
            const ECS::EntityHandle lamp = FindByTag(w, path);
            ASSERT_TRUE(lamp.IsValid());
            w.AddComponentImmediate(lamp, MakeName("Edited"));
        },
        reloaded, saved);

    EXPECT_NE(saved.find(first + "." + second + ".lamp/Name.value = \"Edited\"\n"), std::string::npos) << saved;
    EXPECT_EQ(EntityName(reloaded, FindByTag(reloaded, path)), "Edited") << saved;
}

// An entity dragged from one instance into another keeps its member tag; the save writes it as an
// entity added on the second instance, with a scene-level id from its name, and the first instance
// as missing it.
TEST(SceneIO, EntityDraggedIntoAnotherInstanceSavesAsAnAddedEntity)
{
    FakeAssetResolver resolver;
    ECS::World world;
    ECS::World reloaded;
    std::string saved;
    LoadSaveAndReloadPrefabScene(
        {{"dragged.prefab", kOverrideKindsPrefab}}, "dragged.scene",
        "[scene name=\"S\" version=1]\n"
        "[resource id=\"p\" path=\"dragged.prefab\"]\n"
        "[prefab id=\"a\" source=\"p\"]\n"
        "[prefab id=\"b\" source=\"p\"]\n",
        resolver, world,
        [](ECS::World& w) {
            w.AddComponentImmediate(FindByTag(w, "a.hinge"), Components::Parent{FindByTag(w, "b")});
        },
        reloaded, saved);

    EXPECT_NE(saved.find("[entity id=\"hinge\" parent=\"b\"]"), std::string::npos) << saved;
    EXPECT_NE(saved.find("-entity hinge\n"), std::string::npos) << saved;
    EXPECT_FALSE(FindByTag(reloaded, "a.hinge").IsValid()) << saved;
    EXPECT_TRUE(FindByTag(reloaded, "b.hinge").IsValid()) << saved;
    const auto* parent = reloaded.GetComponent<Components::Parent>(FindByTag(reloaded, "hinge"));
    ASSERT_NE(parent, nullptr) << saved;
    EXPECT_EQ(parent->Entity, FindByTag(reloaded, "b"));
}

// The marker holds only the source GUID, so a save that cannot name the prefab's path is refused with the fix rather
// than writing a [resource] line with no path. Without an asset database, the prefab itself is fine.
TEST(SceneIO, Save_RefusesAPrefabInstanceWhoseSourceTheAssetDatabaseCannotName)
{
    const auto dir = std::filesystem::temp_directory_path() / "GameEngine_SceneIOTests";
    const auto prefabPath = (dir / "unnamed_source.prefab").lexically_normal();
    const auto scenePath = (dir / "unnamed_source_scene.scene").lexically_normal();
    ASSERT_TRUE(WriteFile(prefabPath, "[prefab version=1]\n[entity id=\"root\"]\nName.value = \"P\"\n"));
    ASSERT_TRUE(WriteFile(scenePath, "[scene name=\"S\" version=1]\n"
                                     "[resource id=\"p\" path=\"unnamed_source.prefab\"]\n"
                                     "[prefab id=\"inst\" source=\"p\"]\n"));

    ECS::World world;
    ASSERT_TRUE(Scene::ReadSceneInto(world, scenePath, Scene::SceneReadOptions{}));
    const ECS::EntityHandle inst = FindByTag(world, "inst");
    ASSERT_NE(world.GetComponent<Components::PrefabInstance>(inst), nullptr);

    const auto outPath = (dir / "unnamed_source_out.scene").lexically_normal();
    FakeAssetResolver knowsNoAsset;
    const auto withDatabase = Scene::WriteSceneFile(world, outPath, {.assetResolver = &knowsNoAsset});
    ASSERT_FALSE(withDatabase);
    EXPECT_EQ(withDatabase.Error->message,
              "Cannot save prefab instance 'inst': the project has no prefab with the GUID " +
                  world.GetComponent<Components::PrefabInstance>(inst)->Source.ToString() +
                  ". Put the prefab back, or delete the instance, then save again.");

    ASSERT_EQ(EngineCore::GetInstance().TryGetAssetManager(), nullptr);
    const auto withoutDatabase = Scene::WriteSceneFile(world, outPath, {});
    ASSERT_FALSE(withoutDatabase);
    EXPECT_EQ(withoutDatabase.Error->message,
              "Cannot save prefab instance 'inst': the save has no asset database that knows the path of its prefab. "
              "Save while the engine runs, or set SceneWriteOptions::assetResolver.");
}

// A scene written before prefabs places instances with [blueprint] sections; the load refuses it
// and names the conversion.
TEST(SceneIO, Load_RefusesABlueprintSectionAndNamesTheMigrationScript)
{
    const auto scenePath = MakeTempPath("blueprint_section.scene");
    ASSERT_TRUE(WriteFile(scenePath, "[scene name=\"S\" version=1]\n"
                                     "[resource id=\"p\" path=\"crate.blueprint\"]\n"
                                     "[blueprint id=\"inst\" source=\"p\"]\n"));

    ECS::World world;
    const auto readResult = Scene::ReadSceneInto(world, scenePath, Scene::SceneReadOptions{});
    ASSERT_FALSE(readResult);
    const std::string& message = readResult.Error->message;
    EXPECT_NE(message.find("Unknown section [blueprint] at line 3."), std::string::npos) << message;
    EXPECT_NE(message.find("convert_project.py"), std::string::npos) << message;
}

// Opens a scene with one instance of a prefab whose text is `prefab`, which is refused. The scene opens without the
// parts of the instance, the report names the instance, and a save keeps its lines. Returns the reason in the report,
// as "<line of the prefab file>: <message>".
static std::string ReasonOfTheRefusedPrefab(const std::string& stem, const std::string& prefab)
{
    const std::string prefabFile = stem + ".prefab";
    const std::string lines = "Name.value = \"Gift\"\nlid/Name.value = \"Cover\"\n";
    const auto scenePath = MakeTempPath((stem + ".scene").c_str());
    EXPECT_TRUE(WriteFile(MakeTempPath(prefabFile.c_str()), prefab));
    EXPECT_TRUE(WriteFile(scenePath, "[scene name=\"S\" version=1]\n"
                                     "[resource id=\"p\" path=\"" + prefabFile + "\"]\n"
                                     "[prefab id=\"inst\" source=\"p\"]\n" + lines));
    FakeAssetResolver resolver;
    resolver.SetRoot(scenePath.parent_path());
    ECS::World world;
    const Scene::SceneDegradation::Skip row = RowOfTheLostPrefab(
        world, scenePath, {.AssetResolver = &resolver, .ProjectRoot = scenePath.parent_path()});
    EXPECT_EQ(row.entityId, "inst");
    EXPECT_EQ(row.line, 3);

    std::string saved;
    EXPECT_TRUE(Scene::WriteSceneFile(world, scenePath, {.assetResolver = &resolver}));
    EXPECT_TRUE(ReadFile(scenePath, saved));
    EXPECT_NE(saved.find(lines), std::string::npos) << saved;

    const std::string start = "the instance has no parts, because its prefab did not load: " + prefabFile + ":";
    EXPECT_TRUE(row.message.starts_with(start)) << row.message;
    return row.message.substr(std::min(start.size(), row.message.size()));
}

// A load that left such an object out would lose it at the next save.
TEST(SceneIO, AnObjectWithoutAnIdIsRefusedInASceneAndInAPrefab)
{
    const auto scenePath = MakeTempPath("object_without_id.scene");
    for (const std::string header : {"[entity]", "[entity id=\"\"]", "[entity parent=\"root\"]"})
    {
        SCOPED_TRACE(header);
        const std::string objects = "[entity id=\"root\"]\n" + header + "\nName.value = \"Lamp\"\n";
        const std::string message = "Line 3: an [entity] section needs an id: [entity id=\"...\"]";
        ASSERT_TRUE(WriteFile(scenePath, "[scene name=\"S\" version=1]\n" + objects));
        ECS::World world;
        const Scene::SceneInstantiateResult readResult = Scene::ReadSceneInto(world, scenePath);
        ASSERT_FALSE(readResult);
        EXPECT_EQ(readResult.Error->line, 3);
        EXPECT_EQ(readResult.Error->message, message);
        EXPECT_EQ(ReasonOfTheRefusedPrefab("object_without_id", "[prefab version=1]\n" + objects), "3: " + message);
    }
}

// A prefab file whose header is still [blueprint ...] is refused with the conversion that fixes it.
TEST(SceneIO, PrefabFileWithABlueprintHeaderNamesTheMigrationScript)
{
    const std::string message = ReasonOfTheRefusedPrefab("blueprint_header", "[blueprint name=\"Crate\" version=1]\n"
                                                                             "[entity id=\"root\"]\n");
    EXPECT_TRUE(message.starts_with("1: Unknown section [blueprint] at line 1.")) << message;
    EXPECT_NE(message.find("convert_project.py"), std::string::npos) << message;
}

// A prefab has exactly one root, the entity with id "root"; a second one is refused with both lines
// and the fix.
TEST(SceneIO, PrefabWithTwoRootsIsRefusedWithBothLines)
{
    const std::string message = ReasonOfTheRefusedPrefab("two_roots", "[prefab version=1]\n"
                                                                      "[entity id=\"root\"]\n"
                                                                      "[entity id=\"other\"]\n");
    EXPECT_TRUE(message.starts_with("3: ")) << message;
    EXPECT_NE(message.find("two roots, \"root\" at line 2 and \"other\" at line 3"), std::string::npos) << message;
    EXPECT_NE(message.find("give \"other\" a parent"), std::string::npos) << message;
}

// An id holding '.', '/' or '~' is refused in a scene and in a prefab, with the line and the fix.
TEST(SceneIO, IdHoldingADotASlashOrATildeIsRefused)
{
    for (const char* id : {"a.b", "a/b", "a~b"})
    {
        const auto scenePath = MakeTempPath("id_separator.scene");
        ASSERT_TRUE(WriteFile(scenePath, std::string("[scene name=\"S\" version=1]\n[entity id=\"") + id + "\"]\n"));
        ECS::World world;
        const Scene::SceneInstantiateResult readResult = Scene::ReadSceneInto(world, scenePath);
        ASSERT_FALSE(readResult) << id;
        const std::string& message = readResult.Error->message;
        EXPECT_NE(message.find(std::string("Entity id \"") + id + "\" at line 2"), std::string::npos) << message;
        EXPECT_NE(message.find("Rename it, for example to \"a_b\""), std::string::npos) << message;

        const std::string prefabMessage = ReasonOfTheRefusedPrefab(
            "id_separator",
            std::string("[prefab version=1]\n[entity id=\"root\"]\n[entity id=\"") + id + "\" parent=\"root\"]\n");
        EXPECT_TRUE(prefabMessage.starts_with(std::string("3: Entity id \"") + id + "\" at line 3")) << prefabMessage;
        EXPECT_NE(prefabMessage.find("Rename it, for example to \"a_b\""), std::string::npos) << prefabMessage;
    }
}

// The policies SaveThenLoad_NavigationSourcePolicyOnEntitiesAndPrefabs authors, as `world` holds them.
static void ExpectNavigationSourcePolicies(ECS::World& world, const char* pass)
{
    using Components::NavigationSource;
    using Components::NavigationSourcePolicy;
    const auto* tree = world.GetComponent<NavigationSource>(FindByTag(world, "tree1"));
    ASSERT_NE(tree, nullptr) << pass;
    EXPECT_EQ(tree->Policy, NavigationSourcePolicy::Exclude) << pass;
    const ECS::EntityHandle crown = FindByTag(world, "tree1.crown");
    ASSERT_TRUE(crown.IsValid()) << pass;
    EXPECT_EQ(world.GetComponent<NavigationSource>(crown), nullptr) << pass;
    const auto* stairs = world.GetComponent<NavigationSource>(FindByTag(world, "stairs"));
    ASSERT_NE(stairs, nullptr) << pass;
    EXPECT_EQ(stairs->Policy, NavigationSourcePolicy::Include) << pass;
    const auto* step = world.GetComponent<NavigationSource>(FindByTag(world, "step"));
    ASSERT_NE(step, nullptr) << pass;
    EXPECT_EQ(step->Policy, NavigationSourcePolicy::Auto) << pass;
}

// The navigation bake's source policy is authored data: on a scene entity (Auto included, which
// overrides an ancestor's) and on a prefab's root it survives a load, a save and a second load;
// the prefab's child authors none and keeps none, so it goes on following the root.
TEST(SceneIO, SaveThenLoad_NavigationSourcePolicyOnEntitiesAndPrefabs)
{
    const auto dir = std::filesystem::temp_directory_path() / "GameEngine_SceneIOTests";
    const auto bpPath = (dir / "nav_source_tree.prefab").lexically_normal();
    const auto scenePath = (dir / "nav_source_scene.scene").lexically_normal();
    const auto outPath = (dir / "nav_source_scene_out.scene").lexically_normal();

    const std::string bp =
        "[prefab name=\"Tree\" version=1]\n"
        "\n"
        "[entity id=\"root\"]\n"
        "NavigationSource.Policy = Exclude\n"
        "\n"
        "[entity id=\"crown\" parent=\"root\"]\n"
        "Name.value = \"Crown\"\n";
    ASSERT_TRUE(WriteFile(bpPath, bp));

    const std::string scene =
        "[scene name=\"S\" version=1]\n"
        "[resource id=\"tree\" path=\"nav_source_tree.prefab\"]\n"
        "\n"
        "[prefab id=\"tree1\" source=\"tree\"]\n"
        "\n"
        "[entity id=\"stairs\"]\n"
        "NavigationSource.Policy = Include\n"
        "\n"
        "[entity id=\"step\" parent=\"stairs\"]\n"
        "NavigationSource.Policy = Auto\n";
    ASSERT_TRUE(WriteFile(scenePath, scene));

    ECS::World world;
    // The saver writes an instance's source path from the asset database.
    FakeAssetResolver resolver;
    resolver.SetRoot(dir);
    Scene::SceneReadOptions loadOptions{};
    loadOptions.AssetResolver = &resolver;
    ASSERT_TRUE(Scene::ReadSceneInto(world, scenePath, loadOptions));
    ExpectNavigationSourcePolicies(world, "loaded");

    Scene::SceneWriteOptions saveOptions{};
    saveOptions.preservePrefabInstances = true;
    saveOptions.assetResolver = &resolver;
    ASSERT_TRUE(Scene::WriteSceneFile(world, outPath, saveOptions));
    ECS::World reloaded;
    ASSERT_TRUE(Scene::ReadSceneInto(reloaded, outPath, loadOptions));
    ExpectNavigationSourcePolicies(reloaded, "saved and loaded again");
}

TEST(SceneIO, Save_PreservesSubsceneInstanceAndDoesNotFlatten)
{
    const auto dir = std::filesystem::temp_directory_path() / "GameEngine_SceneIOTests";
    const auto chunkPath = (dir / "chunk_a.scene").lexically_normal();
    const auto scenePath = (dir / "subscene_main.scene").lexically_normal();
    const auto outPath = (dir / "subscene_main_out.scene").lexically_normal();

    const std::string chunk =
        "[scene name=\"Chunk\" version=1]\n"
        "\n"
        "[entity id=\"root\"]\n"
        "Name.value = \"ChunkRoot\"\n";
    ASSERT_TRUE(WriteFile(chunkPath, chunk));

    const std::string scene =
        "[scene name=\"Main\" version=1]\n"
        "[resource id=\"chunk\" path=\"chunk_a.scene\"]\n"
        "\n"
        "[subscene id=\"area\" source=\"chunk\"]\n"
        "offset = (100, 0, 0)\n"
        "enabled = true\n";
    ASSERT_TRUE(WriteFile(scenePath, scene));

    ECS::World world;
    ASSERT_TRUE(Scene::ReadSceneInto(world, scenePath, Scene::SceneReadOptions{}));

    Scene::SceneWriteOptions so{};
    so.preserveSubscenes = true;
    ASSERT_TRUE(Scene::WriteSceneFile(world, outPath, so));

    std::string saved;
    ASSERT_TRUE(ReadFile(outPath, saved));
    EXPECT_NE(saved.find("[subscene id=\"area\""), std::string::npos);
    EXPECT_NE(saved.find("offset = (100, 0, 0)"), std::string::npos);
    EXPECT_EQ(saved.find("[entity id=\"area.root\""), std::string::npos);
}

// A scene may name its subscene by the path alone. A save into another file adds the GUID, and the next saves into that
// file change nothing. A save into the scene itself keeps the line as a person wrote it.
TEST(SceneIO, Save_WritesTheResourceOfASubsceneOnceIntoAFileThatIsSavedAgain)
{
    const auto dir = std::filesystem::temp_directory_path() / "GameEngine_SceneIOTests";
    const auto scenePath = MakeTempPath("subscene_by_path.scene");
    const auto slotPath = MakeTempPath("subscene_by_path_slot.scene");
    std::filesystem::remove(slotPath);
    ASSERT_TRUE(WriteFile(dir / "town.scene", "[scene name=\"Town\" version=1]\n[entity id=\"root\"]\nName.value = \"Town\"\n"));
    const std::string line = "[resource id=\"town\" path=\"town.scene\"]\n";
    ASSERT_TRUE(WriteFile(scenePath, "[scene name=\"Main\" version=1]\n" + line + "\n[subscene id=\"area\" source=\"town\"]\n"));

    FakeAssetResolver resolver;
    resolver.SetRoot(dir);
    ECS::World world;
    ASSERT_TRUE(Scene::ReadSceneInto(world, scenePath, {.AssetResolver = &resolver}));

    std::array<std::string, 3> saves;
    for (std::string& saved : saves)
    {
        ASSERT_TRUE(Scene::WriteSceneFile(world, slotPath, {.assetResolver = &resolver}));
        ASSERT_TRUE(ReadFile(slotPath, saved));
    }
    const std::string guid = resolver.GetOrCreateAssetGuid(dir / "town.scene").ToString();
    EXPECT_NE(saves[0].find(" path=\"town.scene\" guid=\"" + guid + "\"]\n"), std::string::npos) << saves[0];
    EXPECT_EQ(saves[1], saves[0]);
    EXPECT_EQ(saves[2], saves[0]);

    for (int save = 0; save < 2; ++save)
        ASSERT_TRUE(Scene::WriteSceneFile(world, scenePath, {.assetResolver = &resolver}));
    std::string inPlace;
    ASSERT_TRUE(ReadFile(scenePath, inPlace));
    EXPECT_NE(inPlace.find(line), std::string::npos) << inPlace;
    EXPECT_EQ(inPlace.find("[resource"), inPlace.rfind("[resource")) << inPlace;
}

// Nothing can name a [resource] without an id. A load accepts it, so a save does not lose it.
TEST(SceneIO, Save_AResourceLineWithoutAnIdStaysAsItIs)
{
    const auto dir = std::filesystem::temp_directory_path() / "GameEngine_SceneIOTests";
    const auto scenePath = MakeTempPath("resource_without_id.scene");
    ASSERT_TRUE(WriteFile(dir / "town.scene", "[scene name=\"Town\" version=1]\n[entity id=\"root\"]\n"));
    const std::string header = "[scene name=\"Main\" version=1]\n";
    ASSERT_TRUE(WriteFile(scenePath, header + "[resource id=\"town\" path=\"town.scene\"]\n"
                                              "[subscene id=\"area\" source=\"town\"]\n"));
    ECS::World world;
    ASSERT_TRUE(Scene::ReadSceneInto(world, scenePath));

    const std::string lines = "[resource path=\"town.scene\"]\n[resource id=\"\" path=\"Wall.mat\"]\n";
    ASSERT_TRUE(WriteFile(scenePath, header + lines));
    std::array<std::string, 2> saves;
    for (std::string& saved : saves)
    {
        ASSERT_TRUE(Scene::WriteSceneFile(world, scenePath));
        ASSERT_TRUE(ReadFile(scenePath, saved));
    }
    EXPECT_NE(saves[0].find(lines), std::string::npos) << saves[0];
    EXPECT_EQ(saves[1], saves[0]);

    ECS::World again;
    const Scene::SceneInstantiateResult readResult = Scene::ReadSceneInto(again, scenePath);
    EXPECT_TRUE(readResult) << "the subscene has no line of its own: " << saves[0];
}

TEST(SceneIO, Save_PreservesCommentBlocksBeforeSections)
{
    const auto dir = std::filesystem::temp_directory_path() / "GameEngine_SceneIOTests";
    const auto bpPath = (dir / "bp_comment.prefab").lexically_normal();
    const auto chunkPath = (dir / "chunk_comment.scene").lexically_normal();
    const auto scenePath = (dir / "comment_main.scene").lexically_normal();
    const auto outPath = (dir / "comment_main.scene").lexically_normal(); // overwrite to preserve comments

    const std::string bp =
        "[prefab name=\"BP\" version=1]\n"
        "\n"
        "[entity id=\"root\"]\n"
        "Name.value = \"BP\"\n";
    ASSERT_TRUE(WriteFile(bpPath, bp));

    const std::string chunk =
        "[scene name=\"Chunk\" version=1]\n"
        "\n"
        "[entity id=\"root\"]\n"
        "Name.value = \"Chunk\"\n";
    ASSERT_TRUE(WriteFile(chunkPath, chunk));

    const std::string scene =
        "; Header comment\n"
        "[scene name=\"Main\" version=1]\n"
        "[resource id=\"bp\" path=\"bp_comment.prefab\"]\n"
        "[resource id=\"chunk\" path=\"chunk_comment.scene\"]\n"
        "\n"
        "; Comment before prefab\n"
        "[prefab id=\"inst\" source=\"bp\"]\n"
        "\n"
        "; Comment before subscene\n"
        "[subscene id=\"area\" source=\"chunk\"]\n"
        "enabled = true\n";
    ASSERT_TRUE(WriteFile(scenePath, scene));

    ECS::World world;
    // The saver writes an instance's source path from the asset database.
    FakeAssetResolver resolver;
    resolver.SetRoot(dir);
    Scene::SceneReadOptions loadOptions{};
    loadOptions.AssetResolver = &resolver;
    ASSERT_TRUE(Scene::ReadSceneInto(world, scenePath, loadOptions));

    Scene::SceneWriteOptions so{};
    so.preservePrefabInstances = true;
    so.preserveSubscenes = true;
    so.assetResolver = &resolver;
    ASSERT_TRUE(Scene::WriteSceneFile(world, outPath, so));

    std::string saved;
    ASSERT_TRUE(ReadFile(outPath, saved));

    const size_t c1 = saved.find("; Comment before prefab");
    const size_t h1 = saved.find("[prefab id=\"inst\"");
    ASSERT_NE(c1, std::string::npos);
    ASSERT_NE(h1, std::string::npos);
    EXPECT_LT(c1, h1);

    const size_t c2 = saved.find("; Comment before subscene");
    const size_t h2 = saved.find("[subscene id=\"area\"");
    ASSERT_NE(c2, std::string::npos);
    ASSERT_NE(h2, std::string::npos);
    EXPECT_LT(c2, h2);
}

TEST(SceneIO, Save_PreservesEmbedBlocksOnOverwrite)
{
    const auto dir = std::filesystem::temp_directory_path() / "GameEngine_SceneIOTests";
    const auto scenePath = (dir / "embed_preserve.scene").lexically_normal();

    const std::string scene =
        "[scene name=\"Main\" version=1]\n"
        "\n"
        "[embed id=\"mat\" type=\"Material\"]\n"
        "albedo = (1, 0, 0)\n"
        "\n"
        "[entity id=\"e\"]\n"
        "Name.value = \"E\"\n";
    ASSERT_TRUE(WriteFile(scenePath, scene));

    ECS::World world;
    ASSERT_TRUE(Scene::ReadSceneInto(world, scenePath, Scene::SceneReadOptions{}));

    // Overwrite same file so comment/embed preservation can kick in.
    ASSERT_TRUE(Scene::WriteSceneFile(world, scenePath, Scene::SceneWriteOptions{}));

    std::string saved;
    ASSERT_TRUE(ReadFile(scenePath, saved));
    EXPECT_NE(saved.find("[embed id=\"mat\" type=\"Material\"]"), std::string::npos);
    EXPECT_NE(saved.find("albedo = (1, 0, 0)"), std::string::npos);
}

// A save over a file with an [include] section keeps the include line and the comment above it.
TEST(SceneIO, Save_PreservesIncludeAndItsCommentOnOverwrite)
{
    const auto dir = std::filesystem::temp_directory_path() / "GameEngine_SceneIOTests";
    const auto includePath = (dir / "include_preserve_common.scene").lexically_normal();
    const auto scenePath = (dir / "include_preserve.scene").lexically_normal();
    ASSERT_TRUE(WriteFile(includePath, "[scene name=\"Common\" version=1]\n"));

    const std::string scene =
        "[scene name=\"Main\" version=1]\n"
        "\n"
        "; Comment before include\n"
        "[include path=\"include_preserve_common.scene\"]\n"
        "\n"
        "[entity id=\"e\"]\n"
        "Name.value = \"E\"\n";
    ASSERT_TRUE(WriteFile(scenePath, scene));

    ECS::World world;
    ASSERT_TRUE(Scene::ReadSceneInto(world, scenePath, Scene::SceneReadOptions{}));
    ASSERT_TRUE(Scene::WriteSceneFile(world, scenePath, Scene::SceneWriteOptions{}));

    std::string saved;
    ASSERT_TRUE(ReadFile(scenePath, saved));
    const size_t comment = saved.find("; Comment before include");
    const size_t include = saved.find("[include path=\"include_preserve_common.scene\"]");
    ASSERT_NE(include, std::string::npos) << saved;
    ASSERT_NE(comment, std::string::npos) << saved;
    EXPECT_LT(comment, include);
}

// One blank line separates two sections, and a second save of an unchanged scene writes the same bytes.
TEST(SceneIO, Save_TwiceWritesTheSameBytesWithOneBlankLineBetweenSections)
{
    const auto scenePath = MakeTempPath("save_twice_same_bytes.scene");
    const std::string scene =
        "; File comment\n"
        "\n"
        "[scene name=\"SaveTwice\" version=1]\n"
        "\n"
        "; Resource comment\n"
        "[resource id=\"a\" path=\"a.mesh\" guid=\"0123456f-89ab-cdef-0123-456789abcde1\"]\n"
        "[resource id=\"b\" path=\"b.mesh\" guid=\"0123456f-89ab-cdef-0123-456789abcde2\"]\n"
        "\n"
        "[embed id=\"mat\" type=\"Material\" guid=\"0123456f-89ab-cdef-0123-456789abcde3\"]\n"
        "albedo = (1, 0, 0)\n"
        "\n"
        "; Entity comment\n"
        "[entity id=\"first\"]\n"
        "Name.value = \"First\"\n"
        "\n"
        "[entity id=\"second\"]\n"
        "Name.value = \"Second\"\n";
    ASSERT_TRUE(WriteFile(scenePath, scene));

    ECS::World world;
    ASSERT_TRUE(Scene::ReadSceneInto(world, scenePath, Scene::SceneReadOptions{}));
    ASSERT_TRUE(Scene::WriteSceneFile(world, scenePath, Scene::SceneWriteOptions{}));
    std::string first;
    ASSERT_TRUE(ReadFile(scenePath, first));
    ASSERT_TRUE(Scene::WriteSceneFile(world, scenePath, Scene::SceneWriteOptions{}));
    std::string second;
    ASSERT_TRUE(ReadFile(scenePath, second));

    EXPECT_EQ(first, second) << "lines: " << std::count(first.begin(), first.end(), '\n') << " then "
                             << std::count(second.begin(), second.end(), '\n') << " lines";
    EXPECT_EQ(second.find("\n\n\n"), std::string::npos) << second;
    EXPECT_NE(second.find("\n\n; Entity comment\n[entity id=\"first\"]"), std::string::npos) << second;
    EXPECT_NE(second.find("\n\n[entity id=\"second\"]"), std::string::npos) << second;
}

// A comment after the last section stays at the end of the file, and a second save writes the same bytes.
TEST(SceneIO, Save_KeepsTheCommentAtTheEndOfTheFile)
{
    const auto scenePath = MakeTempPath("save_keeps_tail_comment.scene");
    ASSERT_TRUE(WriteFile(scenePath,
                          "[scene name=\"Tail\" version=1]\n\n[entity id=\"e\"]\nName.value = \"E\"\n\n"
                          "[embed id=\"mat\" type=\"Material\" guid=\"0123456f-89ab-cdef-0123-456789abcde3\"]\n"
                          "albedo = (1, 0, 0)\n; Tail note\n"));

    ECS::World world;
    ASSERT_TRUE(Scene::ReadSceneInto(world, scenePath, Scene::SceneReadOptions{}));
    ASSERT_TRUE(Scene::WriteSceneFile(world, scenePath, Scene::SceneWriteOptions{}));
    std::string first;
    ASSERT_TRUE(ReadFile(scenePath, first));
    ASSERT_TRUE(Scene::WriteSceneFile(world, scenePath, Scene::SceneWriteOptions{}));
    std::string second;
    ASSERT_TRUE(ReadFile(scenePath, second));

    EXPECT_EQ(first, second);
    EXPECT_TRUE(second.ends_with("\n; Tail note\n")) << second;
    EXPECT_EQ(second.find("; Tail note"), second.rfind("; Tail note")) << second;
}

// ---------------------------------------------------------------------------
// Embed identity persistence.
//
// An [embed] block's identity used to be derived from the containing scene's
// GUID at every load, so renaming a scene with N embeds changed N+1 identities.
// The identity is now written into the block; derivation survives only as the
// fallback for files authored before the attribute existed.
// ---------------------------------------------------------------------------

// The frozen legacy derivation, spelled out independently of SceneIO so the
// fallback tests would fail if SceneIO's formula ever drifted.
static GUID LegacyEmbedGuid(const GUID& sceneGuid, const std::string& embedId)
{
    return GUID::Derive(sceneGuid, "embed:" + embedId);
}

// A scene whose only entity references embed "mat". `embedHeaderExtra` is
// appended inside the [embed] header (e.g. R"( guid="...")").
static std::string MakeEmbedIdentityScene(const std::string& embedHeaderExtra)
{
    return "[scene name=\"EmbedIdentity\" version=1]\n"
           "\n"
           "[embed id=\"mat\" type=\"Material\"" +
           embedHeaderExtra +
           "]\n"
           "albedo = (1, 0, 0)\n"
           "\n"
           "[entity id=\"e\"]\n"
           "MatUser.material = #mat\n";
}

// Loads the scene and returns the GUID string the embed reference resolved to.
static std::string ResolvedEmbedGuidString(const std::filesystem::path& scenePath,
                                           Scene::ISceneAssetResolver* resolver)
{
    ECS::World world;
    Scene::SceneReadOptions opts;
    Scene::SceneInstantiateOptions instantiateOptions;
    instantiateOptions.ClearWorldFirst = true;
    opts.AssetResolver = resolver;
    if (!Scene::ReadSceneInto(world, scenePath, opts, instantiateOptions))
        return {};
    const auto e = FindByTag(world, "e");
    if (!e.IsValid())
        return {};
    const auto* m = world.GetComponent<MatUser>(e);
    return m ? std::string(m->guid) : std::string{};
}

TEST(SceneIO, EmbedIdentity_PersistedGuidWinsOverDerivation)
{
    const auto scenePath = MakeTempPath("embed_identity_persisted.scene");
    const GUID persisted("0123456f-89ab-cdef-0123-456789abcdef");
    ASSERT_FALSE(persisted.IsNull());
    ASSERT_TRUE(WriteFile(scenePath, MakeEmbedIdentityScene(" guid=\"" + persisted.ToString() + "\"")));

    FakeAssetResolver resolver;
    resolver.SetRoot(scenePath.parent_path());
    const GUID sceneGuid = resolver.GetOrCreateAssetGuid(scenePath);

    EXPECT_EQ(ResolvedEmbedGuidString(scenePath, &resolver), persisted.ToString());
    // Guard against a false pass: the persisted value must differ from what
    // derivation would have produced, or this test proves nothing.
    EXPECT_NE(persisted, LegacyEmbedGuid(sceneGuid, "mat"));
}

TEST(SceneIO, EmbedIdentity_WithoutGuidFallsBackToLegacyDerivation)
{
    const auto scenePath = MakeTempPath("embed_identity_legacy.scene");
    ASSERT_TRUE(WriteFile(scenePath, MakeEmbedIdentityScene("")));

    FakeAssetResolver resolver;
    resolver.SetRoot(scenePath.parent_path());
    const GUID sceneGuid = resolver.GetOrCreateAssetGuid(scenePath);

    EXPECT_EQ(ResolvedEmbedGuidString(scenePath, &resolver),
              LegacyEmbedGuid(sceneGuid, "mat").ToString());
}

TEST(SceneIO, EmbedIdentity_MalformedGuidFallsBackToLegacyDerivation)
{
    const auto scenePath = MakeTempPath("embed_identity_malformed.scene");
    ASSERT_TRUE(WriteFile(scenePath, MakeEmbedIdentityScene(" guid=\"not-a-guid\"")));

    FakeAssetResolver resolver;
    resolver.SetRoot(scenePath.parent_path());
    const GUID sceneGuid = resolver.GetOrCreateAssetGuid(scenePath);

    // Must land on the derivation, not on a null identity.
    EXPECT_EQ(ResolvedEmbedGuidString(scenePath, &resolver),
              LegacyEmbedGuid(sceneGuid, "mat").ToString());
}

TEST(SceneIO, Save_PersistsDerivedEmbedIdentityOnFirstWrite)
{
    const auto scenePath = MakeTempPath("embed_identity_migrate.scene");
    ASSERT_TRUE(WriteFile(scenePath, MakeEmbedIdentityScene("")));

    FakeAssetResolver resolver;
    resolver.SetRoot(scenePath.parent_path());
    const GUID sceneGuid = resolver.GetOrCreateAssetGuid(scenePath);
    const GUID expected = LegacyEmbedGuid(sceneGuid, "mat");

    ECS::World world;
    Scene::SceneReadOptions loadOpts;
    Scene::SceneInstantiateOptions instantiateOptions;
    instantiateOptions.ClearWorldFirst = true;
    loadOpts.AssetResolver = &resolver;
    ASSERT_TRUE(Scene::ReadSceneInto(world, scenePath, loadOpts, instantiateOptions));

    Scene::SceneWriteOptions saveOpts{};
    saveOpts.assetResolver = &resolver;
    ASSERT_TRUE(Scene::WriteSceneFile(world, scenePath, saveOpts));

    std::string saved;
    ASSERT_TRUE(ReadFile(scenePath, saved));
    // Migration in place: the identity written is the one this file already had.
    EXPECT_NE(saved.find("[embed id=\"mat\" type=\"Material\" guid=\"" + expected.ToString() + "\"]"),
              std::string::npos);
    EXPECT_NE(saved.find("albedo = (1, 0, 0)"), std::string::npos);

    // Closing the round trip on the block that was migrated: the header this save
    // produced, read back, resolves to the identity the file started with.
    const size_t headerBegin = saved.find("[embed ");
    ASSERT_NE(headerBegin, std::string::npos);
    const size_t headerEnd = saved.find('\n', headerBegin);
    ASSERT_NE(headerEnd, std::string::npos);
    const std::string savedHeader = saved.substr(headerBegin, headerEnd - headerBegin);

    const auto reloadPath = MakeTempPath("embed_identity_migrate_reload.scene");
    ASSERT_TRUE(WriteFile(reloadPath,
                          "[scene name=\"EmbedIdentity\" version=1]\n"
                          "\n" +
                              savedHeader +
                              "\n"
                              "albedo = (1, 0, 0)\n"
                              "\n"
                              "[entity id=\"e\"]\n"
                              "MatUser.material = #mat\n"));
    // Resolved from a different path than the one it was derived at, so a pass
    // can only come from the persisted attribute.
    EXPECT_EQ(ResolvedEmbedGuidString(reloadPath, &resolver), expected.ToString());
}

TEST(SceneIO, Save_DoesNotRewriteAnExistingEmbedGuid)
{
    const auto scenePath = MakeTempPath("embed_identity_idempotent.scene");
    const GUID persisted("0123456f-89ab-cdef-0123-456789abcdef");
    ASSERT_TRUE(WriteFile(scenePath, MakeEmbedIdentityScene(" guid=\"" + persisted.ToString() + "\"")));

    FakeAssetResolver resolver;
    resolver.SetRoot(scenePath.parent_path());

    ECS::World world;
    Scene::SceneReadOptions loadOpts;
    Scene::SceneInstantiateOptions instantiateOptions;
    instantiateOptions.ClearWorldFirst = true;
    loadOpts.AssetResolver = &resolver;
    ASSERT_TRUE(Scene::ReadSceneInto(world, scenePath, loadOpts, instantiateOptions));

    // Each save re-reads the file on disk to collect the blocks it preserves, so
    // saving twice puts the second save on the first save's output — the path that
    // would double-stamp the attribute.
    Scene::SceneWriteOptions saveOpts{};
    saveOpts.assetResolver = &resolver;
    ASSERT_TRUE(Scene::WriteSceneFile(world, scenePath, saveOpts));
    ASSERT_TRUE(Scene::WriteSceneFile(world, scenePath, saveOpts));

    std::string saved;
    ASSERT_TRUE(ReadFile(scenePath, saved));
    // The authored identity survives untouched, and exactly one guid= is present
    // in the [embed] header.
    const size_t headerBegin = saved.find("[embed ");
    ASSERT_NE(headerBegin, std::string::npos);
    const size_t headerEnd = saved.find('\n', headerBegin);
    ASSERT_NE(headerEnd, std::string::npos);
    const std::string header = saved.substr(headerBegin, headerEnd - headerBegin);

    EXPECT_NE(header.find("guid=\"" + persisted.ToString() + "\""), std::string::npos);
    const size_t firstGuid = header.find("guid=");
    ASSERT_NE(firstGuid, std::string::npos);
    EXPECT_EQ(header.find("guid=", firstGuid + 1), std::string::npos);
}

// Without a resolver, save cannot reproduce the registry-backed identity a real
// load resolves, so it must not guess one: the block stays as authored rather
// than being frozen to a path-derived GUID.
TEST(SceneIO, Save_WithoutResolverLeavesEmbedIdentityUnstamped)
{
    const auto scenePath = MakeTempPath("embed_identity_no_resolver.scene");
    ASSERT_TRUE(WriteFile(scenePath, MakeEmbedIdentityScene("")));

    ECS::World world;
    ASSERT_TRUE(Scene::ReadSceneInto(world, scenePath, Scene::SceneReadOptions{}));
    ASSERT_TRUE(Scene::WriteSceneFile(world, scenePath, Scene::SceneWriteOptions{}));

    std::string saved;
    ASSERT_TRUE(ReadFile(scenePath, saved));
    EXPECT_NE(saved.find("[embed id=\"mat\" type=\"Material\"]"), std::string::npos);
    EXPECT_EQ(saved.find("guid="), std::string::npos);
}

// The defect this slice closes, and its fix, in one test: identical bytes loaded
// from two different paths. Derived identity moves with the path (a rename of a
// scene with N embeds changes N+1 identities); persisted identity does not, so a
// rename moves exactly one GUID — the scene's own.
TEST(SceneIO, EmbedIdentity_SurvivesSceneRename_UnlikeDerivedIdentity)
{
    const auto beforePath = MakeTempPath("embed_rename_before.scene");
    const auto afterPath = MakeTempPath("embed_rename_after.scene");

    FakeAssetResolver resolver;
    resolver.SetRoot(beforePath.parent_path());

    // Legacy: no persisted identity — the embed GUID follows the file name.
    ASSERT_TRUE(WriteFile(beforePath, MakeEmbedIdentityScene("")));
    ASSERT_TRUE(WriteFile(afterPath, MakeEmbedIdentityScene("")));
    const std::string legacyBefore = ResolvedEmbedGuidString(beforePath, &resolver);
    const std::string legacyAfter = ResolvedEmbedGuidString(afterPath, &resolver);
    ASSERT_FALSE(legacyBefore.empty());
    EXPECT_NE(legacyBefore, legacyAfter);

    // Persisted: the same bytes at either path resolve to one identity.
    const GUID persisted("0123456f-89ab-cdef-0123-456789abcdef");
    const std::string src = MakeEmbedIdentityScene(" guid=\"" + persisted.ToString() + "\"");
    ASSERT_TRUE(WriteFile(beforePath, src));
    ASSERT_TRUE(WriteFile(afterPath, src));
    EXPECT_EQ(ResolvedEmbedGuidString(beforePath, &resolver), persisted.ToString());
    EXPECT_EQ(ResolvedEmbedGuidString(afterPath, &resolver), persisted.ToString());
}

// A scene rename heals the container's own GUID through a redirect (S2). That
// redirect must not reach the embed: persisted identity is not derived from the
// container, so no subasset cascade rows are owed for it, and the embed keeps
// resolving to exactly what the file says.
TEST(SceneIO, EmbedIdentity_PersistedIdentityIsUnaffectedByContainerRedirect)
{
    const auto scenePath = MakeTempPath("embed_identity_container_redirect.scene");
    const GUID persisted("0123456f-89ab-cdef-0123-456789abcdef");
    ASSERT_TRUE(WriteFile(scenePath, MakeEmbedIdentityScene(" guid=\"" + persisted.ToString() + "\"")));

    FakeAssetResolver resolver;
    resolver.SetRoot(scenePath.parent_path());
    const GUID sceneGuidBefore = GUID::Derive(GUID::Null(), "stale-scene-identity");
    const GUID sceneGuidAfter = resolver.GetOrCreateAssetGuid(scenePath);
    ASSERT_NE(sceneGuidBefore, sceneGuidAfter);

    // The container's rename heal — the one GUID that moves.
    resolver.AddRedirect(sceneGuidBefore, sceneGuidAfter);

    EXPECT_EQ(ResolvedEmbedGuidString(scenePath, &resolver), persisted.ToString());
    // The cascade B2 emits for derive-based subassets would have rebound the embed
    // to Derive(after, "embed:mat"); scene embeds journal no derive keys, so it
    // must not exist. Asserting the absence keeps a future wiring honest.
    EXPECT_NE(persisted, LegacyEmbedGuid(sceneGuidAfter, "mat"));
    EXPECT_NE(ResolvedEmbedGuidString(scenePath, &resolver),
              LegacyEmbedGuid(sceneGuidAfter, "mat").ToString());
}

TEST(SceneIO, EmbedConsumer_ResolvesMaterialEmbedToAssetReference)
{
    const auto scenePath = MakeTempPath("embed_material_ref.scene");
    const std::string src =
        "[scene name=\"EmbedMat\" version=1]\n"
        "\n"
        "[embed id=\"mat\" type=\"Material\"]\n"
        "albedo = (1, 0, 0)\n"
        "\n"
        "[entity id=\"e\"]\n"
        "MatUser.material = #mat\n";
    ASSERT_TRUE(WriteFile(scenePath, src));

    struct TestEmbedMaterializer final : Scene::ISceneEmbedMaterializer
    {
        int calls = 0;
        std::unordered_map<GUID, int> callsByGuid;

        bool Materialize(const Scene::SceneReadContext& /*ctx*/,
                         const GUID& embedGuid,
                         std::string_view /*embedId*/,
                         AssetType assetType,
                         std::string_view /*embedTypeName*/,
                         const std::unordered_map<std::string, std::string>& properties,
                         AssetReference& outRef,
                         std::string* /*outError*/) override
        {
            ++calls;
            ++callsByGuid[embedGuid];
            // The embed block should be visible here.
            EXPECT_NE(properties.find("albedo"), properties.end());
            outRef = AssetReference(embedGuid, assetType, "<test-embed>");
            return true;
        }
    } mat;

    ECS::World world;
    Scene::SceneInstantiateOptions opts{};
    opts.ClearWorldFirst = true;
    opts.EmbedMaterializer = &mat;
    ASSERT_TRUE(Scene::ReadSceneInto(world, scenePath, {}, opts));

    auto e = FindByTag(world, "e");
    ASSERT_TRUE(e.IsValid());
    auto* m = world.GetComponent<MatUser>(e);
    ASSERT_NE(m, nullptr);
    EXPECT_NE(m->guid[0], '\0');
    EXPECT_EQ(m->type, AssetType::Material);

    EXPECT_EQ(mat.calls, 1);
    EXPECT_EQ(mat.callsByGuid.size(), 1u);
}

TEST(SceneIO, EmbedMaterialization_CachesPerEmbedGuid)
{
    const auto scenePath = MakeTempPath("embed_material_cache.scene");
    const std::string src =
        "[scene name=\"EmbedCache\" version=1]\n"
        "\n"
        "[embed id=\"mat\" type=\"Material\"]\n"
        "albedo = (1, 0, 0)\n"
        "\n"
        "[entity id=\"a\"]\n"
        "MatUser.material = #mat\n"
        "\n"
        "[entity id=\"b\"]\n"
        "MatUser.material = #mat\n";
    ASSERT_TRUE(WriteFile(scenePath, src));

    struct TestEmbedMaterializer final : Scene::ISceneEmbedMaterializer
    {
        int calls = 0;
        bool Materialize(const Scene::SceneReadContext& /*ctx*/,
                         const GUID& embedGuid,
                         std::string_view /*embedId*/,
                         AssetType assetType,
                         std::string_view /*embedTypeName*/,
                         const std::unordered_map<std::string, std::string>& /*properties*/,
                         AssetReference& outRef,
                         std::string* /*outError*/) override
        {
            ++calls;
            outRef = AssetReference(embedGuid, assetType, "<test-embed>");
            return true;
        }
    } mat;

    ECS::World world;
    Scene::SceneInstantiateOptions opts{};
    opts.ClearWorldFirst = true;
    opts.EmbedMaterializer = &mat;
    ASSERT_TRUE(Scene::ReadSceneInto(world, scenePath, {}, opts));

    auto a = FindByTag(world, "a");
    auto b = FindByTag(world, "b");
    ASSERT_TRUE(a.IsValid());
    ASSERT_TRUE(b.IsValid());

    auto* ma = world.GetComponent<MatUser>(a);
    auto* mb = world.GetComponent<MatUser>(b);
    ASSERT_NE(ma, nullptr);
    ASSERT_NE(mb, nullptr);
    EXPECT_EQ(ma->type, AssetType::Material);
    EXPECT_EQ(mb->type, AssetType::Material);
    EXPECT_STREQ(ma->guid, mb->guid);

    EXPECT_EQ(mat.calls, 1);
}

// A materializer that resolves the embed under construction through the load context is refused there,
// so no embed reaches itself through its own lines.
TEST(SceneIO, EmbedMaterialization_RefusesAnEmbedThatNamesItselfWhileItIsBuilt)
{
    const auto scenePath = MakeTempPath("embed_material_names_itself.scene");
    ASSERT_TRUE(WriteFile(scenePath, "[scene name=\"EmbedSelf\" version=1]\n\n"
                                     "[embed id=\"mat\" type=\"Material\"]\nalbedo = (1, 0, 0)\n\n"
                                     "[entity id=\"e\"]\nMatUser.material = #mat\n"));

    // Resolves its own embed once more from inside Materialize; the depth bound stops the test, not the engine.
    constexpr int kDepthBound = 2;
    struct SelfNamingMaterializer final : Scene::ISceneEmbedMaterializer
    {
        int depth = 0;
        int deepest = 0;
        std::string innerError;
        bool Materialize(const Scene::SceneReadContext& ctx,
                         const GUID& embedGuid,
                         std::string_view embedId,
                         AssetType assetType,
                         std::string_view /*embedTypeName*/,
                         const std::unordered_map<std::string, std::string>& /*properties*/,
                         AssetReference& outRef,
                         std::string* outError) override
        {
            deepest = std::max(deepest, ++depth);
            const bool resolved = depth <= kDepthBound && ResolveItself(ctx, embedId, outError);
            --depth;
            if (resolved)
                outRef = AssetReference(embedGuid, assetType, "<test-embed>");
            return resolved;
        }
        bool ResolveItself(const Scene::SceneReadContext& ctx, std::string_view embedId, std::string* outError)
        {
            AssetReference inner;
            if (Scene::TryResolveResourceIdToAssetReference(ctx, embedId, inner, &innerError))
                return true;
            *outError = innerError;
            return false;
        }
    } mat;

    ECS::World world;
    Scene::SceneInstantiateOptions opts{};
    opts.ClearWorldFirst = true;
    opts.EmbedMaterializer = &mat;
    (void)Scene::ReadSceneInto(world, scenePath, {}, opts);

    EXPECT_EQ(mat.deepest, 1);
    EXPECT_NE(mat.innerError.find("names itself"), std::string::npos) << mat.innerError;
}

TEST(SceneIO, EmbedConsumer_DegradesOnUnsupportedEmbedAssetType)
{
    const auto scenePath = MakeTempPath("embed_unknown_ref.scene");
    const std::string src =
        "[scene name=\"EmbedBad\" version=1]\n"
        "\n"
        "[embed id=\"x\" type=\"NotARealAssetType\"]\n"
        "foo = 1\n"
        "\n"
        "[entity id=\"e\"]\n"
        "MatUser.material = #x\n";
    ASSERT_TRUE(WriteFile(scenePath, src));

    ECS::World world;
    Scene::SceneReadOptions opts{};
    const Scene::SceneInstantiateResult readResult = Scene::ReadSceneInto(world, scenePath, opts);
    EXPECT_TRUE(readResult);
    const Scene::SceneDegradation& degradation = readResult.Degradation;

    ASSERT_EQ(degradation.skips.size(), 1u);
    EXPECT_EQ(degradation.skips[0].file.lexically_normal(), scenePath.lexically_normal());
    EXPECT_EQ(degradation.skips[0].line, 7);
    EXPECT_NE(degradation.skips[0].message.find("unsupported asset type"), std::string::npos)
        << degradation.skips[0].message;
}

// A scene whose only entity renders with the material embed "mat", whose body is `embedBody`.
static std::string MakeMaterialEmbedScene(const std::string& embedBody)
{
    return "[scene name=\"EmbeddedMaterial\" version=1]\n"
           "\n"
           "[embed id=\"mat\" type=\"Material\"]\n" +
           embedBody +
           "\n"
           "[entity id=\"e\"]\n"
           "MeshRenderer.material = #mat\n";
}

// A load through the engine's embed materializer: the material that the entity renders with (null
// when it has none) and the lines that did not apply.
struct EmbeddedMaterialLoad
{
    SharedPtr<MaterialAsset> Material;
    Scene::SceneDegradation Degradation;
};

static EmbeddedMaterialLoad LoadWithEngineEmbedMaterializer(const std::filesystem::path& scenePath, AssetManager& assets)
{
    Scene::SceneEngineEmbedMaterializer materializer(assets);
    ECS::World world;
    Scene::SceneInstantiateOptions options;
    options.ClearWorldFirst = true;
    options.EmbedMaterializer = &materializer;
    Scene::SceneInstantiateResult result = Scene::ReadSceneInto(world, scenePath, {}, options);
    EXPECT_TRUE(result);

    EmbeddedMaterialLoad load;
    load.Degradation = std::move(result.Degradation);
    const ECS::EntityHandle entity = FindByTag(world, "e");
    const auto* renderer = entity.IsValid() ? world.GetComponent<Components::MeshRenderer>(entity) : nullptr;
    if (renderer && !renderer->materialAssetGuid.IsNull())
        load.Material = std::dynamic_pointer_cast<MaterialAsset>(assets.GetAsset(renderer->materialAssetGuid.ToGuid()));
    return load;
}

static std::string FirstSkipMessage(const EmbeddedMaterialLoad& load)
{
    return load.Degradation.skips.empty() ? std::string() : load.Degradation.skips[0].message;
}

TEST(SceneIO, EngineEmbedMaterializer_LoadsMaterialEmbedWithItsColor)
{
    const auto scenePath = MakeTempPath("embed_material_engine_color.scene");
    ASSERT_TRUE(WriteFile(scenePath, MakeMaterialEmbedScene("baseColor = (1, 0, 0, 1)\n")));

    AssetManager assets;
    const EmbeddedMaterialLoad load = LoadWithEngineEmbedMaterializer(scenePath, assets);
    ASSERT_NE(load.Material, nullptr) << FirstSkipMessage(load);
    EXPECT_TRUE(load.Degradation.skips.empty()) << FirstSkipMessage(load);
    EXPECT_TRUE(load.Material->IsLoaded());
    const MaterialDocument& document = load.Material->GetDocument();
    EXPECT_EQ(document.materialName, "mat");
    ASSERT_TRUE(document.properties.contains("baseColor"));
    EXPECT_EQ(document.properties.at("baseColor"), MaterialValue(std::vector<float>{1.0f, 0.0f, 0.0f, 1.0f}));
}

TEST(SceneIO, EngineEmbedMaterializer_LoadsBooleanProperty)
{
    const auto scenePath = MakeTempPath("embed_material_engine_bool.scene");
    ASSERT_TRUE(WriteFile(scenePath, MakeMaterialEmbedScene("enableClearCoat = true\n")));

    AssetManager assets;
    const EmbeddedMaterialLoad load = LoadWithEngineEmbedMaterializer(scenePath, assets);
    ASSERT_NE(load.Material, nullptr) << FirstSkipMessage(load);
    const MaterialDocument& document = load.Material->GetDocument();
    ASSERT_TRUE(document.properties.contains("enableClearCoat"));
    EXPECT_EQ(document.properties.at("enableClearCoat"), MaterialValue(true));
}

TEST(SceneIO, EngineEmbedMaterializer_LoadsNumberProperty)
{
    const auto scenePath = MakeTempPath("embed_material_engine_number.scene");
    ASSERT_TRUE(WriteFile(scenePath, MakeMaterialEmbedScene("roughness = 0.25\n")));

    AssetManager assets;
    const EmbeddedMaterialLoad load = LoadWithEngineEmbedMaterializer(scenePath, assets);
    ASSERT_NE(load.Material, nullptr) << FirstSkipMessage(load);
    const MaterialDocument& document = load.Material->GetDocument();
    ASSERT_TRUE(document.properties.contains("roughness"));
    EXPECT_EQ(document.properties.at("roughness"), MaterialValue(0.25f));
}

TEST(SceneIO, EngineEmbedMaterializer_LoadsTextureSlot)
{
    const auto scenePath = MakeTempPath("embed_material_engine_texture.scene");
    const std::string textureGuid = "0123456f-89ab-cdef-0123-456789abcdef";
    ASSERT_TRUE(WriteFile(scenePath, MakeMaterialEmbedScene("texture.albedoMap = [path=\"Textures/albedo.png\" guid=\"" +
                                                            textureGuid + "\"]\n")));

    AssetManager assets;
    const EmbeddedMaterialLoad load = LoadWithEngineEmbedMaterializer(scenePath, assets);
    ASSERT_NE(load.Material, nullptr) << FirstSkipMessage(load);
    const MaterialDocument& document = load.Material->GetDocument();
    ASSERT_TRUE(document.textures.contains("albedoMap"));
    EXPECT_EQ(document.textures.at("albedoMap"), textureGuid);
}

// One run of the program with a world. Its asset manager holds no material of an earlier run.
class EmbeddedMaterialRun
{
  public:
    explicit EmbeddedMaterialRun(FakeAssetResolver& resolver) : m_Resolver(resolver) {}

    void Load(const std::filesystem::path& scenePath)
    {
        Scene::SceneEngineEmbedMaterializer materializer(m_Assets);
        Scene::SceneReadOptions readOptions;
        readOptions.AssetResolver = &m_Resolver;
        Scene::SceneInstantiateOptions options;
        options.EmbedMaterializer = &materializer;
        const Scene::SceneInstantiateResult result = Scene::ReadSceneInto(m_World, scenePath, readOptions, options);
        ASSERT_TRUE(result) << result.Error->message;
        ASSERT_TRUE(result.Degradation.skips.empty()) << result.Degradation.skips[0].message;
    }

    // Saves the world to `target`, with the sections that `source` holds, and gives the text of the file.
    void Save(const std::filesystem::path& source, const std::filesystem::path& target, std::string& text)
    {
        const std::optional<Scene::KeptSceneLines> kept = Scene::ReadKeptSceneLines(source, &m_Resolver);
        ASSERT_TRUE(kept);
        Save(*kept, target, text);
    }

    void Save(const Scene::KeptSceneLines& kept, const std::filesystem::path& target, std::string& text)
    {
        Scene::SceneWriteOptions options;
        options.assetResolver = &m_Resolver;
        options.keptLines = &kept;
        const Scene::SceneIOResult result = Scene::WriteSceneFile(m_World, target, options);
        ASSERT_TRUE(result) << result.Error->message;
        ASSERT_TRUE(ReadFile(target, text));
    }

    // The roughness of the material of the entity `id`. Null when no loaded material is on it.
    std::optional<MaterialValue> Roughness(std::string_view id)
    {
        const ECS::EntityHandle entity = FindByTag(m_World, std::string(id));
        const auto* renderer = entity.IsValid() ? m_World.GetComponent<Components::MeshRenderer>(entity) : nullptr;
        if (!renderer || !m_Assets.IsAssetLoaded(renderer->materialAssetGuid.ToGuid()))
            return std::nullopt;
        const auto material =
            std::dynamic_pointer_cast<MaterialAsset>(m_Assets.GetAsset(renderer->materialAssetGuid.ToGuid()));
        return material ? std::optional(material->GetDocument().properties.at("roughness")) : std::nullopt;
    }

  private:
    FakeAssetResolver& m_Resolver;
    AssetManager m_Assets;
    ECS::World m_World;
};

// Open the scene, save it two times, close the program, open the scene again.
TEST(SceneIO, Save_AMaterialOfTheSceneFileIsThereInTheNextRun)
{
    const TestUtils::ScopedTempDir root(TestUtils::MakeUniqueTempDirectory("SceneIOEmbedNextRun"));
    const auto scenePath = root.Path() / "Yard.scene";
    ASSERT_TRUE(WriteFile(scenePath, "[scene name=\"Yard\" version=1]\n\n"
                                     "[embed id=\"red_paint\" type=\"Material\"]\nroughness = 0.25\n\n"
                                     "[entity id=\"shed\"]\nMeshRenderer.material = #red_paint\n"));
    FakeAssetResolver resolver;
    resolver.SetRoot(root.Path());

    std::string saved;
    {
        EmbeddedMaterialRun run(resolver);
        ASSERT_NO_FATAL_FAILURE(run.Load(scenePath));
        ASSERT_EQ(run.Roughness("shed"), MaterialValue(0.25f));
        ASSERT_NO_FATAL_FAILURE(run.Save(scenePath, scenePath, saved));
        ASSERT_NO_FATAL_FAILURE(run.Save(scenePath, scenePath, saved));
        EXPECT_EQ(run.Roughness("shed"), MaterialValue(0.25f)) << "a save takes no material from the open scene";
    }

    EXPECT_NE(saved.find("MeshRenderer.material = #red_paint\n"), std::string::npos) << saved;
    EmbeddedMaterialRun nextRun(resolver);
    ASSERT_NO_FATAL_FAILURE(nextRun.Load(scenePath));
    EXPECT_EQ(nextRun.Roughness("shed"), MaterialValue(0.25f)) << saved;
}

// The line of the entity has the GUID of the section in place of its name: the next save brings the material back.
TEST(SceneIO, Save_AMaterialWhoseLineHasOnlyItsGuidIsBackInTheNextRun)
{
    const TestUtils::ScopedTempDir root(TestUtils::MakeUniqueTempDirectory("SceneIOEmbedGuidLine"));
    const auto scenePath = root.Path() / "Yard.scene";
    const std::string guid = GUID::Generate().ToString();
    ASSERT_TRUE(WriteFile(scenePath, "[scene name=\"Yard\" version=1]\n\n[embed id=\"red_paint\" type=\"Material\" guid=\"" +
                                         guid + "\"]\nroughness = 0.25\n\n[entity id=\"shed\"]\nMeshRenderer.material = [guid=\"" +
                                         guid + "\"]\n"));
    FakeAssetResolver resolver;
    resolver.SetRoot(root.Path());

    std::string saved;
    {
        EmbeddedMaterialRun run(resolver);
        ASSERT_NO_FATAL_FAILURE(run.Load(scenePath));
        EXPECT_FALSE(run.Roughness("shed").has_value()) << "only a line with a name builds the material";
        ASSERT_NO_FATAL_FAILURE(run.Save(scenePath, scenePath, saved));
    }

    EmbeddedMaterialRun nextRun(resolver);
    ASSERT_NO_FATAL_FAILURE(nextRun.Load(scenePath));
    EXPECT_EQ(nextRun.Roughness("shed"), MaterialValue(0.25f)) << saved;
}

// Save As, then one more save of the new file in the same run. One material is in the scene file, one in a file that
// the scene includes, and neither section has a `guid`.
TEST(SceneIO, Save_UnderAnotherNameKeepsTheMaterialsOfTheFileAndOfAnInclude)
{
    const TestUtils::ScopedTempDir root(TestUtils::MakeUniqueTempDirectory("SceneIOEmbedSaveAs"));
    const auto scenePath = root.Path() / "Yard.scene";
    const auto copyPath = root.Path() / "Yard Copy.scene";
    ASSERT_TRUE(WriteFile(root.Path() / "Paints.scene", "[scene name=\"Paints\" version=1]\n\n"
                                                        "[embed id=\"blue_paint\" type=\"Material\"]\n"
                                                        "roughness = 0.75\n"));
    ASSERT_TRUE(WriteFile(scenePath, "[scene name=\"Yard\" version=1]\n\n[include path=\"Paints.scene\"]\n\n"
                                     "[embed id=\"red_paint\" type=\"Material\"]\nroughness = 0.25\n\n"
                                     "[entity id=\"shed\"]\nMeshRenderer.material = #red_paint\n\n"
                                     "[entity id=\"gate\"]\nMeshRenderer.material = #blue_paint\n"));
    FakeAssetResolver resolver;
    resolver.SetRoot(root.Path());

    std::string saved;
    {
        EmbeddedMaterialRun run(resolver);
        ASSERT_NO_FATAL_FAILURE(run.Load(scenePath));
        ASSERT_NO_FATAL_FAILURE(run.Save(scenePath, copyPath, saved));
        ASSERT_NO_FATAL_FAILURE(run.Save(copyPath, copyPath, saved));
    }

    EmbeddedMaterialRun nextRun(resolver);
    ASSERT_NO_FATAL_FAILURE(nextRun.Load(copyPath));
    EXPECT_EQ(nextRun.Roughness("shed"), MaterialValue(0.25f)) << saved;
    EXPECT_EQ(nextRun.Roughness("gate"), MaterialValue(0.75f)) << saved;
}

// A quoted value of a header line ends at the next quotation mark. On macOS and Linux, the name of a file can have one.
TEST(SceneIO, Save_AQuotationMarkInTheNameOfTheFileLeavesASceneThatLoads)
{
    ECS::World world;
    ASSERT_TRUE(world.Create(Components::MakeName("Shed")).IsValid());
    const std::pair<const char*, const char*> firstLineByFile[] = {
        {"The \"old\" yard.scene", "[scene version=1]"},
        {"The old yard.scene", "[scene name=\"The old yard\" version=1]"}};
    for (const auto& [name, firstLine] : firstLineByFile)
    {
        SCOPED_TRACE(name);
        Scene::SceneWriteOptions options;
        options.preservePrefabInstances = false;
        std::string text;
        const Scene::SceneIOResult made = Scene::MakeSceneFileText(world, name, Scene::KeptSceneLines{}, options,
                                                                   Scene::SceneTextUse::File, text);
        ASSERT_TRUE(made) << made.Error->message;
        EXPECT_EQ(text.substr(0, text.find('\n')), firstLine);
        Scene::SceneDoc document;
        std::string error;
        ASSERT_TRUE(Scene::ParseDocument(name, text, document, &error)) << error << " in\n" << text;
        EXPECT_EQ(document.name, PathToNativeUtf8(std::filesystem::path(name).stem()));
        EXPECT_EQ(document.entities.size(), 1u) << text;
    }
}

// The save is refused only where the path to the include has the character: in another folder.
TEST(SceneIO, SaveAsRefusal_NamesAnIncludePathThatNoLineCanHoldAndAMissingInclude)
{
    ECS::World world;
    const std::filesystem::path project = std::filesystem::temp_directory_path() / "SceneIOQuotationMark";
    Scene::KeptSceneLines kept{{}, "[scene name=\"House\" version=1]\n[include path=\"Paints.scene\"]\n"};
    for (const char* folder : {"The \"old\" town", "The\told town"})
    {
        kept.File = project / folder / "House.scene";
        const std::string refusal = Scene::DescribeSaveAsRefusal(world, kept, project / "House.scene", nullptr);
        EXPECT_NE(refusal.find(std::string(folder) + "/Paints.scene"), std::string::npos) << refusal;
        EXPECT_EQ(Scene::DescribeSaveAsRefusal(world, kept, kept.File.parent_path() / "Mill.scene", nullptr), "");
    }
    kept.File = project / "Town" / "House.scene";
    EXPECT_EQ(Scene::DescribeSaveAsRefusal(world, kept, project / "House.scene", nullptr), "");

    // The include is not on the disk. The new scene would still include itself.
    const std::string use = Scene::DescribeSaveAsRefusal(world, kept, project / "Town" / "Paints.scene", nullptr);
    EXPECT_NE(use.find("uses this file as an include"), std::string::npos) << use;
}

#ifndef _WIN32 // no file name on Windows has a quotation mark
// The new scene names the prefab, the subscene and the material by their GUIDs alone, and the next run finds them.
TEST(SceneIO, Save_AssetsWithAQuotationMarkInTheirPathsAreThereInTheNextRun)
{
    const TestUtils::ScopedTempDir root(TestUtils::MakeUniqueTempDirectory("SceneIOQuotedAssets"));
    FakeAssetResolver resolver;
    resolver.SetRoot(root.Path());
    const GUID crate = GUID::Generate();
    const GUID yard = GUID::Generate();
    const GUID brick = GUID::Generate();
    resolver.Bind(crate, "The \"old\" crate.prefab", AssetType::Prefab);
    resolver.Bind(yard, "The \"old\" yard.scene", AssetType::Scene);
    resolver.Bind(brick, "The \"old\" brick.material", AssetType::Material);
    ASSERT_TRUE(WriteFile(root.Path() / "The \"old\" crate.prefab", "[prefab version=1]\n\n[entity id=\"root\"]\n"));
    ASSERT_TRUE(WriteFile(root.Path() / "The \"old\" yard.scene",
                          "[scene name=\"Yard\" version=1]\n\n[entity id=\"well\"]\n"));

    ECS::World world;
    ASSERT_TRUE(world.Create(Components::MakeSceneEntityTag("crate"), Components::PrefabInstance{crate}).IsValid());
    Components::SceneSubsceneInstance subscene;
    std::string_view("The \"old\" yard.scene").copy(subscene.sourcePath, sizeof(subscene.sourcePath) - 1);
    yard.ToString().copy(subscene.sourceGuid, sizeof(subscene.sourceGuid) - 1);
    ASSERT_TRUE(world.Create(Components::MakeSceneEntityTag("yard"), subscene).IsValid());
    for (const char* id : {"wall", "floor"})
    {
        Components::MeshRenderer renderer;
        renderer.materialAssetGuid.Set(brick);
        ASSERT_TRUE(world.Create(Components::MakeSceneEntityTag(id), renderer).IsValid());
    }

    const auto scenePath = root.Path() / "House.scene";
    const auto save = [&](ECS::World& saved)
    {
        Scene::SceneWriteOptions options;
        options.assetResolver = &resolver;
        std::vector<std::string> warnings;
        {
            ScopedEngineLogCapture capture(&warnings, Logger::LogLevel::Warning);
            const Scene::SceneIOResult result = Scene::WriteSceneFile(saved, scenePath, options);
            ASSERT_TRUE(result) << result.Error->message;
        }
        std::erase_if(warnings, [](const std::string& line) { return line.find("GUID alone") == std::string::npos; });
        ASSERT_EQ(warnings.size(), 1u) << "one line for the save, not one for each object";
        EXPECT_NE(warnings[0].find("'The \"old\" brick.material' and 2 others. Rename"), std::string::npos)
            << warnings[0];
    };
    ASSERT_NO_FATAL_FAILURE(save(world));

    // The second round saves the scene that was loaded, over its own file.
    for (const char* run : {"the next run", "the run after a second save"})
    {
        SCOPED_TRACE(run);
        Scene::SceneReadOptions readOptions;
        readOptions.AssetResolver = &resolver;
        ECS::World loaded;
        const Scene::SceneInstantiateResult result = Scene::ReadSceneInto(loaded, scenePath, readOptions);
        ASSERT_TRUE(result) << result.Error->message;
        EXPECT_TRUE(result.Degradation.skips.empty()) << result.Degradation.skips[0].message;
        const auto* instance = loaded.GetComponent<Components::PrefabInstance>(FindByTag(loaded, "crate"));
        ASSERT_NE(instance, nullptr);
        EXPECT_EQ(instance->Source, crate);
        EXPECT_TRUE(FindByTag(loaded, "yard.well").IsValid());
        const auto* renderer = loaded.GetComponent<Components::MeshRenderer>(FindByTag(loaded, "wall"));
        ASSERT_NE(renderer, nullptr);
        EXPECT_EQ(renderer->materialAssetGuid.ToGuid(), brick);
        ASSERT_NO_FATAL_FAILURE(save(loaded));
    }

    // The user renames two of the files, as the Console says. Their lines have a path again.
    std::filesystem::rename(root.Path() / "The \"old\" crate.prefab", root.Path() / "Crate.prefab");
    std::filesystem::rename(root.Path() / "The \"old\" yard.scene", root.Path() / "Yard.scene");
    resolver.Unbind(crate);
    resolver.Unbind(yard);
    resolver.Bind(crate, "Crate.prefab", AssetType::Prefab);
    resolver.Bind(yard, "Yard.scene", AssetType::Scene);
    Scene::SceneWriteOptions options;
    options.assetResolver = &resolver;
    ASSERT_TRUE(Scene::WriteSceneFile(world, scenePath, options));
    std::string text;
    ASSERT_TRUE(ReadFile(scenePath, text));
    EXPECT_NE(text.find("path=\"Crate.prefab\" guid=\"" + crate.ToString() + "\"]"), std::string::npos) << text;
    EXPECT_NE(text.find("path=\"Yard.scene\" guid=\"" + yard.ToString() + "\"]"), std::string::npos) << text;
}
#endif

// Without a GUID there is no other name for the asset. An autosave that writes no file would lose the other objects
// too, so it leaves only the sky out. A subscene stops each save, because no load would take the file.
TEST(SceneIO, Save_AnAssetWithoutAGuidWhosePathNoLineCanHoldIsRefused)
{
    ECS::World sky;
    Components::Skybox skybox;
    std::string_view("The \"old\" sky.hdr").copy(skybox.HDRIPath, sizeof(skybox.HDRIPath) - 1);
    ASSERT_TRUE(sky.Create(Components::MakeSceneEntityTag("sky"), skybox).IsValid());
    ECS::World town;
    Components::SceneSubsceneInstance subscene;
    std::string_view("The \"old\" yard.scene").copy(subscene.sourcePath, sizeof(subscene.sourcePath) - 1);
    ASSERT_TRUE(town.Create(Components::MakeSceneEntityTag("yard"), subscene).IsValid());

    Scene::SceneWriteOptions autosave;
    autosave.backupOf = "Yard.scene";
    std::string text;
    const auto save = [&text](ECS::World& world, const Scene::SceneWriteOptions& options)
    {
        return Scene::MakeSceneFileText(world, "Yard.scene", Scene::KeptSceneLines{}, options, Scene::SceneTextUse::File,
                                        text);
    };
    const Scene::SceneIOResult refused = save(sky, {});
    ASSERT_FALSE(refused);
    EXPECT_NE(refused.Error->message.find("'The \"old\" sky.hdr'"), std::string::npos) << refused.Error->message;
    EXPECT_TRUE(save(sky, autosave));
    EXPECT_FALSE(save(town, {}));
    EXPECT_FALSE(save(town, autosave));
}

// A load takes the identity of a material without a `guid` from the asset at the path of the scene. The kept lines hold
// it, so a save finds the material also when another asset is at that path now.
TEST(SceneIO, Save_TheKeptLinesNameTheMaterialAfterAnotherAssetTookThePath)
{
    const TestUtils::ScopedTempDir root(TestUtils::MakeUniqueTempDirectory("SceneIOKeptIdentity"));
    const auto scenePath = root.Path() / "Yard.scene";
    ASSERT_TRUE(WriteFile(scenePath, "[scene name=\"Yard\" version=1]\n\n"
                                     "[embed id=\"red_paint\" type=\"Material\"]\nroughness = 0.25\n\n"
                                     "[entity id=\"shed\"]\nMeshRenderer.material = #red_paint\n"));
    FakeAssetResolver resolver;
    resolver.SetRoot(root.Path());
    EmbeddedMaterialRun run(resolver);
    ASSERT_NO_FATAL_FAILURE(run.Load(scenePath));
    const std::optional<Scene::KeptSceneLines> kept = Scene::ReadKeptSceneLines(scenePath, &resolver);
    ASSERT_TRUE(kept);
    resolver.Bind(GUID::Generate(), "Yard.scene", AssetType::Scene);

    std::string saved;
    ASSERT_NO_FATAL_FAILURE(run.Save(*kept, scenePath, saved));
    EXPECT_NE(saved.find("MeshRenderer.material = #red_paint\n"), std::string::npos) << saved;
    EmbeddedMaterialRun nextRun(resolver);
    ASSERT_NO_FATAL_FAILURE(nextRun.Load(scenePath)) << saved;
    EXPECT_EQ(nextRun.Roughness("shed"), MaterialValue(0.25f)) << saved;
}

// A newer editor or another tool wrote sections of its own into the scene. A save, a save under another name and an
// autosave backup have them word for word, once, in their order.
TEST(SceneIO, Save_KeepsTheSectionsOfATypeThatTheLoaderDoesNotKnow)
{
    const TestUtils::ScopedTempDir root(TestUtils::MakeUniqueTempDirectory("SceneIOUnknownSections"));
    const auto scenePath = root.Path() / "Yard.scene";
    const std::string unknownSections = "; painted by hand\n"
                                        "[tile_map id=\"ground\" width=2]\n"
                                        "; the path to the shed\n"
                                        "row0 = \"gd\"\n"
                                        "tint = #ff8800\n\n"
                                        "; under the grass\n"
                                        "[tile_map_layer index=0]\n"
                                        "visible = true\n\n"
                                        "; over the grass\n"
                                        "[tile_map_layer index=1]\n"
                                        "visible = false\n";
    ASSERT_TRUE(WriteFile(scenePath, "[scene name=\"Yard\" version=1]\n\n" + unknownSections +
                                         "\n; keep the shed locked\n[entity id=\"shed\"]\nName.value = \"Shed\"\n"));
    ECS::World world;
    ASSERT_TRUE(Scene::ReadSceneInto(world, scenePath, Scene::SceneReadOptions{}));
    const std::optional<Scene::KeptSceneLines> kept = Scene::ReadKeptSceneLines(scenePath, nullptr);
    ASSERT_TRUE(kept);

    const auto expectSections = [&](const std::filesystem::path& file, const Scene::SceneWriteOptions& options)
    {
        SCOPED_TRACE(file.filename().string());
        std::string saved;
        ASSERT_TRUE(Scene::WriteSceneFile(world, file, options));
        ASSERT_TRUE(ReadFile(file, saved));
        EXPECT_NE(saved.find(unknownSections), std::string::npos) << saved;
        EXPECT_EQ(saved.find("[tile_map "), saved.rfind("[tile_map ")) << saved;
        EXPECT_NE(saved.find("; keep the shed locked\n[entity id=\"shed\"]"), std::string::npos) << saved;
        std::string savedAgain;
        ASSERT_TRUE(Scene::WriteSceneFile(world, file, options));
        ASSERT_TRUE(ReadFile(file, savedAgain));
        EXPECT_EQ(savedAgain, saved);
        ECS::World reopened;
        EXPECT_TRUE(Scene::ReadSceneInto(reopened, file, Scene::SceneReadOptions{})) << saved;
    };
    const Scene::SceneHierarchyUi hierarchy{};
    const Scene::SceneEditorCamera camera{};
    Scene::SceneWriteOptions options{};
    options.hierarchyUi = &hierarchy;
    options.editorCamera = &camera;
    expectSections(scenePath, options);
    options.keptLines = &*kept;
    expectSections(root.Path() / "Copy.scene", options);
    options.backupOf = "Yard.scene";
    expectSections(root.Path() / "Backup.scene", options);
}

// The last section of an unknown type is directly before the sections of the editor, so a comment at its end is before
// [hierarchy_ui]. A save of a game writes no section of the editor.
TEST(SceneIO, Save_KeepsTheCommentsBeforeTheSectionsOfTheEditor)
{
    const TestUtils::ScopedTempDir root(TestUtils::MakeUniqueTempDirectory("SceneIOEditorComments"));
    const auto scenePath = root.Path() / "Yard.scene";
    ASSERT_TRUE(WriteFile(scenePath, "[scene name=\"Yard\" version=1]\n\n"
                                     "[tile_map id=\"ground\"]\n"
                                     "row0 = \"gd\"\n"
                                     "; redo the north corner\n\n"
                                     "[hierarchy_ui]\nexpanded = \"\"\n\n"
                                     "; the view from the gate\n"
                                     "[editor_camera]\ndistance = 3\n\n"
                                     "; the end\n"));
    ECS::World world;
    const Scene::SceneHierarchyUi hierarchy{};
    const Scene::SceneEditorCamera camera{};
    Scene::SceneWriteOptions options{};
    options.hierarchyUi = &hierarchy;
    options.editorCamera = &camera;
    std::string saved;
    for (int save = 1; save <= 2; ++save)
    {
        ASSERT_TRUE(Scene::WriteSceneFile(world, scenePath, options));
        ASSERT_TRUE(ReadFile(scenePath, saved));
        EXPECT_NE(saved.find("\n; redo the north corner\n[hierarchy_ui]\n"), std::string::npos) << saved;
        EXPECT_NE(saved.find("\n; the view from the gate\n[editor_camera]\n"), std::string::npos) << saved;
        EXPECT_TRUE(saved.ends_with("\n\n; the end\n")) << saved;
    }
    for (int save = 1; save <= 2; ++save)
    {
        ASSERT_TRUE(Scene::WriteSceneFile(world, scenePath, Scene::SceneWriteOptions{}));
        ASSERT_TRUE(ReadFile(scenePath, saved));
        EXPECT_TRUE(saved.ends_with("\n\n; redo the north corner\n; the view from the gate\n; the end\n")) << saved;
    }
}

// The kept lines are a small part of a large scene: no line of an object is in them. The file has a section of each
// type that a load reads, and none of them counts as one of an unknown type.
TEST(SceneIO, KeptSceneLines_AreTheCommentsAndTheSectionsThatNoObjectHolds)
{
    const TestUtils::ScopedTempDir root(TestUtils::MakeUniqueTempDirectory("SceneIOKeptLines"));
    const auto scenePath = root.Path() / "Yard.scene";
    ASSERT_TRUE(WriteFile(scenePath, "; the yard behind the house\n"
                                     "[scene name=\"Yard\" version=1]\n\n"
                                     "[include path=\"Paints.scene\"]\n"
                                     "[resource id=\"crate\" path=\"Crate.prefab\"]\n\n"
                                     "; the paint of the shed\n"
                                     "[embed id=\"red_paint\" type=\"Material\"]\n"
                                     "; no shine\n"
                                     "roughness = 0.25\n\n"
                                     "; keep the shed locked\n"
                                     "[entity id=\"shed\"]\n"
                                     "; in the body of an object\n"
                                     "Name.value = \"Shed\"\n\n"
                                     "[entity id=\"gate\"]\n"
                                     "Name.value = \"Gate\"\n\n"
                                     "[prefab id=\"box\" source=\"crate\"]\n"
                                     "Name.value = \"Box\"\n\n"
                                     "[subscene id=\"cellar\" source=\"crate\"]\n"
                                     "offset = (0, -3, 0)\n\n"
                                     "[hierarchy_ui]\n"
                                     "expanded = \"shed\"\n\n"
                                     "[editor_camera]\n"
                                     "distance = 3\n\n"
                                     "; the end\n"));
    const std::optional<Scene::KeptSceneLines> kept = Scene::ReadKeptSceneLines(scenePath, nullptr);
    ASSERT_TRUE(kept);
    EXPECT_EQ(kept->File, scenePath);
    EXPECT_EQ(kept->Text, "; the yard behind the house\n"
                          "[scene name=\"Yard\" version=1]\n"
                          "\n[include path=\"Paints.scene\"]\n"
                          "[resource id=\"crate\" path=\"Crate.prefab\"]\n"
                          "\n; the paint of the shed\n"
                          "[embed id=\"red_paint\" type=\"Material\"]\n"
                          "; no shine\n"
                          "roughness = 0.25\n"
                          "\n; keep the shed locked\n"
                          "[entity id=\"shed\"]\n"
                          "\n; the end\n");

    // A write that broke off leaves an empty file, and a file with another content is no scene. No load reads the last
    // text: a save that kept its broken header behind the material would write a file that does not open.
    for (const char* text : {"", "\n; a comment only\n", "roughness = 0.25\n[scene name=\"Yard\" version=1]\n",
                             "[entity id=\"shed\"]\n",
                             "[scene name=\"Yard\" version=1]\n[embed id=\"red_paint\" type=\"Material\"]\n"
                             "roughness = 0.25\n[entity id=\"shed\"\nName.value = \"Shed\"\n"})
    {
        ASSERT_TRUE(WriteFile(scenePath, text));
        EXPECT_FALSE(Scene::ReadKeptSceneLines(scenePath, nullptr)) << text;
    }
    EXPECT_FALSE(Scene::ReadKeptSceneLines(root.Path() / "Gone.scene", nullptr));
}

// One folder can have two texts: in other letters where the disk ignores the letter case, or through a link. A volume
// that keeps the letter case has only the link, and Windows can refuse to make one.
TEST(SceneIO, Save_OfASceneThatWasOpenedByAnotherTextOfItsFolderKeepsTheIncludePath)
{
    const TestUtils::ScopedTempDir root(TestUtils::MakeUniqueTempDirectory("SceneIOIncludeSpelling"));
    const std::filesystem::path scene = std::filesystem::path("Scenes") / "Yard.scene";
    std::filesystem::create_directories(root.Path() / "Scenes" / "Shared");
    std::filesystem::create_directories(root.Path() / "Levels" / "Night");
    ASSERT_TRUE(WriteFile(root.Path() / "Scenes" / "Shared" / "Paints.scene",
                          "[scene name=\"Paints\" version=1]\n\n[embed id=\"blue_paint\" type=\"Material\"]\n"
                          "roughness = 0.75\n"));
    ASSERT_TRUE(WriteFile(root.Path() / scene, "[scene name=\"Yard\" version=1]\n\n"
                                               "[include path=\"Shared/Paints.scene\"]\n\n"
                                               "[entity id=\"gate\"]\nMeshRenderer.material = #blue_paint\n"));
    std::error_code noLink;
    std::filesystem::create_directory_symlink(root.Path(), root.Path() / "Again", noLink);
    FakeAssetResolver resolver;
    resolver.SetRoot(root.Path());

    int texts = 0;
    for (const std::filesystem::path& opened :
         {FoldPathCase(root.Path() / scene, PathLetterCase::Ignored), root.Path() / "Again" / scene})
    {
        SCOPED_TRACE(PathToUtf8(opened));
        if (!std::filesystem::exists(opened))
            continue;
        ++texts;
        EmbeddedMaterialRun run(resolver);
        ASSERT_NO_FATAL_FAILURE(run.Load(opened));
        std::string saved;
        ASSERT_NO_FATAL_FAILURE(run.Save(opened, root.Path() / "Scenes" / "Copy.scene", saved));
        EXPECT_NE(saved.find("[include path=\"Shared/Paints.scene\"]\n"), std::string::npos) << saved;
        ASSERT_NO_FATAL_FAILURE(run.Save(opened, root.Path() / "Levels" / "Night" / "Yard.scene", saved));
        EXPECT_NE(saved.find("[include path=\"../../Scenes/Shared/Paints.scene\"]\n"), std::string::npos) << saved;
    }
    EXPECT_GT(texts, 0);
}

// The path of an [include] is relative to the file that holds the line, so a copy in another folder has another path to
// the same file.
TEST(SceneIO, Save_InAnotherFolderNamesTheSameIncludedFile)
{
    const TestUtils::ScopedTempDir root(TestUtils::MakeUniqueTempDirectory("SceneIOIncludeSaveAs"));
    const auto scenePath = root.Path() / "Scenes" / "Yard.scene";
    const auto copyPath = root.Path() / "Levels" / "Night" / "Yard.scene";
    std::filesystem::create_directories(root.Path() / "Scenes" / "Shared");
    std::filesystem::create_directories(copyPath.parent_path());
    ASSERT_TRUE(WriteFile(root.Path() / "Scenes" / "Shared" / "Paints.scene",
                          "[scene name=\"Paints\" version=1]\n\n[embed id=\"blue_paint\" type=\"Material\"]\n"
                          "roughness = 0.75\n"));
    ASSERT_TRUE(WriteFile(scenePath, "[scene name=\"Yard\" version=1]\n\n[include path=\"Shared/Paints.scene\"]\n\n"
                                     "[entity id=\"gate\"]\nMeshRenderer.material = #blue_paint\n"));
    FakeAssetResolver resolver;
    resolver.SetRoot(root.Path());

    std::string saved;
    {
        EmbeddedMaterialRun run(resolver);
        ASSERT_NO_FATAL_FAILURE(run.Load(scenePath));
        ASSERT_NO_FATAL_FAILURE(run.Save(scenePath, copyPath, saved));
        EXPECT_NE(saved.find("[include path=\"../../Scenes/Shared/Paints.scene\"]\n"), std::string::npos) << saved;
        ASSERT_NO_FATAL_FAILURE(run.Save(copyPath, copyPath, saved));
    }

    EmbeddedMaterialRun nextRun(resolver);
    ASSERT_NO_FATAL_FAILURE(nextRun.Load(copyPath)) << saved;
    EXPECT_EQ(nextRun.Roughness("gate"), MaterialValue(0.75f)) << saved;
}

// An instance of a prefab in the scene wears a material of the scene file: the override keeps its `#` line.
TEST(SceneIO, Save_AnOverrideKeepsTheMaterialOfTheSceneFile)
{
    const TestUtils::ScopedTempDir root(TestUtils::MakeUniqueTempDirectory("SceneIOEmbedOverride"));
    const auto scenePath = root.Path() / "Yard.scene";
    ASSERT_TRUE(WriteFile(root.Path() / "Crate.prefab", "[prefab version=1]\n\n[entity id=\"root\"]\n"
                                                        "Name.value = \"Crate\"\nMeshRenderer.receiveShadows = true\n"));
    ASSERT_TRUE(WriteFile(scenePath, "[scene name=\"Yard\" version=1]\n\n"
                                     "[resource id=\"crate\" path=\"Crate.prefab\"]\n\n"
                                     "[embed id=\"red_paint\" type=\"Material\"]\nroughness = 0.25\n\n"
                                     "[prefab id=\"crate1\" source=\"crate\"]\n"
                                     "MeshRenderer.material = #red_paint\n"));
    FakeAssetResolver resolver;
    resolver.SetRoot(root.Path());

    std::string saved;
    {
        EmbeddedMaterialRun run(resolver);
        ASSERT_NO_FATAL_FAILURE(run.Load(scenePath));
        ASSERT_EQ(run.Roughness("crate1"), MaterialValue(0.25f));
        ASSERT_NO_FATAL_FAILURE(run.Save(scenePath, scenePath, saved));
    }

    EmbeddedMaterialRun nextRun(resolver);
    ASSERT_NO_FATAL_FAILURE(nextRun.Load(scenePath));
    EXPECT_EQ(nextRun.Roughness("crate1"), MaterialValue(0.25f)) << saved;
}

// A load refuses a file in which a resource and an embed have one id. The line that a save adds for a prefab takes
// another id.
TEST(SceneIO, Save_ANewResourceDoesNotTakeTheIdOfAMaterialOfTheFile)
{
    const TestUtils::ScopedTempDir root(TestUtils::MakeUniqueTempDirectory("SceneIOEmbedResourceId"));
    const auto scenePath = root.Path() / "Yard.scene";
    const auto paintsPath = root.Path() / "Paints.scene";
    ASSERT_TRUE(WriteFile(root.Path() / "Crate.prefab", "[prefab version=1]\n\n[entity id=\"root\"]\n"
                                                        "Name.value = \"Crate\"\n"));
    ASSERT_TRUE(WriteFile(scenePath, "[scene name=\"Yard\" version=1]\n\n"
                                     "[resource id=\"crate\" path=\"Crate.prefab\"]\n\n"
                                     "[prefab id=\"crate1\" source=\"crate\"]\n"));
    ASSERT_TRUE(WriteFile(paintsPath, "[scene name=\"Paints\" version=1]\n\n"
                                      "[embed id=\"res_1\" type=\"Material\"]\nroughness = 0.25\n"));
    FakeAssetResolver resolver;
    resolver.SetRoot(root.Path());

    EmbeddedMaterialRun run(resolver);
    ASSERT_NO_FATAL_FAILURE(run.Load(scenePath));
    std::string saved;
    ASSERT_NO_FATAL_FAILURE(run.Save(paintsPath, root.Path() / "Out.scene", saved));
    EXPECT_NE(saved.find("[embed id=\"res_1\""), std::string::npos) << saved;
    EXPECT_NE(saved.find("[resource id=\"res_2\" path=\"Crate.prefab\""), std::string::npos) << saved;
}

// The included file has the first id that a save gives to a resource. The scene opens again after its save.
TEST(SceneIO, Save_ANewResourceDoesNotTakeTheIdOfAResourceOfAnInclude)
{
    const TestUtils::ScopedTempDir root(TestUtils::MakeUniqueTempDirectory("SceneIOIncludeResourceId"));
    const auto scenePath = root.Path() / "Yard.scene";
    ASSERT_TRUE(WriteFile(root.Path() / "Crate.prefab", "[prefab version=1]\n\n[entity id=\"root\"]\n"
                                                        "Name.value = \"Crate\"\n"));
    ASSERT_TRUE(WriteFile(root.Path() / "Parts.scene", "[scene name=\"Parts\" version=1]\n\n"
                                                       "[resource id=\"res_1\" path=\"Crate.prefab\"]\n"));
    ASSERT_TRUE(WriteFile(scenePath, "[scene name=\"Yard\" version=1]\n\n[include path=\"Parts.scene\"]\n\n"
                                     "[prefab id=\"crate1\" source=\"res_1\"]\n"));
    FakeAssetResolver resolver;
    resolver.SetRoot(root.Path());

    std::string saved;
    EmbeddedMaterialRun run(resolver);
    ASSERT_NO_FATAL_FAILURE(run.Load(scenePath));
    ASSERT_NO_FATAL_FAILURE(run.Save(scenePath, scenePath, saved));
    EXPECT_NE(saved.find("[resource id=\"res_2\" path=\"Crate.prefab\""), std::string::npos) << saved;

    EmbeddedMaterialRun nextRun(resolver);
    ASSERT_NO_FATAL_FAILURE(nextRun.Load(scenePath)) << saved;
}

TEST(SceneIO, EngineEmbedMaterializer_RefusedEmbedNamesTheSceneAndTheEmbed)
{
    const auto scenePath = MakeTempPath("embed_material_engine_refused.scene");
    ASSERT_TRUE(WriteFile(scenePath, MakeMaterialEmbedScene("roughness = \"rough\"\n")));

    AssetManager assets;
    const EmbeddedMaterialLoad load = LoadWithEngineEmbedMaterializer(scenePath, assets);
    EXPECT_EQ(load.Material, nullptr);
    ASSERT_EQ(load.Degradation.skips.size(), 1u);
    const std::string& message = load.Degradation.skips[0].message;
    EXPECT_NE(message.find("embed_material_engine_refused.scene"), std::string::npos) << message;
    EXPECT_NE(message.find("'mat'"), std::string::npos) << message;
    EXPECT_NE(message.find("roughness"), std::string::npos) << message;
}

TEST(SceneIO, EngineEmbedMaterializer_OpacityFollowsTheAuthoredBaseColorAlpha)
{
    const auto scenePath = MakeTempPath("embed_material_engine_opacity.scene");
    ASSERT_TRUE(WriteFile(scenePath, MakeMaterialEmbedScene("baseColor = (1, 0, 0, 0.5)\n")));

    AssetManager assets;
    const EmbeddedMaterialLoad load = LoadWithEngineEmbedMaterializer(scenePath, assets);
    ASSERT_NE(load.Material, nullptr) << FirstSkipMessage(load);
    const MaterialDocument& document = load.Material->GetDocument();
    ASSERT_TRUE(document.properties.contains("opacity"));
    EXPECT_EQ(document.properties.at("opacity"), MaterialValue(0.5f));
}

TEST(SceneIO, EngineEmbedMaterializer_RefusesTheQuotedTextureForm)
{
    const auto scenePath = MakeTempPath("embed_material_engine_texture_quoted.scene");
    ASSERT_TRUE(
        WriteFile(scenePath, MakeMaterialEmbedScene("texture.albedoMap = \"0123456f-89ab-cdef-0123-456789abcdef\"\n")));

    AssetManager assets;
    const EmbeddedMaterialLoad load = LoadWithEngineEmbedMaterializer(scenePath, assets);
    EXPECT_EQ(load.Material, nullptr);
    ASSERT_EQ(load.Degradation.skips.size(), 1u);
    EXPECT_NE(FirstSkipMessage(load).find("albedoMap"), std::string::npos) << FirstSkipMessage(load);
    EXPECT_NE(FirstSkipMessage(load).find("[path="), std::string::npos) << FirstSkipMessage(load);
}

// An id names a resource or an embed of any type, so a texture line takes the path form only.
TEST(SceneIO, EngineEmbedMaterializer_RefusesATextureNamedById)
{
    const auto scenePath = MakeTempPath("embed_material_engine_texture_id.scene");
    ASSERT_TRUE(WriteFile(scenePath, "[scene name=\"EmbeddedMaterial\" version=1]\n\n"
                                     "[embed id=\"other\" type=\"Material\"]\nroughness = 0.5\n\n"
                                     "[embed id=\"mat\" type=\"Material\"]\ntexture.albedoMap = #other\n\n"
                                     "[entity id=\"e\"]\nMeshRenderer.material = #mat\n"));

    AssetManager assets;
    const EmbeddedMaterialLoad load = LoadWithEngineEmbedMaterializer(scenePath, assets);
    EXPECT_EQ(load.Material, nullptr);
    ASSERT_EQ(load.Degradation.skips.size(), 1u);
    EXPECT_NE(FirstSkipMessage(load).find("[path="), std::string::npos) << FirstSkipMessage(load);
}

TEST(SceneIO, EngineEmbedMaterializer_RefusesAKeyThatNoPropertyHasAndNamesTheNearest)
{
    const auto scenePath = MakeTempPath("embed_material_engine_unknown_key.scene");
    ASSERT_TRUE(WriteFile(scenePath, MakeMaterialEmbedScene("basecolor = (1, 0, 0, 1)\n")));

    AssetManager assets;
    const EmbeddedMaterialLoad load = LoadWithEngineEmbedMaterializer(scenePath, assets);
    EXPECT_EQ(load.Material, nullptr);
    ASSERT_EQ(load.Degradation.skips.size(), 1u);
    EXPECT_NE(FirstSkipMessage(load).find("Did you mean baseColor?"), std::string::npos) << FirstSkipMessage(load);
}

// Mounts `folder` as the editor source of `assets`, with a standard surface that declares `slots`. The
// folder is unique per test: the shader source cache keeps the first text that it reads for a path.
static void MountStandardSurfaceDeclaring(AssetManager& assets, const char* folder,
                                          const std::vector<std::string>& slots)
{
    const std::filesystem::path root = MakeTempPath(folder);
    std::filesystem::create_directories(root / "Shaders" / "Surfaces");
    std::string surface;
    for (const std::string& slot : slots)
        surface += "// @texture " + slot + " linear\n";
    ASSERT_TRUE(WriteFile(root / "Shaders" / "Surfaces" / "standard_pbr.glsl", surface));
    ASSERT_TRUE(assets.Initialize());
    AssetSourceDesc editor;
    editor.Alias = std::string(kAssetSourceAliasEditor);
    editor.Root = root;
    ASSERT_TRUE(assets.RegisterSource(editor));
}

TEST(SceneIO, EngineEmbedMaterializer_RefusesATextureSlotThatTheSurfaceDoesNotDeclare)
{
    const auto scenePath = MakeTempPath("embed_material_engine_texture_unknown_slot.scene");
    ASSERT_TRUE(WriteFile(scenePath, MakeMaterialEmbedScene("texture.albedoMp = [path=\"Textures/albedo.png\" "
                                                            "guid=\"0123456f-89ab-cdef-0123-456789abcdef\"]\n")));

    AssetManager assets;
    MountStandardSurfaceDeclaring(assets, "embed_slots_unknown", {"albedoMap", "heightMap"});
    const EmbeddedMaterialLoad load = LoadWithEngineEmbedMaterializer(scenePath, assets);
    EXPECT_EQ(load.Material, nullptr);
    ASSERT_EQ(load.Degradation.skips.size(), 1u);
    EXPECT_NE(FirstSkipMessage(load).find("Unknown key: texture.albedoMp. Did you mean texture.albedoMap?"),
              std::string::npos)
        << FirstSkipMessage(load);
}

TEST(SceneIO, EngineEmbedMaterializer_LoadsEachTextureSlotThatTheSurfaceDeclares)
{
    const auto scenePath = MakeTempPath("embed_material_engine_texture_declared_slots.scene");
    const std::string textureGuid = "0123456f-89ab-cdef-0123-456789abcdef";
    const std::string reference = " = [path=\"Textures/albedo.png\" guid=\"" + textureGuid + "\"]\n";
    ASSERT_TRUE(WriteFile(scenePath, MakeMaterialEmbedScene("texture.albedoMap" + reference + "textures.heightMap" +
                                                            reference)));

    AssetManager assets;
    MountStandardSurfaceDeclaring(assets, "embed_slots_declared", {"albedoMap", "heightMap"});
    const EmbeddedMaterialLoad load = LoadWithEngineEmbedMaterializer(scenePath, assets);
    ASSERT_NE(load.Material, nullptr) << FirstSkipMessage(load);
    const MaterialDocument& document = load.Material->GetDocument();
    for (const char* slot : {"albedoMap", "heightMap"})
    {
        ASSERT_TRUE(document.textures.contains(slot)) << slot;
        EXPECT_EQ(document.textures.at(slot), textureGuid) << slot;
    }
}

TEST(SceneIO, EngineEmbedMaterializer_TexturePrefixIsCaseSensitive)
{
    const auto scenePath = MakeTempPath("embed_material_engine_texture_case.scene");
    ASSERT_TRUE(WriteFile(scenePath, MakeMaterialEmbedScene("Texture.albedoMap = [path=\"Textures/albedo.png\" "
                                                            "guid=\"0123456f-89ab-cdef-0123-456789abcdef\"]\n")));

    AssetManager assets;
    MountStandardSurfaceDeclaring(assets, "embed_slots_prefix_case", {"albedoMap"});
    const EmbeddedMaterialLoad load = LoadWithEngineEmbedMaterializer(scenePath, assets);
    EXPECT_EQ(load.Material, nullptr);
    ASSERT_EQ(load.Degradation.skips.size(), 1u);
    EXPECT_NE(FirstSkipMessage(load).find("Did you mean texture.albedoMap?"), std::string::npos)
        << FirstSkipMessage(load);
}

TEST(SceneIO, EngineEmbedMaterializer_RefusesAKeyThatIsNotUtf8)
{
    const auto scenePath = MakeTempPath("embed_material_engine_key_not_utf8.scene");
    const std::string notUtf8(1, static_cast<char>(0xFF));
    ASSERT_TRUE(WriteFile(scenePath, MakeMaterialEmbedScene("texture.albedo" + notUtf8 +
                                                            " = [path=\"Textures/albedo.png\" "
                                                            "guid=\"0123456f-89ab-cdef-0123-456789abcdef\"]\n")));

    AssetManager assets;
    const EmbeddedMaterialLoad load = LoadWithEngineEmbedMaterializer(scenePath, assets);
    EXPECT_EQ(load.Material, nullptr);
    ASSERT_EQ(load.Degradation.skips.size(), 1u);
    EXPECT_NE(FirstSkipMessage(load).find("not valid UTF-8"), std::string::npos) << FirstSkipMessage(load);
}

TEST(SceneIO, EngineEmbedMaterializer_RefusesAnIdThatIsNotUtf8)
{
    const std::filesystem::path sceneFile = MakeTempPath("embed_material_engine_id_not_utf8.scene");
    Scene::SceneReadContext ctx;
    ctx.SceneFile = &sceneFile;
    const std::string notUtf8(1, static_cast<char>(0xFF));

    AssetManager assets;
    Scene::SceneEngineEmbedMaterializer materializer(assets);
    AssetReference reference;
    std::string error;
    EXPECT_FALSE(materializer.Materialize(ctx, GUID::Generate(), "mat" + notUtf8, AssetType::Material, "Material",
                                          {{"roughness", "0.25"}}, reference, &error));
    EXPECT_NE(error.find("not valid UTF-8"), std::string::npos) << error;
}

// The embed type matches in any ASCII case; a letter outside ASCII is kept, so it matches no type.
TEST(SceneIO, EmbedConsumer_TypeMatchesInAnyAsciiCaseOnly)
{
    const auto scenePath = MakeTempPath("embed_type_case.scene");
    const std::string src = "[scene name=\"EmbedTypeCase\" version=1]\n"
                            "\n"
                            "[embed id=\"upper\" type=\"MATERIAL\"]\n"
                            "roughness = 0.25\n"
                            "\n"
                            "[embed id=\"accented\" type=\"Mat\xC3\xA9rial\"]\n"
                            "roughness = 0.25\n"
                            "\n"
                            "[entity id=\"a\"]\n"
                            "MatUser.material = #upper\n"
                            "\n"
                            "[entity id=\"b\"]\n"
                            "MatUser.material = #accented\n";
    ASSERT_TRUE(WriteFile(scenePath, src));

    ECS::World world;
    const Scene::SceneInstantiateResult result = Scene::ReadSceneInto(world, scenePath, Scene::SceneReadOptions{});
    ASSERT_TRUE(result);
    const auto* upper = world.GetComponent<MatUser>(FindByTag(world, "a"));
    ASSERT_NE(upper, nullptr);
    EXPECT_EQ(upper->type, AssetType::Material);
    ASSERT_EQ(result.Degradation.skips.size(), 1u);
    EXPECT_NE(result.Degradation.skips[0].message.find("unsupported asset type"), std::string::npos)
        << result.Degradation.skips[0].message;
}

// An [editor_camera] number is a strict decimal (ParseStrictDecimal): a leading '+' reads, and a value with text
// after the number or with no number keeps the default.
TEST(SceneIO, EditorCameraNumberReadsAStrictDecimal)
{
    const auto scenePath = MakeTempPath("editor_camera_numbers.scene");
    const std::string src = "[scene name=\"EditorCameraNumbers\" version=1]\n"
                            "\n"
                            "[editor_camera]\n"
                            "pos_x = 1.5m\n"
                            "pos_y = +2\n"
                            "pos_z = far\n"
                            "yaw_deg = 90\n";
    ASSERT_TRUE(WriteFile(scenePath, src));

    const Scene::SceneReadResult read = Scene::ReadSceneDocument(scenePath);
    ASSERT_TRUE(read);
    ASSERT_TRUE(read.Document.EditorCamera.has_value());
    EXPECT_EQ(read.Document.EditorCamera->Position.X, 0.0);
    EXPECT_EQ(read.Document.EditorCamera->Position.Y, 2.0);
    EXPECT_EQ(read.Document.EditorCamera->Position.Z, 0.0);
    EXPECT_EQ(read.Document.EditorCamera->YawDeg, 90.0f);
}

// The text a save of an empty world writes with `hierarchyUi`.
static std::string SavedWithHierarchyUi(const Scene::SceneHierarchyUi& hierarchyUi)
{
    ECS::World world;
    const auto scenePath = MakeTempPath("hierarchy_ui_joined.scene");
    Scene::SceneWriteOptions options{};
    options.hierarchyUi = &hierarchyUi;
    EXPECT_TRUE(Scene::WriteSceneFile(world, scenePath, options));
    std::string saved;
    EXPECT_TRUE(ReadFile(scenePath, saved));
    return saved;
}

// A save writes the expanded tags sorted and joined by ',', and the selected tags in their order
// joined by ';'. An empty list writes an empty string.
TEST(SceneIO, HierarchyUiTagListsSaveJoined)
{
    Scene::SceneHierarchyUi hierarchyUi{};
    hierarchyUi.expandedSceneEntityTags = {"b", "a"};
    hierarchyUi.selectionSceneEntityTagsOrdered = {"d", "c"};
    const std::string saved = SavedWithHierarchyUi(hierarchyUi);
    EXPECT_NE(saved.find("[hierarchy_ui]\nexpanded = \"a,b\"\nselection = \"d;c\"\n"), std::string::npos) << saved;

    const std::string empty = SavedWithHierarchyUi(Scene::SceneHierarchyUi{});
    EXPECT_NE(empty.find("[hierarchy_ui]\nexpanded = \"\"\nselection = \"\"\n"), std::string::npos) << empty;
}

TEST(SceneIO, ParseFails_OnGarbageFile)
{
    const auto scenePath = MakeTempPath("garbage.scene");
    ASSERT_TRUE(WriteFile(scenePath, "this is not a scene file\nno brackets here\n"));

    ECS::World world;
    EXPECT_FALSE(Scene::ReadSceneInto(world, scenePath, Scene::SceneReadOptions{}));
}

TEST(SceneIO, ParseFails_WhenHeaderMissingVersion)
{
    const auto scenePath = MakeTempPath("missing_version.scene");
    const std::string src =
        "[scene name=\"NoVersion\"]\n"
        "\n"
        "[entity id=\"a\"]\n";
    ASSERT_TRUE(WriteFile(scenePath, src));

    ECS::World world;
    EXPECT_FALSE(Scene::ReadSceneInto(world, scenePath, Scene::SceneReadOptions{}));
}

TEST(SceneIO, ParseFails_WhenContentBeforeHeader)
{
    const auto scenePath = MakeTempPath("content_before_header.scene");
    const std::string src =
        "Name.value = \"oops\"\n"
        "[scene name=\"S\" version=1]\n";
    ASSERT_TRUE(WriteFile(scenePath, src));

    ECS::World world;
    EXPECT_FALSE(Scene::ReadSceneInto(world, scenePath, Scene::SceneReadOptions{}));
}

TEST(SceneIO, ValidateFails_WhenParentMissing)
{
    const auto scenePath = MakeTempPath("missing_parent.scene");
    const std::string src =
        "[scene name=\"MissingParent\" version=1]\n"
        "\n"
        "[entity id=\"a\" parent=\"missing\"]\n";
    ASSERT_TRUE(WriteFile(scenePath, src));

    ECS::World world;
    EXPECT_FALSE(Scene::ReadSceneInto(world, scenePath, Scene::SceneReadOptions{}));
}

// Not a parse failure: the line parses, the VALUE does not. It costs the one property.
TEST(SceneIO, ApplyDegrades_OnInvalidTransformTuple)
{
    const auto scenePath = MakeTempPath("bad_tuple.scene");
    const std::string src =
        "[scene name=\"BadTuple\" version=1]\n"
        "\n"
        "[entity id=\"a\"]\n"
        "Transform.position = (1, 2)\n";
    ASSERT_TRUE(WriteFile(scenePath, src));

    ECS::World world;
    Scene::SceneReadOptions opts{};
    const Scene::SceneInstantiateResult readResult = Scene::ReadSceneInto(world, scenePath, opts);
    EXPECT_TRUE(readResult);
    const Scene::SceneDegradation& degradation = readResult.Degradation;

    ASSERT_EQ(degradation.skips.size(), 1u);
    EXPECT_EQ(degradation.skips[0].file.lexically_normal(), scenePath.lexically_normal());
    EXPECT_EQ(degradation.skips[0].component, "Transform");
    EXPECT_FALSE(degradation.skips[0].message.empty());

    // The entity still exists — losing a position must not lose the object.
    EXPECT_TRUE(FindByTag(world, "a").IsValid());
}

// Value SYNTAX the parser cannot read used to abort the whole load from the pre-apply validation
// pass, before the tolerant apply ever saw the line. That put a scene one unbalanced bracket away
// from being unopenable, which is the same cliff the tolerant apply exists to remove.
TEST(SceneIO, UnreadableValueSyntaxDegradesInsteadOfAbortingTheLoad)
{
    const auto scenePath = MakeTempPath("bad_value_syntax.scene");
    ASSERT_TRUE(WriteFile(scenePath,
                          "[scene name=\"BadSyntax\" version=1]\n"
                          "\n"
                          "[entity id=\"a\"]\n"
                          "Transform.position = (1, 2, 3\n"
                          "Light.intensity = 5\n"
                          "\n"
                          "[entity id=\"bystander\"]\n"
                          "Transform.position = (9, 9, 9)\n"));

    ECS::World world;
    Scene::SceneReadOptions opts{};

    const Scene::SceneInstantiateResult loadResult = Scene::ReadSceneInto(world, scenePath, opts);
    ASSERT_TRUE(loadResult)
        << "one unreadable value must not cost the caller the whole scene";
    const Scene::SceneDegradation& degradation = loadResult.Degradation;

    const ECS::EntityHandle a = FindByTag(world, "a");
    ASSERT_TRUE(a.IsValid());
    ASSERT_TRUE(FindByTag(world, "bystander").IsValid()) << "entities after the bad one still load";

    // The good field on the same entity applied, so the skip really is confined to the one value.
    const auto* light = world.GetComponent<Components::Light>(a);
    ASSERT_NE(light, nullptr);
    EXPECT_FLOAT_EQ(light->Intensity, 5.0f);

    ASSERT_EQ(degradation.skips.size(), 1u);
    EXPECT_EQ(degradation.skips[0].component, "Transform");
    EXPECT_EQ(degradation.skips[0].entityId, "a");
}

// The other side of the line. A dangling entity reference is a structural claim about the document
// rather than a value a component can decline, so it still stops the load.
TEST(SceneIO, DanglingEntityReferenceStillAbortsTheLoad)
{
    const auto scenePath = MakeTempPath("dangling_ref.scene");
    ASSERT_TRUE(WriteFile(scenePath,
                          "[scene name=\"Dangling\" version=1]\n"
                          "\n"
                          "[entity id=\"a\"]\n"
                          "Transform.position = (1, 2, 3)\n"
                          "SplineFence.SpanGrade = $no_such_entity\n"));

    ECS::World world;
    const auto readResult = Scene::ReadSceneInto(world, scenePath, Scene::SceneReadOptions{});
    ASSERT_FALSE(readResult);
    EXPECT_NE(readResult.Error->message.find("Dangling entity reference"), std::string::npos)
        << readResult.Error->message;
}

TEST(SceneIO, ValidateFails_WhenPrefabSourceMissing)
{
    const auto scenePath = MakeTempPath("bp_missing_resource.scene");
    const std::string src =
        "[scene name=\"BPBad\" version=1]\n"
        "\n"
        "[prefab id=\"inst\" source=\"missing\"]\n";
    ASSERT_TRUE(WriteFile(scenePath, src));

    ECS::World world;
    EXPECT_FALSE(Scene::ReadSceneInto(world, scenePath, Scene::SceneReadOptions{}));
}

TEST(SceneIO, CustomComponentSchema_LoadAndSaveRoundTrip)
{
    const auto scenePath = MakeTempPath("custom_health.scene");
    const std::string src =
        "[scene name=\"Custom\" version=1]\n"
        "\n"
        "[entity id=\"e\"]\n"
        "Health.value = 12.5\n";
    ASSERT_TRUE(WriteFile(scenePath, src));

    ECS::World w;
    ASSERT_TRUE(Scene::ReadSceneInto(w, scenePath, Scene::SceneReadOptions{}));

    auto e = FindByTag(w, "e");
    ASSERT_TRUE(e.IsValid());
    auto* h = w.GetComponent<Health>(e);
    ASSERT_NE(h, nullptr);
    EXPECT_FLOAT_EQ(h->value, 12.5f);

    const auto outPath = MakeTempPath("custom_health_out.scene");
    ASSERT_TRUE(Scene::WriteSceneFile(w, outPath, Scene::SceneWriteOptions{}));

    std::string saved;
    ASSERT_TRUE(ReadFile(outPath, saved));
    EXPECT_NE(saved.find("Health.value"), std::string::npos);
}

TEST(SceneIO, Include_MergesResourcesAndEnablesPrefabUse)
{
    const auto dir = std::filesystem::temp_directory_path() / "GameEngine_SceneIOTests";
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);

    const auto incPath = (dir / "common.scene").lexically_normal();
    const auto bpPath = (dir / "bp_inc.prefab").lexically_normal();
    const auto scenePath = (dir / "main_with_include.scene").lexically_normal();

    const std::string bp =
        "[prefab name=\"BP\" version=1]\n"
        "\n"
        "[entity id=\"root\"]\n"
        "Name.value = \"BP\"\n";
    ASSERT_TRUE(WriteFile(bpPath, bp));

    const std::string inc =
        "[scene name=\"Common\" version=1]\n"
        "\n"
        "[resource id=\"bp\" path=\"bp_inc.prefab\"]\n";
    ASSERT_TRUE(WriteFile(incPath, inc));

    const std::string scene =
        "[scene name=\"Main\" version=1]\n"
        "[include path=\"common.scene\"]\n"
        "\n"
        "[prefab id=\"inst\" source=\"bp\"]\n"
        "Name.value = \"Over\"\n";
    ASSERT_TRUE(WriteFile(scenePath, scene));

    ECS::World world;
    ASSERT_TRUE(Scene::ReadSceneInto(world, scenePath, Scene::SceneReadOptions{}));

    auto inst = FindByTag(world, "inst");
    ASSERT_TRUE(inst.IsValid());
}

TEST(SceneIO, AssetDependencyExtractor_FindsSceneAndPrefabPathRefs)
{
    const auto dir = std::filesystem::temp_directory_path() / "GameEngine_SceneIOTests";
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);

    const auto scenePath = (dir / "deps.scene").lexically_normal();
    const std::string src =
        "[scene name=\"Deps\" version=1]\n"
        "[include path=common.scene]\n"
        "[resource id=\"bp\" path=enemy.prefab]\n"
        "\n"
        "[entity id=\"e\"]\n"
        "Foo.path = @\"meshes/cube.fbx\"\n";
    ASSERT_TRUE(WriteFile(scenePath, src));

    AssetMetadata md{};
    md.Guid = GUID::Derive(GUID::Null(), PathToUtf8(scenePath));
    md.Type = AssetType::Scene;
    md.Path = scenePath;
    md.Name = PathToUtf8(scenePath.stem());
    md.Extension = PathToUtf8(scenePath.extension());

    const auto info = AssetDependencyExtractor::ExtractDependencies(md);
    // We don't require the registry to be initialized here; we just want path refs recorded.
    EXPECT_NE(std::find(info.DependencyPaths.begin(), info.DependencyPaths.end(), "common.scene"), info.DependencyPaths.end());
    EXPECT_NE(std::find(info.DependencyPaths.begin(), info.DependencyPaths.end(), "enemy.prefab"), info.DependencyPaths.end());
    EXPECT_NE(std::find(info.DependencyPaths.begin(), info.DependencyPaths.end(), "meshes/cube.fbx"), info.DependencyPaths.end());
}

TEST(SceneIO, ValidateFails_OnDanglingEntityReference)
{
    const auto scenePath = MakeTempPath("dangling_entity_ref.scene");
    const std::string src =
        "[scene name=\"DanglingEnt\" version=1]\n"
        "[entity id=\"a\"]\n"
        "Foo.target = $missing\n";
    ASSERT_TRUE(WriteFile(scenePath, src));

    ECS::World world;
    const auto readResult = Scene::ReadSceneInto(world, scenePath, Scene::SceneReadOptions{});
    ASSERT_FALSE(readResult);
    const auto& err = *readResult.Error;
    EXPECT_EQ(err.file.lexically_normal(), scenePath.lexically_normal());
    EXPECT_EQ(err.line, 3);
    EXPECT_NE(err.message.find("Dangling entity reference"), std::string::npos);
}

TEST(SceneIO, ValidateFails_OnDanglingResourceReference)
{
    const auto scenePath = MakeTempPath("dangling_resource_ref.scene");
    const std::string src =
        "[scene name=\"DanglingRes\" version=1]\n"
        "[entity id=\"a\"]\n"
        "Foo.material = #missing\n";
    ASSERT_TRUE(WriteFile(scenePath, src));

    ECS::World world;
    const auto readResult = Scene::ReadSceneInto(world, scenePath, Scene::SceneReadOptions{});
    ASSERT_FALSE(readResult);
    const auto& err = *readResult.Error;
    EXPECT_EQ(err.file.lexically_normal(), scenePath.lexically_normal());
    EXPECT_EQ(err.line, 3);
    EXPECT_NE(err.message.find("Dangling resource reference"), std::string::npos);
}

TEST(SceneIO, ValidateFails_WhenIncludeContainsEntities)
{
    const auto dir = std::filesystem::temp_directory_path() / "GameEngine_SceneIOTests";
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);

    const auto incPath = (dir / "include_with_entity.scene").lexically_normal();
    const auto scenePath = (dir / "main_with_bad_include.scene").lexically_normal();

    const std::string inc =
        "[scene name=\"Inc\" version=1]\n"
        "[entity id=\"e\"]\n"
        "Name.value = \"Nope\"\n";
    ASSERT_TRUE(WriteFile(incPath, inc));

    const std::string scene =
        "[scene name=\"Main\" version=1]\n"
        "[include path=\"include_with_entity.scene\"]\n";
    ASSERT_TRUE(WriteFile(scenePath, scene));

    ECS::World world;
    const auto readResult = Scene::ReadSceneInto(world, scenePath, Scene::SceneReadOptions{});
    ASSERT_FALSE(readResult);
    const auto& err = *readResult.Error;
    EXPECT_EQ(err.file.lexically_normal(), incPath.lexically_normal());
    EXPECT_NE(err.line, 0);
}

TEST(SceneIO, ValidateFails_WhenEmbedIdCollidesWithResourceId)
{
    const auto scenePath = MakeTempPath("embed_resource_collision.scene");
    const std::string src =
        "[scene name=\"Collide\" version=1]\n"
        "[resource id=\"x\" path=\"something.prefab\"]\n"
        "[embed id=\"x\" type=\"Material\"]\n"
        "color = (1, 0, 0)\n";
    ASSERT_TRUE(WriteFile(scenePath, src));

    ECS::World world;
    const auto readResult = Scene::ReadSceneInto(world, scenePath, Scene::SceneReadOptions{});
    ASSERT_FALSE(readResult);
    const auto& err = *readResult.Error;
    EXPECT_EQ(err.file.lexically_normal(), scenePath.lexically_normal());
    EXPECT_EQ(err.line, 3);
    EXPECT_NE(err.message.find("Duplicate id"), std::string::npos);
}

TEST(SceneIO, ParseFails_WhenSubsceneEnabledIsNotBool)
{
    const auto scenePath = MakeTempPath("bad_subscene_enabled.scene");
    const std::string src =
        "[scene name=\"BadSub\" version=1]\n"
        "[resource id=\"s\" path=\"chunk.scene\"]\n"
        "[subscene id=\"area\" source=\"s\"]\n"
        "enabled = \"yes\"\n";
    ASSERT_TRUE(WriteFile(scenePath, src));

    ECS::World world;
    const auto readResult = Scene::ReadSceneInto(world, scenePath, Scene::SceneReadOptions{});
    ASSERT_FALSE(readResult);
    const auto& err = *readResult.Error;
    EXPECT_EQ(err.file.lexically_normal(), scenePath.lexically_normal());
    EXPECT_EQ(err.line, 4);
}

TEST(SceneIO, PrefabFileWithNoRootIsRefused)
{
    const std::string message = ReasonOfTheRefusedPrefab("empty", "[prefab name=\"Empty\" version=1]\n");
    EXPECT_TRUE(message.starts_with("1: Prefab file has no root. Add one [entity id=\"root\"]")) << message;
}

TEST(SceneValue, ParseAssetRef_PathAndGuid)
{
    Scene::SceneValue v;
    std::string err;
    ASSERT_TRUE(Scene::ParseValue("[path=\"Models/cube.fbx\" guid=\"12345678-aaaa-bbbb-cccc-1234567890ab\"]", v, &err)) << err;
    ASSERT_EQ(v.Kind, Scene::SceneValueKind::AssetRef);
    EXPECT_EQ(Scene::AssetRefPath(v), "Models/cube.fbx");
    EXPECT_EQ(Scene::AssetRefGuid(v), "12345678-aaaa-bbbb-cccc-1234567890ab");
}

TEST(SceneValue, ParseAssetRef_GuidOnly)
{
    Scene::SceneValue v;
    std::string err;
    ASSERT_TRUE(Scene::ParseValue("[guid=\"abc-123\"]", v, &err)) << err;
    ASSERT_EQ(v.Kind, Scene::SceneValueKind::AssetRef);
    EXPECT_EQ(Scene::AssetRefPath(v), "");
    EXPECT_EQ(Scene::AssetRefGuid(v), "abc-123");
}

TEST(SceneValue, ParseAssetRef_PathOnly)
{
    Scene::SceneValue v;
    std::string err;
    ASSERT_TRUE(Scene::ParseValue("[path=\"foo/bar.fbx\"]", v, &err)) << err;
    ASSERT_EQ(v.Kind, Scene::SceneValueKind::AssetRef);
    EXPECT_EQ(Scene::AssetRefPath(v), "foo/bar.fbx");
    EXPECT_EQ(Scene::AssetRefGuid(v), "");
}

TEST(SceneValue, ParseAssetRef_OrderIndependent)
{
    Scene::SceneValue v;
    std::string err;
    ASSERT_TRUE(Scene::ParseValue("[guid=\"g1\" path=\"p1\"]", v, &err)) << err;
    ASSERT_EQ(v.Kind, Scene::SceneValueKind::AssetRef);
    EXPECT_EQ(Scene::AssetRefPath(v), "p1");
    EXPECT_EQ(Scene::AssetRefGuid(v), "g1");
}

TEST(SceneValue, ParseAssetRef_RejectsBothFieldsEmpty)
{
    // [path="" guid=""] reaches the AssetRef branch (sawAssign=true) but is
    // rejected because at least one field must be non-empty.
    Scene::SceneValue v;
    std::string err;
    EXPECT_FALSE(Scene::ParseValue("[path=\"\" guid=\"\"]", v, &err));
    EXPECT_NE(err.find("at least one"), std::string::npos) << err;
}

TEST(SceneValue, ParseAssetRef_RejectsUnknownKey)
{
    Scene::SceneValue v;
    std::string err;
    EXPECT_FALSE(Scene::ParseValue("[name=\"foo\"]", v, &err));
    EXPECT_NE(err.find("unknown key"), std::string::npos) << err;
}

// Every byte value: an identifier is made of ASCII letters, ASCII digits, '_', '-' and '.'; a byte over 127 is none of them.
TEST(SceneValue, AnIdentifierIsAsciiLettersDigitsUnderscoreHyphenAndDot)
{
    for (int byte = 0; byte <= 0xFF; ++byte)
    {
        const char c = static_cast<char>(byte);
        const bool letterOrDigit =
            (byte >= 'A' && byte <= 'Z') || (byte >= 'a' && byte <= 'z') || (byte >= '0' && byte <= '9');
        EXPECT_EQ(Scene::IsIdentifier(std::string(1, c)), letterOrDigit || c == '_' || c == '-' || c == '.') << byte;
    }
    EXPECT_TRUE(Scene::IsIdentifier("Lamp_01-b.v2"));
    EXPECT_FALSE(Scene::IsIdentifier("caf\xC3\xA9"));
}

// Every byte value at both ends of a value: scene white space is space, tab, CR and LF only. A vertical tab or a form
// feed stays, and a text of only white space gives the empty view at its own end.
TEST(SceneValue, SceneWhitespaceIsSpaceTabCarriageReturnAndLineFeed)
{
    for (int byte = 0; byte <= 0xFF; ++byte)
    {
        const char c = static_cast<char>(byte);
        const std::string text = std::string(1, c) + "x" + std::string(1, c);
        const bool white = c == ' ' || c == '\t' || c == '\r' || c == '\n';
        EXPECT_EQ(Scene::TrimSceneWhitespace(text), white ? std::string_view("x") : std::string_view(text)) << byte;
    }
    const std::string blank = " \t\r\n\n\r\t ";
    const std::string_view trimmed = Scene::TrimSceneWhitespace(blank);
    EXPECT_TRUE(trimmed.empty());
    EXPECT_EQ(trimmed.data(), blank.data() + blank.size());
}

TEST(SceneValue, ParseValue_ArrayStillWorks)
{
    // Ensure the disambiguation didn't break array parsing.
    Scene::SceneValue v;
    std::string err;
    ASSERT_TRUE(Scene::ParseValue("[1, 2, 3]", v, &err)) << err;
    ASSERT_EQ(v.Kind, Scene::SceneValueKind::Array);
    ASSERT_EQ(v.Items.size(), 3u);
}

// A number is the whole token. Text after a number makes it no number: a comma list is no value, and
// "1.5f" or "infinite" is an identifier, not 1.5 or infinity.
TEST(SceneValue, ParseValue_TextAfterANumberIsNotTheNumber)
{
    Scene::SceneValue v;
    EXPECT_FALSE(Scene::ParseValue("0.25,1.4,0.75,1.8,2.3,2.3", v));
    EXPECT_FALSE(Scene::ParseValue("-4.25,-2.5,0,0,1,0;0.5,0,0,0,1,0", v));
    ASSERT_TRUE(Scene::ParseValue("1.5f", v));
    EXPECT_EQ(v.Kind, Scene::SceneValueKind::Identifier);
    ASSERT_TRUE(Scene::ParseValue("infinite", v));
    EXPECT_EQ(v.Kind, Scene::SceneValueKind::Identifier);
}

// A decimal number is read the same on every platform: hex and a number past a double's range are no number.
TEST(SceneValue, ParseValue_HexAndOutOfRangeAreNotNumbers)
{
    Scene::SceneValue v;
    ASSERT_TRUE(Scene::ParseValue("0x1e", v));
    EXPECT_EQ(v.Kind, Scene::SceneValueKind::Identifier);
    ASSERT_TRUE(Scene::ParseValue("1e999", v));
    EXPECT_EQ(v.Kind, Scene::SceneValueKind::Identifier);
}

// A part of a scale tuple is a number only when the whole part is the number, in the float range. Of the
// non-finite spellings, only the writer's words read.
TEST(SceneValue, ParseFloat3_EachPartIsTheWholeNumber)
{
    Scene::Float3 f{};
    ASSERT_TRUE(Scene::ParseFloat3("( 1, -2.5, 1e+05 )", f));
    EXPECT_EQ(f.Y, -2.5f);
    EXPECT_EQ(f.Z, 100000.0f);
    EXPECT_FALSE(Scene::ParseFloat3("(1, 2m, 3)", f));
    EXPECT_FALSE(Scene::ParseFloat3("(0x10, 1, 1)", f));
    EXPECT_FALSE(Scene::ParseFloat3("(1e39, 1, 1)", f));
    EXPECT_FALSE(Scene::ParseFloat3("(infinity, 1, 1)", f));
    EXPECT_FALSE(Scene::ParseFloat3("(INF, 1, 1)", f));
    EXPECT_FALSE(Scene::ParseFloat3("(+inf, 1, 1)", f));
    EXPECT_FALSE(Scene::ParseFloat3("(infinite, 1, 1)", f));
}

// A part of a rotation tuple follows the same rule as a scale part.
TEST(SceneValue, ParseFloat4_EachPartIsTheWholeNumber)
{
    Scene::Float4 f{};
    ASSERT_TRUE(Scene::ParseFloat4("(0, 0, -0.5, 1)", f));
    EXPECT_EQ(f.Z, -0.5f);
    EXPECT_FALSE(Scene::ParseFloat4("(0, 0, 0, 1f)", f));
    EXPECT_FALSE(Scene::ParseFloat4("(0, 0x1, 0, 1)", f));
    EXPECT_FALSE(Scene::ParseFloat4("(nan(1), 0, 0, 1)", f));
    EXPECT_FALSE(Scene::ParseFloat4("(NaN, 0, 0, 1)", f));
    EXPECT_FALSE(Scene::ParseFloat4("(nan(ind), 0, 0, 1)", f));
}

// A float tuple of any length reads back the bits it was written with, and a tuple with another count of parts or a
// part that is not a number is refused.
TEST(SceneValue, AFloatTupleReadsBackTheBitsItWasWrittenWith)
{
    const float written[] = {0.1f, -0.0f, 1e-30f, -3.4e38f, std::numeric_limits<float>::infinity(),
                             0.70710678f, 4000.0f, -1.0f / 3.0f, 0.0f};
    const std::string text = Scene::FormatFloatTuple(written);
    float read[9] = {};
    ASSERT_TRUE(Scene::ParseFloatTuple(text, read)) << text;
    EXPECT_EQ(0, std::memcmp(read, written, sizeof(written))) << text;

    float eight[8] = {};
    float ten[10] = {};
    EXPECT_FALSE(Scene::ParseFloatTuple(text, eight)) << text;
    EXPECT_FALSE(Scene::ParseFloatTuple(text, ten)) << text;
    EXPECT_FALSE(Scene::ParseFloatTuple("(1, 2, 3m, 4, 5, 6, 7, 8, 9)", read));
    EXPECT_FALSE(Scene::ParseFloatTuple("1, 2, 3, 4, 5, 6, 7, 8, 9", read));
}

// A tuple with an infinite part, saved by the writer, loads with the same values. ParseNonFiniteWord
// reads the words std::to_chars gives with libc++ and with MSVC.
TEST(SceneValue, ATupleWithAnInfinitePartLoadsAsSaved)
{
    constexpr float kInf = std::numeric_limits<float>::infinity();
    Scene::Float3 f3{};
    ASSERT_TRUE(Scene::ParseFloat3(Scene::FormatFloat3(kInf, 1.5f, -kInf), f3)) << Scene::FormatFloat3(kInf, 1.5f, -kInf);
    EXPECT_EQ(f3.X, kInf);
    EXPECT_EQ(f3.Y, 1.5f);
    EXPECT_EQ(f3.Z, -kInf);
    Scene::Float4 f4{};
    ASSERT_TRUE(Scene::ParseFloat4(Scene::FormatFloat4(0.0f, -kInf, 0.25f, kInf), f4));
    EXPECT_EQ(f4.Y, -kInf);
    EXPECT_EQ(f4.W, kInf);
    const Mathematics::WorldPosition saved{-std::numeric_limits<double>::infinity(), 2.0, 300132.0001};
    Mathematics::WorldPosition p{};
    ASSERT_TRUE(Scene::ParseWorldPosition(Scene::FormatWorldPosition(saved), p)) << Scene::FormatWorldPosition(saved);
    EXPECT_EQ(p.X, saved.X);
    EXPECT_EQ(p.Z, saved.Z);
    float scalar = 0.0f;
    ASSERT_TRUE(Scene::ParseFloat(Scene::FormatFloat(-kInf), scalar));
    EXPECT_EQ(scalar, -kInf);
}

// A tuple with a NaN part, saved by the writer, loads as a NaN with the saved sign, for each NaN the writer
// spells differently: quiet ("nan"), the negative default ("-nan(ind)" with MSVC) and signaling ("nan(snan)").
TEST(SceneValue, ATupleWithANaNPartLoadsAsANaNWithItsSign)
{
    for (const uint32_t bits : {0x7fc00000u, 0xffc00000u, 0xffc00001u, 0x7f800001u, 0xff800001u})
    {
        float nan = 0.0f;
        std::memcpy(&nan, &bits, sizeof(nan));
        const std::string text = Scene::FormatFloat3(1.0f, nan, 2.0f);
        Scene::Float3 f{};
        ASSERT_TRUE(Scene::ParseFloat3(text, f)) << text;
        EXPECT_TRUE(std::isnan(f.Y)) << text;
        EXPECT_EQ(std::signbit(f.Y), std::signbit(nan)) << text;
        EXPECT_EQ(f.Z, 2.0f) << text;
    }
    Mathematics::WorldPosition p{};
    ASSERT_TRUE(Scene::ParseWorldPosition("(-nan(ind), 0, -nan)", p));
    EXPECT_TRUE(std::isnan(p.X) && std::signbit(p.X));
    EXPECT_TRUE(std::isnan(p.Z) && std::signbit(p.Z));
}

// The writer's shortest text of a float reads back as the same bits, though ParseFloat rounds the text to a double
// and then the double to a float. A fixed stride steps through the finite floats of both signs, normal and
// subnormal, with the range's ends.
TEST(SceneValue, EveryFloatTheWriterSavesLoadsWithTheSameBits)
{
    constexpr uint32_t kFirstInfinity = 0x7f800000u;
    constexpr uint32_t kFirstNormal = 0x00800000u;
    std::vector<uint32_t> magnitudes{1u, kFirstNormal - 1u, kFirstNormal, kFirstInfinity - 1u};
    for (uint32_t bits = 1u; bits < kFirstNormal; bits += 97u)
        magnitudes.push_back(bits);
    for (uint32_t bits = kFirstNormal; bits < kFirstInfinity; bits += 7919u)
        magnitudes.push_back(bits);

    std::size_t mismatches = 0;
    std::string firstMismatch;
    for (const uint32_t magnitude : magnitudes)
    {
        const uint32_t saved[3] = {magnitude, magnitude | 0x80000000u, kFirstInfinity - 1u - magnitude};
        float x = 0.0f, y = 0.0f, z = 0.0f;
        std::memcpy(&x, &saved[0], sizeof(x));
        std::memcpy(&y, &saved[1], sizeof(y));
        std::memcpy(&z, &saved[2], sizeof(z));
        const std::string text = Scene::FormatFloat3(x, y, z);
        Scene::Float3 back{};
        uint32_t loaded[3] = {};
        if (Scene::ParseFloat3(text, back))
        {
            std::memcpy(&loaded[0], &back.X, sizeof(back.X));
            std::memcpy(&loaded[1], &back.Y, sizeof(back.Y));
            std::memcpy(&loaded[2], &back.Z, sizeof(back.Z));
        }
        if (std::memcmp(loaded, saved, sizeof(saved)) != 0 && mismatches++ == 0)
            firstMismatch = text;
    }
    testing::Test::RecordProperty("floats_checked", static_cast<int>(magnitudes.size() * 3));
    EXPECT_EQ(mismatches, 0u) << "first: " << firstMismatch << " of " << magnitudes.size() << " tuples";
}

// A part of a position follows the same rule as a scale part, in a double's range.
TEST(SceneValue, ParseWorldPosition_EachPartIsTheWholeNumber)
{
    Mathematics::WorldPosition p{};
    ASSERT_TRUE(Scene::ParseWorldPosition("(300132.0001, -2, 0)", p));
    EXPECT_EQ(p.X, 300132.0001);
    EXPECT_FALSE(Scene::ParseWorldPosition("(1, 2m, 3)", p));
    EXPECT_FALSE(Scene::ParseWorldPosition("(0x10, 0, 0)", p));
    EXPECT_FALSE(Scene::ParseWorldPosition("(1e999, 0, 0)", p));
}

// The number forms the scene writers make (std::to_chars) read as numbers: spaces around a token, an exponent,
// a sign, -0 and the non-finite words. "1,5" is no value.
TEST(SceneValue, ParseValue_TheWritersNumberFormsReadAsNumbers)
{
    Scene::SceneValue v;
    ASSERT_TRUE(Scene::ParseValue(" \t1.5\r\n", v));
    EXPECT_EQ(v.Kind, Scene::SceneValueKind::Float);
    EXPECT_EQ(v.FloatValue, 1.5);
    EXPECT_FALSE(Scene::ParseValue("", v));
    ASSERT_TRUE(Scene::ParseValue("1e3", v));
    EXPECT_EQ(v.FloatValue, 1000.0);
    ASSERT_TRUE(Scene::ParseValue("1e+05", v));
    EXPECT_EQ(v.FloatValue, 100000.0);
    ASSERT_TRUE(Scene::ParseValue("+1.5", v));
    EXPECT_EQ(v.FloatValue, 1.5);
    ASSERT_TRUE(Scene::ParseValue("-0.0", v));
    EXPECT_EQ(v.Kind, Scene::SceneValueKind::Float);
    EXPECT_EQ(v.FloatValue, 0.0);
    EXPECT_TRUE(std::signbit(v.FloatValue));
    ASSERT_TRUE(Scene::ParseValue("-0", v));
    EXPECT_EQ(v.Kind, Scene::SceneValueKind::Float);
    EXPECT_EQ(v.FloatValue, 0.0);
    EXPECT_TRUE(std::signbit(v.FloatValue));
    ASSERT_TRUE(Scene::ParseValue("inf", v));
    EXPECT_EQ(v.Kind, Scene::SceneValueKind::Float);
    EXPECT_EQ(v.FloatValue, std::numeric_limits<double>::infinity());
    ASSERT_TRUE(Scene::ParseValue("nan", v));
    EXPECT_EQ(v.Kind, Scene::SceneValueKind::Float);
    EXPECT_TRUE(std::isnan(v.FloatValue));
    EXPECT_FALSE(std::signbit(v.FloatValue));
    EXPECT_FALSE(Scene::ParseValue("1,5", v));
}

// ParseValue reads -0 and every non-finite word the writer gives across platforms as Float, keeps
// positive zero as Int, and leaves non-writer spellings as identifiers or refused tokens.
TEST(SceneValue, ParseValue_NonFiniteAndNegativeZeroRoundTripAndKeepIdentifierBoundaries)
{
    constexpr float kInf = std::numeric_limits<float>::infinity();
    Scene::SceneValue parsed{};

    ASSERT_TRUE(Scene::ParseValue(Scene::FormatFloat(kInf), parsed));
    EXPECT_EQ(parsed.Kind, Scene::SceneValueKind::Float);
    EXPECT_EQ(parsed.FloatValue, std::numeric_limits<double>::infinity());

    ASSERT_TRUE(Scene::ParseValue(Scene::FormatFloat(-kInf), parsed));
    EXPECT_EQ(parsed.Kind, Scene::SceneValueKind::Float);
    EXPECT_EQ(parsed.FloatValue, -std::numeric_limits<double>::infinity());

    ASSERT_TRUE(Scene::ParseValue(Scene::FormatFloat(-0.0f), parsed));
    EXPECT_EQ(parsed.Kind, Scene::SceneValueKind::Float);
    EXPECT_EQ(parsed.FloatValue, 0.0);
    EXPECT_TRUE(std::signbit(parsed.FloatValue));

    ASSERT_TRUE(Scene::ParseValue(Scene::FormatFloat(0.0f), parsed));
    EXPECT_EQ(parsed.Kind, Scene::SceneValueKind::Int);
    EXPECT_EQ(parsed.IntValue, 0);

    ASSERT_TRUE(Scene::ParseValue("+0", parsed));
    EXPECT_EQ(parsed.Kind, Scene::SceneValueKind::Int);
    EXPECT_EQ(parsed.IntValue, 0);

    ASSERT_TRUE(Scene::ParseValue("-00", parsed));
    EXPECT_EQ(parsed.Kind, Scene::SceneValueKind::Float);
    EXPECT_EQ(parsed.FloatValue, 0.0);
    EXPECT_TRUE(std::signbit(parsed.FloatValue));

    for (const uint32_t bits : {0x7fc00000u, 0xffc00000u, 0xffc00001u, 0x7f800001u, 0xff800001u})
    {
        float nanValue = 0.0f;
        std::memcpy(&nanValue, &bits, sizeof(nanValue));
        const std::string text = Scene::FormatFloat(nanValue);
        ASSERT_TRUE(Scene::ParseValue(text, parsed)) << text;
        EXPECT_EQ(parsed.Kind, Scene::SceneValueKind::Float) << text;
        EXPECT_TRUE(std::isnan(parsed.FloatValue)) << text;
        EXPECT_EQ(std::signbit(parsed.FloatValue), std::signbit(nanValue)) << text;
    }

    for (const char* text : {" \t-inf\r\n", "-inf"})
    {
        ASSERT_TRUE(Scene::ParseValue(text, parsed)) << text;
        EXPECT_EQ(parsed.Kind, Scene::SceneValueKind::Float) << text;
        EXPECT_EQ(parsed.FloatValue, -std::numeric_limits<double>::infinity()) << text;
    }
    for (const char* text : {"nan", "nan(snan)"})
    {
        ASSERT_TRUE(Scene::ParseValue(text, parsed)) << text;
        EXPECT_EQ(parsed.Kind, Scene::SceneValueKind::Float) << text;
        EXPECT_TRUE(std::isnan(parsed.FloatValue) && !std::signbit(parsed.FloatValue)) << text;
    }
    for (const char* text : {"-nan", "-nan(snan)", "-nan(ind)"})
    {
        ASSERT_TRUE(Scene::ParseValue(text, parsed)) << text;
        EXPECT_EQ(parsed.Kind, Scene::SceneValueKind::Float) << text;
        EXPECT_TRUE(std::isnan(parsed.FloatValue) && std::signbit(parsed.FloatValue)) << text;
    }

    ASSERT_TRUE(Scene::ParseValue("(nan, -inf, inf, -0)", parsed));
    ASSERT_EQ(parsed.Kind, Scene::SceneValueKind::Tuple);
    ASSERT_EQ(parsed.Items.size(), 4u);
    EXPECT_EQ(parsed.Items[0].Kind, Scene::SceneValueKind::Float);
    EXPECT_TRUE(std::isnan(parsed.Items[0].FloatValue));
    EXPECT_EQ(parsed.Items[1].Kind, Scene::SceneValueKind::Float);
    EXPECT_EQ(parsed.Items[1].FloatValue, -std::numeric_limits<double>::infinity());
    EXPECT_EQ(parsed.Items[2].Kind, Scene::SceneValueKind::Float);
    EXPECT_EQ(parsed.Items[2].FloatValue, std::numeric_limits<double>::infinity());
    EXPECT_EQ(parsed.Items[3].Kind, Scene::SceneValueKind::Float);
    EXPECT_EQ(parsed.Items[3].FloatValue, 0.0);
    EXPECT_TRUE(std::signbit(parsed.Items[3].FloatValue));

    ASSERT_TRUE(Scene::ParseValue("[nan, -inf, inf, -0]", parsed));
    ASSERT_EQ(parsed.Kind, Scene::SceneValueKind::Array);
    ASSERT_EQ(parsed.Items.size(), 4u);
    EXPECT_EQ(parsed.Items[0].Kind, Scene::SceneValueKind::Float);
    EXPECT_TRUE(std::isnan(parsed.Items[0].FloatValue));
    EXPECT_EQ(parsed.Items[3].Kind, Scene::SceneValueKind::Float);
    EXPECT_TRUE(std::signbit(parsed.Items[3].FloatValue));

    for (const char* word : {"infinite", "nano", "infantry", "NaN", "INF", "Infinity"})
    {
        ASSERT_TRUE(Scene::ParseValue(word, parsed)) << word;
        EXPECT_EQ(parsed.Kind, Scene::SceneValueKind::Identifier) << word;
        EXPECT_EQ(parsed.StringValue, word);
    }
    for (const char* refused : {"+inf", "nan(1)", "nan(ind)"})
        EXPECT_FALSE(Scene::ParseValue(refused, parsed)) << refused;
}

namespace
{
const Scene::IFieldSerializer* ResolveFieldCodec(ECS::FieldTypeId type, uint32_t size)
{
    ECS::FieldInfo field{};
    field.Type = type;
    field.Size = size;
    return Scene::FieldSerializerRegistry::Resolve(field);
}
} // namespace

// Reflected float, double and Vec2 field codecs preserve NaN with sign, infinities and -0.
TEST(SceneValue, ReflectedFloatDoubleAndVec2CodecsPreserveSpecialValues)
{
    const Scene::IFieldSerializer* floatCodec = ResolveFieldCodec(ECS::FieldTypeId::Float, sizeof(float));
    const Scene::IFieldSerializer* doubleCodec = ResolveFieldCodec(ECS::FieldTypeId::Double, sizeof(double));
    const Scene::IFieldSerializer* vec2Codec = ResolveFieldCodec(ECS::FieldTypeId::Vec2, 2 * sizeof(float));
    ASSERT_NE(floatCodec, nullptr);
    ASSERT_NE(doubleCodec, nullptr);
    ASSERT_NE(vec2Codec, nullptr);

    const float floatCases[] = {
        std::numeric_limits<float>::quiet_NaN(),
        -std::numeric_limits<float>::quiet_NaN(),
        std::numeric_limits<float>::infinity(),
        -std::numeric_limits<float>::infinity(),
        -0.0f,
    };
    ECS::FieldInfo floatField{};
    floatField.Type = ECS::FieldTypeId::Float;
    floatField.Size = sizeof(float);
    for (const float expected : floatCases)
    {
        const std::string saved = floatCodec->Write(reinterpret_cast<const std::byte*>(&expected), floatField, Scene::SceneWriteContext::WithoutWorld());
        float actual = 1.0f;
        std::string error;
        ASSERT_TRUE(floatCodec->Read(saved, reinterpret_cast<std::byte*>(&actual), floatField, {}, &error))
            << saved << ": " << error;
        if (std::isnan(expected))
        {
            EXPECT_TRUE(std::isnan(actual)) << saved;
            EXPECT_EQ(std::signbit(actual), std::signbit(expected)) << saved;
        }
        else
        {
            EXPECT_EQ(actual, expected) << saved;
            EXPECT_EQ(std::signbit(actual), std::signbit(expected)) << saved;
        }
    }

    const double doubleCases[] = {
        std::numeric_limits<double>::quiet_NaN(),
        -std::numeric_limits<double>::quiet_NaN(),
        std::numeric_limits<double>::infinity(),
        -std::numeric_limits<double>::infinity(),
        -0.0,
    };
    ECS::FieldInfo doubleField{};
    doubleField.Type = ECS::FieldTypeId::Double;
    doubleField.Size = sizeof(double);
    for (const double expected : doubleCases)
    {
        const std::string saved = doubleCodec->Write(reinterpret_cast<const std::byte*>(&expected), doubleField, Scene::SceneWriteContext::WithoutWorld());
        double actual = 1.0;
        std::string error;
        ASSERT_TRUE(doubleCodec->Read(saved, reinterpret_cast<std::byte*>(&actual), doubleField, {}, &error))
            << saved << ": " << error;
        if (std::isnan(expected))
        {
            EXPECT_TRUE(std::isnan(actual)) << saved;
            EXPECT_EQ(std::signbit(actual), std::signbit(expected)) << saved;
        }
        else
        {
            EXPECT_EQ(actual, expected) << saved;
            EXPECT_EQ(std::signbit(actual), std::signbit(expected)) << saved;
        }
    }

    ECS::FieldInfo vec2Field{};
    vec2Field.Type = ECS::FieldTypeId::Vec2;
    vec2Field.Size = sizeof(Mathematics::Vector2);
    const Mathematics::Vector2 vec2Expected{std::numeric_limits<float>::infinity(), -0.0f};
    const std::string vec2Saved = vec2Codec->Write(reinterpret_cast<const std::byte*>(&vec2Expected), vec2Field, Scene::SceneWriteContext::WithoutWorld());
    Mathematics::Vector2 vec2Actual{1.0f, 1.0f};
    std::string vec2Error;
    ASSERT_TRUE(vec2Codec->Read(vec2Saved, reinterpret_cast<std::byte*>(&vec2Actual), vec2Field, {}, &vec2Error))
        << vec2Saved << ": " << vec2Error;
    EXPECT_EQ(vec2Actual.x, std::numeric_limits<float>::infinity());
    EXPECT_EQ(vec2Actual.y, 0.0f);
    EXPECT_TRUE(std::signbit(vec2Actual.y));
}

// A bare (sigil-free) GUID is the token the debug server's set_component hands a schema —
// it renders JSON strings as raw text. Without a dedicated branch it falls through to the
// number/identifier fallbacks, so schemas see Int or Identifier and reject a valid reference.
TEST(SceneValue, ParseValue_BareGuidToken)
{
    Scene::SceneValue v;
    std::string err;
    // Letter-leading: used to land as Identifier.
    ASSERT_TRUE(Scene::ParseValue("fedcba98-7654-3210-fedc-ba9876543210", v, &err)) << err;
    EXPECT_EQ(v.Kind, Scene::SceneValueKind::GuidRef);
    EXPECT_EQ(v.StringValue, "fedcba98-7654-3210-fedc-ba9876543210");

    // Digit-leading: used to land as Int(1234567) — strtoll stops at the first non-digit and
    // ParseInt64 never checked for full consumption.
    ASSERT_TRUE(Scene::ParseValue("01234567-89ab-cdef-0123-456789abcdef", v, &err)) << err;
    EXPECT_EQ(v.Kind, Scene::SceneValueKind::GuidRef);
    EXPECT_EQ(v.StringValue, "01234567-89ab-cdef-0123-456789abcdef");

    // Uppercase hex is still canonical GUID text.
    ASSERT_TRUE(Scene::ParseValue("0123ABCD-89AB-CDEF-0123-456789ABCDEF", v, &err)) << err;
    EXPECT_EQ(v.Kind, Scene::SceneValueKind::GuidRef);
}

// Only the canonical 8-4-4-4-12 shape is a GUID; near-misses must NOT be promoted (a schema
// would then hand them to GUID(), which silently yields a null guid).
TEST(SceneValue, ParseValue_NonGuidTokensAreNotGuidRefs)
{
    Scene::SceneValue v;
    for (const char* s : {"not-a-guid",                            // too short, non-hex
                          "0123456789ab-cdef-0123-456789abcdef",   // dashes in the wrong places
                          "0123456g-89ab-cdef-0123-456789abcdef",  // 'g' is not hex
                          "0123456789abcdef0123456789abcdef"})     // compact (no dashes)
    {
        Scene::ParseValue(s, v);
        EXPECT_NE(v.Kind, Scene::SceneValueKind::GuidRef) << "wrongly promoted '" << s << "'";
    }

    // The existing forms still parse as themselves.
    std::string err;
    ASSERT_TRUE(Scene::ParseValue("&{fedcba98-7654-3210-fedc-ba9876543210}", v, &err)) << err;
    EXPECT_EQ(v.Kind, Scene::SceneValueKind::GuidRef);
    ASSERT_TRUE(Scene::ParseValue("42", v, &err)) << err;
    EXPECT_EQ(v.Kind, Scene::SceneValueKind::Int);
    ASSERT_TRUE(Scene::ParseValue("Spherical", v, &err)) << err;
    EXPECT_EQ(v.Kind, Scene::SceneValueKind::Identifier);
}

TEST(SceneValue, FormatAssetRef_RoundTrips)
{
    const std::string s = Scene::FormatAssetRef("Models/cube.fbx", "12345678-aaaa-bbbb-cccc-1234567890ab");
    EXPECT_EQ(s, "[path=\"Models/cube.fbx\" guid=\"12345678-aaaa-bbbb-cccc-1234567890ab\"]");

    Scene::SceneValue v;
    std::string err;
    ASSERT_TRUE(Scene::ParseValue(s, v, &err)) << err;
    EXPECT_EQ(v.Kind, Scene::SceneValueKind::AssetRef);
    EXPECT_EQ(Scene::AssetRefPath(v), "Models/cube.fbx");
    EXPECT_EQ(Scene::AssetRefGuid(v), "12345678-aaaa-bbbb-cccc-1234567890ab");
}

TEST(SceneValue, FormatAssetRef_GuidOnly)
{
    EXPECT_EQ(Scene::FormatAssetRef("", "abc"), "[guid=\"abc\"]");
    EXPECT_EQ(Scene::FormatAssetRef("The \"old\" crate.fbx", "abc"), "[guid=\"abc\"]");
    EXPECT_EQ(Scene::FormatAssetRef("Two\nlines.fbx", "abc"), "[guid=\"abc\"]");
}

TEST(SceneValue, FormatAssetRef_PathOnly)
{
    EXPECT_EQ(Scene::FormatAssetRef("p", ""), "[path=\"p\"]");
}

namespace
{
Scene::SceneValue FloatItem(double value)
{
    Scene::SceneValue item;
    item.Kind = Scene::SceneValueKind::Float;
    item.FloatValue = value;
    return item;
}

Scene::SceneValue IntItem(long long value)
{
    Scene::SceneValue item;
    item.Kind = Scene::SceneValueKind::Int;
    item.IntValue = value;
    return item;
}

Scene::SceneValue TupleOf(std::vector<Scene::SceneValue> items)
{
    Scene::SceneValue tuple;
    tuple.Kind = Scene::SceneValueKind::Tuple;
    tuple.Items = std::move(items);
    return tuple;
}
} // namespace

// A tuple of three numbers reads in double, a whole number included.
TEST(SceneValue, ReadWorldPosition_ReadsThreeNumbersInDouble)
{
    Mathematics::WorldPosition position;
    ASSERT_TRUE(Scene::ReadWorldPosition(TupleOf({FloatItem(300000.0 + 17.0 / 1024.0), IntItem(-12), FloatItem(4.25)}),
                                         position));
    EXPECT_EQ(position, (Mathematics::WorldPosition{300000.0 + 17.0 / 1024.0, -12.0, 4.25}));
}

// Another item count, an item that is not a number, and an axis that is not finite are refused, and the
// position stays as it was.
TEST(SceneValue, ReadWorldPosition_RefusesAnotherCountANonNumberAndANonFiniteAxis)
{
    Scene::SceneValue text;
    text.Kind = Scene::SceneValueKind::String;
    const std::vector<Scene::SceneValue> refused = {
        TupleOf({FloatItem(1.0), FloatItem(2.0)}),
        TupleOf({FloatItem(1.0), FloatItem(2.0), FloatItem(3.0), FloatItem(4.0)}),
        FloatItem(1.0),
        TupleOf({FloatItem(1.0), text, FloatItem(3.0)}),
        TupleOf({FloatItem(1.0), FloatItem(std::numeric_limits<double>::infinity()), FloatItem(3.0)}),
        TupleOf({FloatItem(std::numeric_limits<double>::quiet_NaN()), FloatItem(2.0), FloatItem(3.0)}),
    };
    const Mathematics::WorldPosition before{7.0, 8.0, 9.0};
    for (size_t index = 0; index < refused.size(); ++index)
    {
        Mathematics::WorldPosition position = before;
        EXPECT_FALSE(Scene::ReadWorldPosition(refused[index], position)) << "case " << index;
        EXPECT_EQ(position, before) << "case " << index;
    }
}

namespace
{
// Helper: build a temp asset root, populate the resolver, and return both.
struct HealHarness
{
    std::filesystem::path projectRoot;
    std::filesystem::path scenePath;
    FakeAssetResolver resolver;
    GUID matGuid;
    std::filesystem::path matRel = "Materials/Mat.material";

    HealHarness(const char* tag)
    {
        projectRoot = std::filesystem::temp_directory_path() / (std::string("ge_heal_") + tag);
        std::error_code ec;
        std::filesystem::remove_all(projectRoot, ec);
        std::filesystem::create_directories(projectRoot / "Materials", ec);
        scenePath = projectRoot / "main.scene";
        resolver.SetRoot(projectRoot);
        // Mint a stable guid for the material.
        matGuid = GUID::Derive(GUID::Null(), "test-material-fixture");
        resolver.Bind(matGuid, matRel, AssetType::Material);
        // Touch the file on disk so AbsolutizeAuthoredPath has something real.
        std::ofstream f(projectRoot / matRel, std::ios::binary);
        f << "{}";
    }
    ~HealHarness()
    {
        std::error_code ec;
        std::filesystem::remove_all(projectRoot, ec);
    }
};

static void SetMatUserV2(MatUserV2& mu, const GUID& g, std::string_view path)
{
    if (!g.IsNull())
    {
        const std::string gs = g.ToString();
        const size_t n = std::min(gs.size(), sizeof(mu.guid) - 1);
        std::memcpy(mu.guid, gs.data(), n);
        mu.guid[n] = '\0';
    }
    if (!path.empty())
    {
        const size_t n = std::min(path.size(), sizeof(mu.path) - 1);
        std::memcpy(mu.path, path.data(), n);
        mu.path[n] = '\0';
    }
}

// Build a scene with a single MatUserV2 entity carrying a given (guid, path) pair,
// save it through WriteSceneFile (engaging the heal pass), and return the saved text.
static std::string SaveMatUserV2AndReadBack(HealHarness& h, const GUID& g, std::string_view path)
{
    ECS::World w;
    auto e = w.CreateEntity();
    w.AddComponentImmediate(e, Components::MakeSceneEntityTag("ent"));
    MatUserV2 mu{};
    SetMatUserV2(mu, g, path);
    w.AddComponentImmediate(e, mu);

    Scene::SceneWriteOptions opts;
    opts.assetResolver = &h.resolver;
    opts.preservePrefabInstances = false;
    opts.preserveSubscenes = false;
    if (!Scene::WriteSceneFile(w, h.scenePath, opts))
        return {};

    std::ifstream f(h.scenePath, std::ios::binary);
    std::string out((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    return out;
}
} // namespace

TEST(SceneIO_HealOnSave, GuidOnly_LooksUpPath)
{
    HealHarness h("guidonly");
    const std::string saved = SaveMatUserV2AndReadBack(h, h.matGuid, /*path*/ "");
    ASSERT_FALSE(saved.empty());
    EXPECT_NE(saved.find("MatUserV2.mat = [path=\"Materials/Mat.material\" guid=\""), std::string::npos)
        << saved;
    EXPECT_NE(saved.find(h.matGuid.ToString()), std::string::npos) << saved;
}

TEST(SceneIO_HealOnSave, PathOnly_LooksUpGuid)
{
    HealHarness h("pathonly");
    const std::string saved = SaveMatUserV2AndReadBack(h, GUID::Null(), "Materials/Mat.material");
    ASSERT_FALSE(saved.empty());
    EXPECT_NE(saved.find("MatUserV2.mat = [path=\"Materials/Mat.material\" guid=\""), std::string::npos)
        << saved;
    EXPECT_NE(saved.find(h.matGuid.ToString()), std::string::npos) << saved;
}

TEST(SceneIO_HealOnSave, StalePath_HealsToCanonicalPath)
{
    HealHarness h("stalepath");
    // Caller hands in a wrong path; resolver knows the guid maps to Mat.material.
    const std::string saved = SaveMatUserV2AndReadBack(h, h.matGuid, "Materials/OldNameThatMoved.material");
    ASSERT_FALSE(saved.empty());
    // Canonical path wins; stale path does NOT appear.
    EXPECT_NE(saved.find("path=\"Materials/Mat.material\""), std::string::npos) << saved;
    EXPECT_EQ(saved.find("OldNameThatMoved"), std::string::npos) << saved;
}

TEST(SceneIO_HealOnSave, BothPresent_GuidWinsWhenDisagreeing)
{
    HealHarness h("guidwins");
    // Bind a SECOND material with a different guid+path, then save with the OLD guid + NEW path.
    const GUID otherGuid = GUID::Derive(GUID::Null(), "other-material");
    h.resolver.Bind(otherGuid, "Materials/Other.material", AssetType::Material);
    std::ofstream f(h.projectRoot / "Materials/Other.material", std::ios::binary);
    f << "{}";
    f.close();

    // We pass matGuid (resolves to Mat.material) but authored path "Materials/Other.material".
    // Healing pass 1 trusts the guid → Mat.material wins.
    const std::string saved = SaveMatUserV2AndReadBack(h, h.matGuid, "Materials/Other.material");
    ASSERT_FALSE(saved.empty());
    EXPECT_NE(saved.find("path=\"Materials/Mat.material\""), std::string::npos) << saved;
    EXPECT_NE(saved.find(h.matGuid.ToString()), std::string::npos) << saved;
    EXPECT_EQ(saved.find(otherGuid.ToString()), std::string::npos) << saved;
}

TEST(SceneIO_HealOnSave, NoResolver_EmitsAuthoredFieldsAsIs)
{
    HealHarness h("noresolver");

    ECS::World w;
    auto e = w.CreateEntity();
    w.AddComponentImmediate(e, Components::MakeSceneEntityTag("ent"));
    MatUserV2 mu{};
    SetMatUserV2(mu, h.matGuid, "Materials/Mat.material");
    w.AddComponentImmediate(e, mu);

    Scene::SceneWriteOptions opts; // no resolver
    opts.preservePrefabInstances = false;
    opts.preserveSubscenes = false;
    ASSERT_TRUE(Scene::WriteSceneFile(w, h.scenePath, opts));

    std::ifstream f(h.scenePath, std::ios::binary);
    const std::string saved((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());

    EXPECT_NE(saved.find("path=\"Materials/Mat.material\""), std::string::npos) << saved;
    EXPECT_NE(saved.find(h.matGuid.ToString()), std::string::npos) << saved;
}

// A folder name that starts with two dots is inside the asset root: the save
// writes the path relative to the root, never the root's own text.
TEST(SceneIO_HealOnSave, FolderNameStartingWithTwoDots_SavesRelativePath)
{
    HealHarness h("dotdotfolder");
    const GUID dotFolderGuid = GUID::Derive(GUID::Null(), "dot-folder-material");
    h.resolver.Bind(dotFolderGuid, "..data/Mat.material", AssetType::Material);
    std::error_code error;
    std::filesystem::create_directories(h.projectRoot / "..data", error);
    ASSERT_FALSE(error) << error.message();
    ASSERT_TRUE(WriteFile(h.projectRoot / "..data/Mat.material", "{}"));

    const std::string saved = SaveMatUserV2AndReadBack(h, dotFolderGuid, /*path*/ "");
    ASSERT_FALSE(saved.empty());
    EXPECT_NE(saved.find("path=\"..data/Mat.material\""), std::string::npos) << saved;
    EXPECT_EQ(saved.find(h.projectRoot.generic_string()), std::string::npos) << saved;
}

// An authored path that folds back to the asset root, with no GUID the resolver
// knows, saves as a single dot, never the root's own text.
TEST(SceneIO_HealOnSave, AuthoredPathEqualToAssetRoot_SavesSingleDot)
{
    HealHarness h("rootpath");
    const std::string saved = SaveMatUserV2AndReadBack(h, GUID::Null(), "Materials/..");
    ASSERT_FALSE(saved.empty());
    EXPECT_NE(saved.find("MatUserV2.mat = [path=\".\"]"), std::string::npos) << saved;
    EXPECT_EQ(saved.find(h.projectRoot.generic_string()), std::string::npos) << saved;
}

// A path-only reference in a folder named "Café" gets its GUID on save. The code page spells
// this name, but the path text is UTF-8. This test is red only on a machine whose code page is
// not UTF-8.
TEST(SceneIO_HealOnSave, PathOnlyInAFolderTheCodePageSpells_LooksUpGuid)
{
    HealHarness h("pathonly_cafe");
    const std::string folderUtf8 = "Caf\xC3\xA9";
    const GUID cafeGuid = GUID::Derive(GUID::Null(), "cafe-folder-material");
    const std::filesystem::path relative = PathFromUtf8(folderUtf8) / "Mat.material";
    h.resolver.Bind(cafeGuid, relative, AssetType::Material);
    std::error_code error;
    std::filesystem::create_directories(h.projectRoot / PathFromUtf8(folderUtf8), error);
    ASSERT_FALSE(error) << error.message();
    ASSERT_TRUE(WriteFile(h.projectRoot / relative, "{}"));

    const std::string saved = SaveMatUserV2AndReadBack(h, GUID::Null(), folderUtf8 + "/Mat.material");
    ASSERT_FALSE(saved.empty());
    EXPECT_NE(saved.find(cafeGuid.ToString()), std::string::npos) << saved;
}

namespace
{
// Saves one MatUserV2 entity for each of `references` (tag, GUID, authored path) and returns the saved text.
std::string SaveMatUserV2EntitiesAndReadBack(HealHarness& h,
                                             std::span<const std::tuple<const char*, GUID, std::string_view>> references)
{
    ECS::World w;
    for (const auto& [tagText, guid, path] : references)
    {
        const ECS::EntityHandle e = w.CreateEntity();
        w.AddComponentImmediate(e, Components::MakeSceneEntityTag(tagText));
        MatUserV2 mu{};
        SetMatUserV2(mu, guid, path);
        w.AddComponentImmediate(e, mu);
    }
    Scene::SceneWriteOptions opts;
    opts.assetResolver = &h.resolver;
    if (!Scene::WriteSceneFile(w, h.scenePath, opts))
        return {};
    std::string saved;
    EXPECT_TRUE(ReadFile(h.scenePath, saved));
    return saved;
}

// The paths that a save of `instances` instances of Crate.prefab resolves on disk. The prefab's two entities name
// Materials/Mat.material and Materials/Other.material, and each instance swaps them, so a save writes all four lines.
std::size_t CountDiskResolutionsOfACrateSave(HealHarness& h, const GUID& otherGuid, int instances)
{
    const std::string mat = "[path=\"Materials/Mat.material\" guid=\"" + h.matGuid.ToString() + "\"]";
    const std::string other = "[path=\"Materials/Other.material\" guid=\"" + otherGuid.ToString() + "\"]";
    EXPECT_TRUE(WriteFile(h.projectRoot / "Crate.prefab", "[prefab version=1]\n"
                                                          "[entity id=\"root\"]\n"
                                                          "MatUserV2.mat = " + mat + "\n"
                                                          "[entity id=\"lid\" parent=\"root\"]\n"
                                                          "MatUserV2.mat = " + other + "\n"));
    std::string scene = "[scene name=\"Crates\" version=1]\n[resource id=\"p\" path=\"Crate.prefab\"]\n";
    for (int index = 0; index < instances; ++index)
        scene += "[prefab id=\"crate" + std::to_string(index) + "\" source=\"p\"]\nMatUserV2.mat = " + other +
                 "\nlid/MatUserV2.mat = " + mat + "\n";
    EXPECT_TRUE(WriteFile(h.scenePath, scene));
    ECS::World world;
    Scene::SceneReadOptions readOptions{};
    readOptions.AssetResolver = &h.resolver;
    const auto loaded = Scene::ReadSceneInto(world, h.scenePath, readOptions);
    EXPECT_TRUE(loaded) << loaded.Error->message;

    Scene::SceneWriteOptions writeOptions{};
    writeOptions.assetResolver = &h.resolver;
    const Scene::ScopedAssetPathResolutionCountForTesting resolutions;
    const auto written = Scene::WriteSceneFile(world, h.projectRoot / "Saved.scene", writeOptions);
    EXPECT_TRUE(written) << written.Error->message;
    return resolutions.Count();
}
} // namespace

// A save resolves each different asset path on disk once, whatever the count of prefab instances that name it: the
// asset root, the prefab and its two materials, for one instance and for 16.
TEST(SceneIO_HealOnSave, ASaveResolvesEachDifferentAssetPathOnDiskOnce)
{
    HealHarness h("resolveonce");
    const GUID otherGuid = GUID::Derive(GUID::Null(), "other-material");
    h.resolver.Bind(otherGuid, "Materials/Other.material", AssetType::Material);
    ASSERT_TRUE(WriteFile(h.projectRoot / "Materials/Other.material", "{}"));

    EXPECT_EQ(CountDiskResolutionsOfACrateSave(h, otherGuid, 1), 4u);
    EXPECT_EQ(CountDiskResolutionsOfACrateSave(h, otherGuid, 16), 4u);
}

namespace
{
// A component whose schema counts the calls of its Serialize, for the tests of what a save costs.
struct SerializeCountProbe
{
    float value = 0.0f;
};

int g_SerializeCountProbeCalls = 0;

class SerializeCountProbeSchema final : public Scene::ISceneComponentSchema
{
  public:
    std::string_view GetComponentName() const override { return "SerializeCountProbe"; }
    ECS::ComponentTypeId GetOwnedComponentType() const override
    {
        return ECS::GetComponentTypeId<SerializeCountProbe>();
    }

    void Serialize(const ECS::World& world, ECS::EntityHandle entity, [[maybe_unused]] const Scene::SceneWriteContext& ctx,
                   std::vector<std::string>& outLines) const override
    {
        ++g_SerializeCountProbeCalls;
        if (const auto* probe = world.GetComponent<SerializeCountProbe>(entity))
            outLines.push_back("SerializeCountProbe.value = " + Scene::FormatFloat(probe->value));
    }

    bool ApplyProperty(ECS::World& world, ECS::EntityHandle entity, const Scene::SceneReadContext& ctx,
                       std::string_view property, std::string_view value, std::string* outError) const override
    {
        if (property != "value")
            return Scene::ReportUnknownField(ctx, GetComponentName(), property, outError);
        SerializeCountProbe probe{};
        if (!Scene::ParseFloat(value, probe.value))
        {
            if (outError)
                *outError = "SerializeCountProbe.value must be a number";
            return false;
        }
        world.AddComponentImmediate(entity, probe);
        return true;
    }
};

GE_REGISTER_SCENE_SCHEMA(SerializeCountProbeSchema)

// The SerializeCountProbe Serialize calls of a save of `instances` instances of Probe.prefab. The prefab's root and
// lid each hold the probe, and each instance gives its lid's probe a value of its own.
int CountProbeSerializeCallsOfASave(HealHarness& h, int instances)
{
    EXPECT_TRUE(WriteFile(h.projectRoot / "Probe.prefab", "[prefab version=1]\n"
                                                          "[entity id=\"root\"]\n"
                                                          "SerializeCountProbe.value = 1\n"
                                                          "[entity id=\"lid\" parent=\"root\"]\n"
                                                          "SerializeCountProbe.value = 2\n"));
    std::string scene = "[scene name=\"Probes\" version=1]\n[resource id=\"p\" path=\"Probe.prefab\"]\n";
    for (int index = 0; index < instances; ++index)
        scene += "[prefab id=\"probe" + std::to_string(index) + "\" source=\"p\"]\nlid/SerializeCountProbe.value = " +
                 std::to_string(10 + index) + "\n";
    EXPECT_TRUE(WriteFile(h.scenePath, scene));
    ECS::World world;
    Scene::SceneReadOptions readOptions{};
    readOptions.AssetResolver = &h.resolver;
    const auto loaded = Scene::ReadSceneInto(world, h.scenePath, readOptions);
    EXPECT_TRUE(loaded) << loaded.Error->message;

    Scene::SceneWriteOptions writeOptions{};
    writeOptions.assetResolver = &h.resolver;
    const std::filesystem::path savedPath = h.projectRoot / "Saved.scene";
    g_SerializeCountProbeCalls = 0;
    const auto written = Scene::WriteSceneFile(world, savedPath, writeOptions);
    const int calls = g_SerializeCountProbeCalls;
    EXPECT_TRUE(written) << written.Error->message;
    std::string saved;
    EXPECT_TRUE(ReadFile(savedPath, saved));
    for (int index = 0; index < instances; ++index)
        EXPECT_NE(saved.find("lid/SerializeCountProbe.value = " + std::to_string(10 + index) + "\n"), std::string::npos)
            << saved;
    return calls;
}
} // namespace

// A save writes each component of a prefab's entity once, whatever the count of instances, and an instance's
// component that holds the same bytes as its prefab's costs no Serialize. Each instance changes its lid: one call for
// each lid, and one for the prefab's lid.
TEST(SceneIO_HealOnSave, ASaveSerializesEachComponentOfAPrefabOnceAndNoComponentThatTheInstanceKeeps)
{
    HealHarness h("serializeonce");
    EXPECT_EQ(CountProbeSerializeCallsOfASave(h, 1), 2);
    EXPECT_EQ(CountProbeSerializeCallsOfASave(h, 16), 17);
}

// A save writes each asset path as the text of the file that the path reaches on disk, relative to the asset root:
// a path through a folder link, a path in another letter case, and an authored `alias:` path. Two references to
// one path in one save write the same text.
TEST(SceneIO_HealOnSave, ASaveWritesThePathTextsOfALinkAnotherLetterCaseAndAnAlias)
{
    HealHarness h("pathtexts");
    std::error_code error;
    std::filesystem::create_directory_symlink(h.projectRoot / "Materials", h.projectRoot / "Linked", error);
    if (error)
        GTEST_SKIP() << "This process cannot make a folder link: " << error.message();
    const GUID linkedGuid = GUID::Derive(GUID::Null(), "linked-material");
    h.resolver.Bind(linkedGuid, "Linked/Mat.material", AssetType::Material);
    const GUID otherCaseGuid = GUID::Derive(GUID::Null(), "other-case-material");
    h.resolver.Bind(otherCaseGuid, "materials/MAT.material", AssetType::Material);
    const bool volumeIgnoresCase = std::filesystem::equivalent(h.projectRoot / "materials/MAT.material",
                                                               h.projectRoot / h.matRel, error);
    const std::tuple<const char*, GUID, std::string_view> references[] = {
        {"plain", h.matGuid, ""},
        {"linked", linkedGuid, ""},
        {"othercase", otherCaseGuid, ""},
        {"alias", GUID::Null(), "alias:Materials/Mat.material"},
        {"aliasagain", GUID::Null(), "alias:Materials/Mat.material"},
    };

    const std::string expected = std::format(
        "[scene name=\"main\" version=1]\n\n"
        "[entity id=\"plain\"]\n"
        "MatUserV2.mat = [path=\"Materials/Mat.material\" guid=\"{}\"]\n\n"
        "[entity id=\"linked\"]\n"
        "MatUserV2.mat = [path=\"Materials/Mat.material\" guid=\"{}\"]\n\n"
        "[entity id=\"othercase\"]\n"
        "MatUserV2.mat = [path=\"{}\" guid=\"{}\"]\n\n"
        "[entity id=\"alias\"]\n"
        "MatUserV2.mat = [path=\"alias:Materials/Mat.material\"]\n\n"
        "[entity id=\"aliasagain\"]\n"
        "MatUserV2.mat = [path=\"alias:Materials/Mat.material\"]\n",
        h.matGuid.ToString(), linkedGuid.ToString(),
        volumeIgnoresCase ? "Materials/Mat.material" : "materials/MAT.material", otherCaseGuid.ToString());

    const std::string saved = SaveMatUserV2EntitiesAndReadBack(h, references);
    EXPECT_TRUE(saved.starts_with(expected)) << saved;
}

TEST(SceneIO_LoadFallback, CrossProjectGuidMiss_FallsBackToPath)
{
    HealHarness h("xprojload");

    // Write a scene where the saved guid is UNKNOWN to the resolver, but the path matches.
    const GUID unknownGuid = GUID::Derive(GUID::Null(), "stale-guid-from-old-project");
    const std::string scene = std::string(
                                  "[scene name=\"x\" version=1]\n\n"
                                  "[entity id=\"ent\"]\n"
                                  "Name.value = \"E\"\n"
                                  "Transform.position = (0, 0, 0)\n"
                                  "Transform.rotation = (0, 0, 0, 1)\n"
                                  "Transform.scale = (1, 1, 1)\n"
                                  "MatUserV2.mat = [path=\"Materials/Mat.material\" guid=\"") +
                              unknownGuid.ToString() + "\"]\n";
    {
        std::ofstream f(h.scenePath, std::ios::binary);
        f.write(scene.data(), static_cast<std::streamsize>(scene.size()));
    }

    Scene::SceneReadOptions opts;
    Scene::SceneInstantiateOptions instantiateOptions;
    instantiateOptions.ClearWorldFirst = true;
    opts.AssetResolver = &h.resolver;
    opts.AssetRootOverride = h.projectRoot;

    ECS::World w;
    ASSERT_TRUE(Scene::ReadSceneInto(w, h.scenePath, opts, instantiateOptions));
    auto handle = FindByTag(w, "ent");
    ASSERT_TRUE(handle.IsValid());
    auto* m = w.GetComponent<MatUserV2>(handle);
    ASSERT_NE(m, nullptr);

    // Cross-project recovery: registry didn't know unknownGuid, so the load helper
    // called GetOrCreateAssetGuid(path) and bound a fresh guid.
    ASSERT_NE(m->guid[0], '\0');
    const GUID storedGuid(std::string(m->guid));
    EXPECT_FALSE(storedGuid.IsNull());
    EXPECT_NE(storedGuid, unknownGuid);
    EXPECT_GE(h.resolver.MintCalls(), 1);
}

// A packaged game lists a cooked texture and has no source file for it. The path of a reference with an unknown GUID
// finds the row also when its letter case differs.
TEST(SceneIO_LoadFallback, AnUnknownGuidTakesTheListedAssetWhosePathHasAnotherLetterCase)
{
    HealHarness h("othercaserow");
    h.resolver.SetStoreIgnoresCase(true);
    const GUID wall = GUID::Derive(GUID::Null(), "cooked-wall");
    h.resolver.Bind(wall, "Textures/Wall.png", AssetType::Texture);
    ASSERT_TRUE(WriteFile(h.scenePath, "[scene name=\"x\" version=1]\n\n"
                                       "[entity id=\"ent\"]\n"
                                       "MatUserV2.mat = [path=\"textures/wall.png\" guid=\"" +
                                           GUID::Derive(GUID::Null(), "guid-of-another-project").ToString() + "\"]\n"));
    Scene::SceneReadOptions options;
    options.AssetResolver = &h.resolver;
    options.AssetRootOverride = h.projectRoot;

    ECS::World world;
    ASSERT_TRUE(Scene::ReadSceneInto(world, h.scenePath, options));
    const auto* user = world.GetComponent<MatUserV2>(FindByTag(world, "ent"));
    ASSERT_NE(user, nullptr);
    EXPECT_EQ(GUID(std::string(user->guid)), wall);
}

namespace
{
// One entity whose MeshRenderer.material names a GUID nothing knows, at a path with no file; returns
// the reference line as authored.
std::string WriteAbsentAssetScene(HealHarness& h, const GUID& absentGuid)
{
    h.resolver.SetMintRequiresFileOnDisk(true); // the editor's registry refuses absent files
    const std::string referenceLine = "MeshRenderer.material = [path=\"Materials/Gone.material\" guid=\"" +
                                      absentGuid.ToString() + "\"]";
    const std::string scene = "[scene name=\"x\" version=1]\n\n"
                              "[entity id=\"ent\"]\n" +
                              referenceLine + "\n";
    std::ofstream f(h.scenePath, std::ios::binary);
    f.write(scene.data(), static_cast<std::streamsize>(scene.size()));
    return referenceLine;
}

Scene::SceneInstantiateResult LoadHarnessScene(HealHarness& h, ECS::World& w)
{
    Scene::SceneReadOptions opts;
    Scene::SceneInstantiateOptions instantiateOptions;
    instantiateOptions.ClearWorldFirst = true;
    opts.AssetResolver = &h.resolver;
    opts.AssetRootOverride = h.projectRoot;
    return Scene::ReadSceneInto(w, h.scenePath, opts, instantiateOptions);
}

std::string SaveHarnessSceneAndReadBack(HealHarness& h, ECS::World& w)
{
    Scene::SceneWriteOptions opts;
    opts.assetResolver = &h.resolver;
    opts.preservePrefabInstances = false;
    opts.preserveSubscenes = false;
    if (!Scene::WriteSceneFile(w, h.scenePath, opts))
        return {};
    std::ifstream f(h.scenePath, std::ios::binary);
    return std::string((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
}
} // namespace

// A reference whose file is absent loads degraded, and the component keeps only its GUID. The save
// must still write the path the scene authored: it is what heals the reference once the file
// returns, and dropping it is silent data loss in every scene with a missing asset.
TEST(SceneIO_LoadFallback, AbsentAssetKeepsItsAuthoredPathThroughLoadAndSave)
{
    HealHarness h("absentkeepspath");
    const std::string referenceLine =
        WriteAbsentAssetScene(h, GUID::Derive(GUID::Null(), "material-whose-file-is-gone"));
    ECS::World w;
    ASSERT_TRUE(LoadHarnessScene(h, w));

    const std::string saved = SaveHarnessSceneAndReadBack(h, w);
    EXPECT_NE(saved.find(referenceLine + "\n"), std::string::npos) << saved;
}

// A path with a ':' after its first part names no file (on Windows that ':' starts a drive or a file stream), also when
// a file of that name is on disk. The scene loads with the reference missing, says so once and saves the text that it
// read.
TEST(SceneIO_LoadFallback, ColonPathLoadsMissingWarnsOnceAndKeepsItsText)
{
    HealHarness h("colonpath");
    h.resolver.SetMintRequiresFileOnDisk(true);
#ifndef _WIN32
    // macOS and Linux can hold this file: without the refusal the load binds the reference to it.
    EXPECT_TRUE(WriteFile(h.projectRoot / "Materials" / "C:Colon.material", "{}"));
#endif
    const std::string referenceLine = "MeshRenderer.material = [path=\"Materials/C:Colon.material\" guid=\"" +
                                      GUID::Derive(GUID::Null(), "material-at-a-colon-path").ToString() + "\"]";
    EXPECT_TRUE(WriteFile(h.scenePath, "[scene name=\"x\" version=1]\n\n[entity id=\"ent\"]\n" + referenceLine + "\n"));

    std::vector<std::string> warnings;
    std::string saved;
    {
        TestLog::ScopedEngineLogCapture capture(&warnings, Logger::LogLevel::Warning);
        ECS::World w;
        ASSERT_TRUE(LoadHarnessScene(h, w));
        saved = SaveHarnessSceneAndReadBack(h, w);
        Logger::Log::Flush();
    }

    EXPECT_NE(saved.find(referenceLine + "\n"), std::string::npos) << saved;
    EXPECT_EQ(h.resolver.MintCalls(), 0);
    int refusals = 0;
    for (const std::string& line : warnings)
    {
        if (line.find("'Materials/C:Colon.material' names no file") != std::string::npos)
            ++refusals;
    }
    EXPECT_EQ(refusals, 1) << "the load and the save refuse the path three times, and one Warning says so";
}

// Leaving play mode and a snapshot undo or redo restore the world from a snapshot; the next save
// must still write the authored path.
TEST(SceneIO_LoadFallback, AbsentAssetKeepsItsAuthoredPathThroughASnapshotRestore)
{
    HealHarness h("absentsnapshot");
    const std::string referenceLine =
        WriteAbsentAssetScene(h, GUID::Derive(GUID::Null(), "material-whose-file-is-gone"));
    ECS::World w;
    ASSERT_TRUE(LoadHarnessScene(h, w));

    w.DeserializeWorld(w.SerializeWorld());

    const std::string saved = SaveHarnessSceneAndReadBack(h, w);
    EXPECT_NE(saved.find(referenceLine + "\n"), std::string::npos) << saved;
}

namespace
{
// Adds a scene to `w` that names the absent asset by Old/Stale.material. With `stops`, its load fails after it read the
// reference.
bool AddSceneWithAnotherPath(HealHarness& h, ECS::World& w, const GUID& absentGuid, bool stops)
{
    const std::filesystem::path added = h.projectRoot / "Added.scene";
    const std::string entities = "[entity id=\"other\"]\nMeshRenderer.material = [path=\"Old/Stale.material\" guid=\"" +
                                 absentGuid.ToString() + "\"]\n";
    EXPECT_TRUE(stops ? WriteSceneThatStopsAtItsSubscene(added, entities)
                      : WriteFile(added, "[scene name=\"Added\" version=1]\n" + entities));
    EndOfMemory end(w);
    Scene::SceneReadOptions options;
    options.AssetResolver = &h.resolver;
    options.AssetRootOverride = h.projectRoot;
    return static_cast<bool>(Scene::ReadSceneInto(
        w, added, options, {.ClearWorldFirst = false, .EmbedMaterializer = stops ? &end : nullptr}));
}
} // namespace

TEST(SceneIO_LoadFallback, AnAddedSceneDoesNotChangeThePathOfAnAbsentAsset)
{
    const GUID absentGuid = GUID::Derive(GUID::Null(), "material-whose-file-is-gone");
    for (const bool stops : {false, true})
    {
        SCOPED_TRACE(stops ? "the added scene fails to load" : "the added scene loads");
        HealHarness h(stops ? "addedstops" : "addedloads");
        const std::string referenceLine = WriteAbsentAssetScene(h, absentGuid);
        ECS::World w;
        ASSERT_TRUE(LoadHarnessScene(h, w));
        ASSERT_NE(AddSceneWithAnotherPath(h, w, absentGuid, stops), stops);

        const std::string saved = SaveHarnessSceneAndReadBack(h, w);
        EXPECT_NE(saved.find(referenceLine + "\n"), std::string::npos) << saved;
        EXPECT_EQ(saved.find("Stale.material"), std::string::npos) << saved;
    }
}

TEST(SceneIO_LoadFallback, AnAddedSceneBringsThePathOfAnAbsentAssetThatHasNone)
{
    HealHarness h("addedbringspath");
    const GUID absentGuid = GUID::Derive(GUID::Null(), "material-whose-file-is-gone");
    WriteAbsentAssetScene(h, absentGuid);
    const std::string guidPart = "guid=\"" + absentGuid.ToString() + "\"]\n";
    ASSERT_TRUE(WriteFile(h.scenePath, "[scene name=\"x\" version=1]\n\n[entity id=\"ent\"]\n"
                                       "MeshRenderer.material = [" + guidPart));
    ECS::World w;
    ASSERT_TRUE(LoadHarnessScene(h, w));
    ASSERT_TRUE(AddSceneWithAnotherPath(h, w, absentGuid, false));

    const std::string saved = SaveHarnessSceneAndReadBack(h, w);
    EXPECT_EQ(saved.find("material = [" + guidPart), std::string::npos) << saved;
    EXPECT_NE(saved.find("material = [path=\"Old/Stale.material\" " + guidPart), std::string::npos) << saved;
}

// The second line of one scene names the asset by its GUID alone.
TEST(SceneIO_LoadFallback, ALineWithoutAPathKeepsThePathOfAnAbsentAsset)
{
    HealHarness h("absentlatergap");
    const GUID absentGuid = GUID::Derive(GUID::Null(), "material-whose-file-is-gone");
    const std::string referenceLine = WriteAbsentAssetScene(h, absentGuid);
    std::ofstream(h.scenePath, std::ios::binary | std::ios::app)
        << "\n[entity id=\"second\"]\nMeshRenderer.material = [guid=\"" << absentGuid.ToString() << "\"]\n";
    ECS::World w;
    ASSERT_TRUE(LoadHarnessScene(h, w));

    const std::string saved = SaveHarnessSceneAndReadBack(h, w);
    const std::size_t first = saved.find(referenceLine + "\n");
    ASSERT_NE(first, std::string::npos) << saved;
    EXPECT_NE(saved.find(referenceLine + "\n", first + 1), std::string::npos) << saved;
}

// A revert to the committed version of a line applies that line to the open scene, as the Inspector does.
TEST(SceneIO_LoadFallback, ALineAppliedToTheOpenSceneSetsThePathOfAnAbsentAsset)
{
    HealHarness h("absentrevert");
    const GUID absentGuid = GUID::Derive(GUID::Null(), "material-whose-file-is-gone");
    WriteAbsentAssetScene(h, absentGuid);
    ECS::World w;
    ASSERT_TRUE(LoadHarnessScene(h, w));

    const std::string committed = "[path=\"Materials/Committed.material\" guid=\"" + absentGuid.ToString() + "\"]";
    Scene::SceneReadContext context{};
    context.TargetWorld = &w;
    std::string error;
    ASSERT_TRUE(Scene::SceneSchemaRegistry::Find("MeshRenderer")
                    ->ApplyProperty(w, FindByTag(w, "ent"), context, "material", committed, &error))
        << error;
    const std::string saved = SaveHarnessSceneAndReadBack(h, w);
    EXPECT_NE(saved.find("MeshRenderer.material = " + committed + "\n"), std::string::npos) << saved;
}

// The recorded path matters only while the GUID names no asset: once the asset is known, at
// whatever path, the save writes the asset's own path.
TEST(SceneIO_LoadFallback, ResolvedAssetWritesItsOwnPathOverTheRecordedOne)
{
    HealHarness h("absentresolved");
    const GUID absentGuid = GUID::Derive(GUID::Null(), "material-whose-file-is-gone");
    WriteAbsentAssetScene(h, absentGuid);
    ECS::World w;
    ASSERT_TRUE(LoadHarnessScene(h, w));

    h.resolver.Bind(absentGuid, "Materials/Moved.material", AssetType::Material);

    const std::string saved = SaveHarnessSceneAndReadBack(h, w);
    EXPECT_NE(saved.find("MeshRenderer.material = [path=\"Materials/Moved.material\" guid=\"" +
                         absentGuid.ToString() + "\"]\n"),
              std::string::npos)
        << saved;
    EXPECT_EQ(saved.find("Gone.material"), std::string::npos) << saved;
}

namespace
{
// Copies a scene to a unique temp path, so a test loads it from a path that no other
// test uses.
std::filesystem::path CopySceneToTemp(const std::filesystem::path& source, const char* name)
{
    const auto destination = MakeTempPath(name);
    std::error_code ec;
    std::filesystem::copy_file(source, destination,
                               std::filesystem::copy_options::overwrite_existing, ec);
    return ec ? std::filesystem::path{} : destination;
}
} // namespace

// No schema reads a pre-volume modifier block or a TerrainCorridorEffect block: each is a
// component no registered type is named, which the load warns about and keeps, and the save
// writes back. It adds no volume and no effect to its entity.
TEST(SceneIO, Load_ARemovedTerrainModifierBlockIsAComponentNoTypeRegisters)
{
    Scene::EnsureTerrainSceneSchemasRegistered();
    const auto scenePath = MakeTempPath("terrain_removed_modifier_blocks.scene");
    const std::string src =
        "[scene name=\"RemovedTerrainModifierBlocks\" version=1]\n"
        "\n"
        "[entity id=\"pad\"]\n"
        "TerrainFlattenModifier.radius = 30\n"
        "TerrainFlattenModifier.targetHeight = 12\n"
        "\n"
        "[entity id=\"approach\"]\n"
        "TerrainCorridorEffect.group = \"Approaches\"\n"
        "TerrainCorridorEffect.targetHeight = 2.5\n";

    std::vector<std::string> logLines;
    TestLog::ScopedEngineLogCapture capture(&logLines, Logger::LogLevel::Warning);
    Logger::Log::Warning("SceneIO removed-modifier capture self test");
    Logger::Log::Flush();
    ASSERT_EQ(TestLog::CountLinesContaining(logLines, "SceneIO removed-modifier capture self test"), 1u)
        << "the capture is not receiving engine warnings";
    capture.Clear();

    ECS::World w;
    const Scene::SceneDegradation report = LoadSceneTextWithReport(w, scenePath, src);
    Logger::Log::Flush();
    EXPECT_TRUE(report.skips.empty());
    EXPECT_EQ(TestLog::CountLinesContaining(logLines, "no registered type is named 'TerrainFlattenModifier'"), 1u);
    EXPECT_EQ(TestLog::CountLinesContaining(logLines, "no registered type is named 'TerrainCorridorEffect'"), 1u);

    const std::pair<const char*, const char*> kept[] = {{"pad", "TerrainFlattenModifier"},
                                                        {"approach", "TerrainCorridorEffect"}};
    for (const auto& [tag, blockName] : kept)
    {
        const auto e = FindByTag(w, tag);
        ASSERT_TRUE(e.IsValid()) << tag;
        EXPECT_EQ(w.GetComponent<Components::TerrainModifierVolume>(e), nullptr) << tag;
        EXPECT_EQ(w.GetComponent<Components::TerrainFlattenEffect>(e), nullptr) << tag;
        ASSERT_EQ(w.GetUnresolvedComponents().Map().count(e), 1u) << tag;
        EXPECT_EQ(w.GetUnresolvedComponents().Map().at(e).front().Name, blockName);
    }

    const auto savedPath = MakeTempPath("terrain_removed_modifier_blocks_saved.scene");
    ASSERT_TRUE(Scene::WriteSceneFile(w, savedPath, Scene::SceneWriteOptions{}));
    std::string text;
    ASSERT_TRUE(ReadFile(savedPath, text));
    EXPECT_NE(text.find("TerrainFlattenModifier.targetHeight = 12\n"), std::string::npos) << text;
    EXPECT_NE(text.find("TerrainCorridorEffect.group = \"Approaches\"\n"), std::string::npos) << text;
}

// The committed project scene renders with the engine's default look, which it does not author.
// CommittedScenesLoadWithNoSkippedFieldAndNoUnknownComponent covers its load with no skip.
TEST(SceneIO, CommittedProjectSceneRendersWithTheDefaultLook)
{
    const auto scenesDir = ResolveStagedFixturePath("Tests/Projects/Biggles/Assets/Scenes");
    const auto landscape = CopySceneToTemp(scenesDir / "Lanscape.scene", "biggles_look.scene");
    ASSERT_FALSE(landscape.empty());
    Scene::EnsureTerrainSceneSchemasRegistered();

    ECS::World world;
    Scene::SceneReadOptions opts{};
    opts.AssetRootOverride = landscape.parent_path();
    const auto readResult = Scene::ReadSceneInto(world, landscape, opts);
    ASSERT_TRUE(readResult) << readResult.Error->message;

    int volumes = 0;
    auto query = world.Query<ECS::Read<Components::PostProcessVolume>>();
    query.Each(
        [&](ECS::EntityHandle, const Components::PostProcessVolume& volume)
        {
            ++volumes;
            EXPECT_EQ(volume.Look, Components::PostProcessVolume{}.Look)
                << "Lanscape.scene's post-process volume does not render with the engine's default look";
        });
    EXPECT_EQ(volumes, 1);
}

namespace
{
// Owns the spline service for one test when no other test started it, and shuts it down on every exit.
class ScopedSplineService
{
  public:
    ScopedSplineService() : m_Owns(!SplineECS::SplineService::IsInitialized())
    {
        if (m_Owns)
            SplineECS::SplineService::Initialize();
    }
    ~ScopedSplineService()
    {
        if (m_Owns)
            SplineECS::SplineService::Shutdown();
    }
    ScopedSplineService(const ScopedSplineService&) = delete;
    ScopedSplineService& operator=(const ScopedSplineService&) = delete;

  private:
    bool m_Owns;
};

// A project's asset folder. Git tracks it as "Assets"; a checkout on a case-insensitive file system
// can hold it as "assets".
bool IsAssetFolderName(const std::filesystem::path& name)
{
    return EqualsIgnoreCase(name.string(), "assets");
}

// The Assets folder of the project that holds the committed scene `file`, or the scene's own folder when no
// folder between it and `repo` has that name.
std::filesystem::path AssetFolderOf(const std::filesystem::path& file, const std::filesystem::path& repo)
{
    std::filesystem::path folder = file.parent_path();
    while (!IsAssetFolderName(folder.filename()) && folder != repo)
        folder = folder.parent_path();
    return folder == repo ? file.parent_path() : folder;
}

// True when `declared` has the field that the scene key `key` names: the field, a value inside it ("First.Height",
// whose second name is not checked), or one element of an array of asset references ("Spawn0").
bool DeclaresField(const ComponentScanner::ParsedStruct& declared, std::string_view key)
{
    for (const ComponentScanner::FieldDecl& field : declared.Fields)
    {
        if (!key.starts_with(field.Name))
            continue;
        const std::string_view rest = key.substr(field.Name.size());
        if (rest.empty() || rest.front() == '.' || (field.ArrayExtent && IsAsciiDigit(rest.front())))
            return true;
    }
    return false;
}

// True when a C++ header under `assetFolder` declares `component` with each field that the scene writes, as the
// component scanner reads it. The project's own native module registers it, and this suite loads no project module.
bool ProjectDeclaresComponent(const std::filesystem::path& assetFolder, const ECS::PreservedComponent& component)
{
    std::error_code error;
    for (std::filesystem::recursive_directory_iterator entries(assetFolder, error), end; !error && entries != end;
         entries.increment(error))
    {
        const std::filesystem::path extension = entries->path().extension();
        std::string header;
        if ((extension != ".h" && extension != ".hpp") || !ReadFile(entries->path(), header))
            continue;
        std::vector<ComponentScanner::SourceWarning> warnings;
        for (const ComponentScanner::ParsedStruct& declared :
             ComponentScanner::StructParser::Parse(ComponentScanner::CommentStripper::Strip(header).Text, warnings))
            if (declared.Name == component.Name && ComponentScanner::InheritsBase(declared.Bases, "ComponentBase"))
                return std::ranges::all_of(component.Props, [&declared](const auto& property)
                                           { return DeclaresField(declared, property.first); });
    }
    return false;
}

// Reads the committed scene `file` of the repository `repo` into `world`. The scene resolves its asset references
// against its own project's Assets folder and the editor's, as the editor does: the editor's source holds both
// Apps/Editor/Assets and the engine content of Engine/Assets (Engine/Assets/README.md). A path reference must name a
// file on disk.
Scene::SceneInstantiateResult ReadCommittedScene(ECS::World& world, const std::filesystem::path& file,
                                                 const std::filesystem::path& repo)
{
    const std::filesystem::path editorAssets = repo / "Apps/Editor/Assets";
    const std::filesystem::path engineAssets = repo / "Engine/Assets";
    const std::filesystem::path assetRoot = AssetFolderOf(file, repo);

    FakeAssetResolver resolver;
    resolver.SetRoot(assetRoot);
    resolver.SetMintRequiresFileOnDisk(true);
    if (assetRoot != editorAssets)
        resolver.AddMountRoot(editorAssets);
    resolver.AddMountRoot(engineAssets);

    Scene::SceneReadOptions opts{};
    opts.AssetResolver = &resolver;
    opts.AssetRootOverride = assetRoot;
    opts.ProjectRoot = assetRoot.parent_path();
    return Scene::ReadSceneInto(world, file, opts);
}

// The committed scene and prefab files under the folders of the repository that hold them.
std::vector<std::filesystem::path> CommittedScenesAndPrefabs(const std::filesystem::path& repo)
{
    std::vector<std::filesystem::path> scenes;
    for (const char* root : {"Apps", "Engine/Tests/Fixtures", "Tests/Projects", "Tests/EditorHarness", "Tools/Web"})
    {
        std::error_code error;
        for (std::filesystem::recursive_directory_iterator entries(repo / root, error), end; !error && entries != end;
             entries.increment(error))
        {
            const std::filesystem::path extension = entries->path().extension();
            if (entries->is_regular_file() && (extension == ".scene" || extension == ".prefab"))
                scenes.push_back(entries->path());
        }
        EXPECT_FALSE(error) << "cannot list committed scenes under " << (repo / root).generic_string() << ": "
                            << error.message();
    }
    return scenes;
}

// True when the block of the entity `id` in the scene text `text` holds a line whose key is `key`, without case.
bool EntityBlockHoldsKey(const std::string& text, std::string_view id, std::string_view key)
{
    const std::string header = "[entity id=\"" + std::string(id) + "\"";
    std::size_t at = text.find(header);
    if (at == std::string::npos)
        return false;
    at = text.find('\n', at);
    while (at != std::string::npos && at + 1 < text.size() && text[at + 1] != '[')
    {
        const std::size_t end = text.find('\n', at + 1);
        const std::string_view line = std::string_view(text).substr(at + 1, end == std::string::npos ? std::string::npos
                                                                                                      : end - at - 1);
        const std::size_t equals = line.find('=');
        if (equals != std::string_view::npos && EqualsIgnoreCase(TrimWhitespaceView(line.substr(0, equals)), key))
            return true;
        at = end;
    }
    return false;
}
} // namespace

// Every committed scene loads with every authored line applied: no field the schema refuses or does
// not have, and no component or field that neither this build nor the scene's own project declares. The
// subject is the authored text in the repository, so the test reads the source tree, not the staged copy,
// which holds only some of these scenes. Each scene resolves its asset references against its own project's
// Assets folder and the editor's, as the editor does; a path reference must name a file on disk.
TEST(SceneIO, CommittedScenesLoadWithNoSkippedFieldAndNoUnknownComponent)
{
    Scene::EnsureTerrainSceneSchemasRegistered();
    const ScopedSplineService splines;

    const std::filesystem::path repo(GE_REPO_SOURCE_DIR);
    int scenes = 0;
    for (const char* root : {"Apps", "Engine/Tests/Fixtures", "Tests/Projects", "Tests/EditorHarness", "Tools/Web"})
    {
        std::error_code error;
        std::filesystem::recursive_directory_iterator entries(repo / root, error);
        ASSERT_FALSE(error) << "cannot list committed scenes under " << (repo / root).generic_string() << ": "
                            << error.message();
        for (const auto& entry : entries)
        {
            if (!entry.is_regular_file() || entry.path().extension() != ".scene")
                continue;
            ++scenes;
            const auto relative = entry.path().lexically_relative(repo).generic_string();
            ECS::World world;
            const Scene::SceneInstantiateResult readResult = ReadCommittedScene(world, entry.path(), repo);
            const Scene::SceneDegradation& degradation = readResult.Degradation;
            if (!readResult)
            {
                ADD_FAILURE() << relative << ": " << readResult.Error->message;
                continue;
            }
            for (const auto& skip : degradation.skips)
                ADD_FAILURE() << relative << ':' << skip.line << ' ' << skip.entityId << ' ' << skip.component << '.'
                              << skip.field << ": " << skip.message;
            for (const auto& [entity, components] : world.GetUnresolvedComponents().Map())
                for (const auto& component : components)
                    if (!ProjectDeclaresComponent(AssetFolderOf(entry.path(), repo), component))
                        ADD_FAILURE() << relative << ": no registered component is named " << component.Name
                                      << ", and no header of its project has `struct " << component.Name
                                      << " : ECS::ComponentBase` with each field that the scene writes";
        }
    }
    EXPECT_GT(scenes, 0) << "no committed scene found under " << repo.generic_string();
}

namespace
{
// Reads scenes as a game does (Application::Initialize with EnableEditor false) until it goes out of scope.
class GameSceneReads
{
  public:
    GameSceneReads() { Scene::SetReadsEditorOnlyComponents(false); }
    ~GameSceneReads() { Scene::SetReadsEditorOnlyComponents(true); }
    GameSceneReads(const GameSceneReads&) = delete;
    GameSceneReads& operator=(const GameSceneReads&) = delete;
};

// The editor-only components that the entities of `world` hold, counted per entity and type.
int CountEditorOnlyComponents(ECS::World& world, const std::vector<ECS::ComponentTypeId>& editorOnlyTypes)
{
    int count = 0;
    world.Query<ECS::Read<Components::SceneEntityTag>>().IncludeDisabled().Each(
        [&](ECS::EntityHandle entity, const Components::SceneEntityTag&)
        {
            for (const ECS::ComponentTypeId type : editorOnlyTypes)
                count += world.HasComponent(entity, type) ? 1 : 0;
        });
    return count;
}
} // namespace

// A game reads every scene and prefab of every project template with every line applied and no editor-only
// component in its world, so a new project's first run logs no error for the template's authoring aids (the
// Basic 3D ground marker). The editor reads the same files with those components: the control that the walk sees them.
TEST(SceneIO, AGameReadsEveryProjectTemplateSceneWithNoSkipAndNoEditorOnlyComponent)
{
    Scene::EnsureTerrainSceneSchemasRegistered();
    const ScopedSplineService splines;
    std::vector<ECS::ComponentTypeId> editorOnlyTypes;
    for (const ECS::ComponentTypeId type : ECS::ComponentFactory::DefaultByteTypes())
        if (ECS::ComponentFieldRegistry::IsComponentEditorOnly(type))
            editorOnlyTypes.push_back(type);
    ASSERT_FALSE(editorOnlyTypes.empty()) << "no registered component is editor-only";

    const std::filesystem::path repo(GE_REPO_SOURCE_DIR);
    const std::filesystem::path templates = repo / "Apps/Editor/ProjectTemplates";
    int files = 0;
    int inTheEditor = 0;
    std::error_code error;
    for (std::filesystem::recursive_directory_iterator entries(templates, error), end; !error && entries != end;
         entries.increment(error))
    {
        const std::filesystem::path extension = entries->path().extension();
        if (!entries->is_regular_file() || (extension != ".scene" && extension != ".prefab"))
            continue;
        ++files;
        const auto relative = entries->path().lexically_relative(repo).generic_string();
        {
            ECS::World editorWorld;
            if (ReadCommittedScene(editorWorld, entries->path(), repo))
                inTheEditor += CountEditorOnlyComponents(editorWorld, editorOnlyTypes);
        }

        const GameSceneReads gameReads;
        ECS::World world;
        const Scene::SceneInstantiateResult readResult = ReadCommittedScene(world, entries->path(), repo);
        if (!readResult)
        {
            ADD_FAILURE() << relative << ": " << readResult.Error->message;
            continue;
        }
        for (const auto& skip : readResult.Degradation.skips)
            ADD_FAILURE() << relative << ':' << skip.line << ' ' << skip.entityId << ' ' << skip.component << '.'
                          << skip.field << ": " << skip.message;
        for (const auto& [entity, components] : world.GetUnresolvedComponents().Map())
            for (const auto& component : components)
                ADD_FAILURE() << relative << ": no registered component is named " << component.Name;
        EXPECT_EQ(CountEditorOnlyComponents(world, editorOnlyTypes), 0) << relative;
    }
    EXPECT_FALSE(error) << "cannot list the project templates under " << templates.generic_string() << ": "
                        << error.message();
    EXPECT_GT(files, 0) << "no project template scene found under " << templates.generic_string();
    EXPECT_GT(inTheEditor, 0) << "no template scene holds an editor-only component, so the game read checks nothing";
}

static const char* const kMeasuredLidPrefab = "[prefab version=1]\n"
                                              "[entity id=\"root\"]\n"
                                              "Name.value = \"Crate\"\n"
                                              "[entity id=\"lid\" parent=\"root\"]\n"
                                              "Name.value = \"Lid\"\n"
                                              "Measure.start = (0, 0, 0)\n"
                                              "Measure.end = (1, 0, 0)\n";

// A scene that places `prefabFile` (kMeasuredLidPrefab) and removes the measure of its lid on line 4.
static std::string SceneThatRemovesTheLidMeasure(const std::string& prefabFile)
{
    return "[scene name=\"S\" version=1]\n[resource id=\"p\" path=\"" + prefabFile +
           "\"]\n[prefab id=\"inst\" source=\"p\"]\n-lid/Measure\n";
}

// A prefab instance's line that removes an editor-only component reads in a game with no error and no record: the
// game read skips the component, so the line has nothing to remove. The editor read removes the component.
TEST(SceneIO, AGameReadsTheRemovalOfAnEditorOnlyComponentWithNoRecord)
{
    {
        ECS::World editorWorld;
        Scene::SceneDegradation report;
        ASSERT_EQ(LoadPrefabSceneError({{"measured_lid_editor.prefab", kMeasuredLidPrefab}}, "measured_lid_editor.scene",
                                       SceneThatRemovesTheLidMeasure("measured_lid_editor.prefab"), editorWorld,
                                       &report)
                      .message,
                  "");
        EXPECT_TRUE(report.skips.empty());
        const ECS::EntityHandle lid = FindByTag(editorWorld, "inst.lid");
        ASSERT_TRUE(lid.IsValid());
        EXPECT_FALSE(editorWorld.HasComponent<Components::MeasureComponent>(lid)) << "the editor read applies the line";
    }

    const GameSceneReads gameReads;
    ECS::World world;
    Scene::SceneDegradation report;
    ASSERT_EQ(LoadPrefabSceneError({{"measured_lid_game.prefab", kMeasuredLidPrefab}}, "measured_lid_game.scene",
                                   SceneThatRemovesTheLidMeasure("measured_lid_game.prefab"), world, &report)
                  .message,
              "");
    for (const Scene::SceneDegradation::Skip& skip : report.skips)
        ADD_FAILURE() << "line " << skip.line << ' ' << skip.entityId << ": " << skip.message;
    const ECS::EntityHandle lid = FindByTag(world, "inst.lid");
    ASSERT_TRUE(lid.IsValid());
    EXPECT_FALSE(world.HasComponent<Components::MeasureComponent>(lid));
}

namespace
{
// Keeps MarkupService alive for an editor read of Markup lines when no test above started one.
class ScopedMarkupService
{
  public:
    ScopedMarkupService() : m_Owns(!MarkupECS::MarkupService::IsInitialized())
    {
        if (m_Owns)
            MarkupECS::MarkupService::Initialize();
    }
    ~ScopedMarkupService()
    {
        if (m_Owns)
            MarkupECS::MarkupService::Shutdown();
    }
    ScopedMarkupService(const ScopedMarkupService&) = delete;
    ScopedMarkupService& operator=(const ScopedMarkupService&) = delete;

  private:
    bool m_Owns = false;
};

bool IsRegisteredEditorOnlyToken(std::string_view token)
{
    const Scene::ISceneComponentSchema* schema = Scene::SceneSchemaRegistry::Find(token);
    if (!schema)
        return false;
    const ECS::ComponentTypeId typeId = schema->GetOwnedComponentType();
    return typeId != 0 && ECS::ComponentFieldRegistry::IsComponentEditorOnly(typeId);
}

void ExpectNoUnresolved(ECS::World& world)
{
    for (const auto& [entity, components] : world.GetUnresolvedComponents().Map())
        for (const auto& component : components)
            ADD_FAILURE() << "unresolved component " << component.Name;
}

void ExpectNoSkipsOrUnresolved(ECS::World& world, const Scene::SceneDegradation& report)
{
    for (const Scene::SceneDegradation::Skip& skip : report.skips)
        ADD_FAILURE() << "line " << skip.line << ' ' << skip.entityId << ' ' << skip.component << '.' << skip.field
                      << ": " << skip.message;
    ExpectNoUnresolved(world);
}

void ExpectReportMatchesExported(const Scene::SceneDegradation& gameReport,
                                 const Scene::SceneDegradation& exportedReport)
{
    EXPECT_EQ(gameReport.skips.size(), exportedReport.skips.size());
    const std::size_t count = std::min(gameReport.skips.size(), exportedReport.skips.size());
    for (std::size_t i = 0; i < count; ++i)
    {
        SCOPED_TRACE(i);
        const Scene::SceneDegradation::Skip& gameSkip = gameReport.skips[i];
        const Scene::SceneDegradation::Skip& exportedSkip = exportedReport.skips[i];
        EXPECT_EQ(gameSkip.entityId, exportedSkip.entityId);
        EXPECT_EQ(gameSkip.component, exportedSkip.component);
        EXPECT_EQ(gameSkip.field, exportedSkip.field);
        EXPECT_EQ(gameSkip.message, exportedSkip.message);
        EXPECT_EQ(gameSkip.preserved, exportedSkip.preserved);
        EXPECT_EQ(gameSkip.kind, exportedSkip.kind);
        EXPECT_EQ(gameSkip.address, exportedSkip.address);
    }
}

void ExpectEntityMatchesExported(ECS::World& gameWorld, ECS::World& exportedWorld, const std::string& tag)
{
    SCOPED_TRACE(tag);
    const ECS::EntityHandle gameEntity = FindByTag(gameWorld, tag);
    const ECS::EntityHandle exportedEntity = FindByTag(exportedWorld, tag);
    ASSERT_TRUE(gameEntity.IsValid());
    ASSERT_TRUE(exportedEntity.IsValid());
    EXPECT_EQ(gameWorld.HasComponent<Components::Markup>(gameEntity),
              exportedWorld.HasComponent<Components::Markup>(exportedEntity));
    EXPECT_EQ(gameWorld.HasComponent<Components::MarkupVolume>(gameEntity),
              exportedWorld.HasComponent<Components::MarkupVolume>(exportedEntity));
    EXPECT_EQ(gameWorld.HasComponent<Components::SplineComponent>(gameEntity),
              exportedWorld.HasComponent<Components::SplineComponent>(exportedEntity));
    EXPECT_EQ(gameWorld.HasComponent<Components::Name>(gameEntity),
              exportedWorld.HasComponent<Components::Name>(exportedEntity));
    EXPECT_EQ(EntityName(gameWorld, gameEntity), EntityName(exportedWorld, exportedEntity));
    EXPECT_EQ(gameWorld.HasComponent<Components::Transform>(gameEntity),
              exportedWorld.HasComponent<Components::Transform>(exportedEntity));
    if (const auto* gameTransform = gameWorld.GetComponent<Components::Transform>(gameEntity))
    {
        const auto* exportedTransform = exportedWorld.GetComponent<Components::Transform>(exportedEntity);
        ASSERT_NE(exportedTransform, nullptr);
        EXPECT_DOUBLE_EQ(gameTransform->Position.X, exportedTransform->Position.X);
        EXPECT_DOUBLE_EQ(gameTransform->Position.Y, exportedTransform->Position.Y);
        EXPECT_DOUBLE_EQ(gameTransform->Position.Z, exportedTransform->Position.Z);
    }
}
} // namespace

// A game read of an unexported scene skips Markup-owned Name and Spline components on entities carrying
// Markup (matching StripEditorOnlyComponents), while keeping Transform and non-markup Name and Spline.
TEST(SceneIO, AGameReadSkipsMarkupOwnedNameAndSplineToMatchExport)
{
    Scene::EnsureBuiltInSchemasRegistered();
    const ScopedSplineService splines;

    const std::string authoredPrefab =
        "[prefab version=1]\n"
        "[entity id=\"root\"]\n"
        "Name.value = \"Area\"\n"
        "[entity id=\"marker\" parent=\"root\"]\n"
        "Markup.status = \"Proposed\"\n"
        "Name.value = \"Prefab Marker\"\n"
        "Spline.type = 0\n"
        "Spline.closed = true\n"
        "Spline.pointCount = 2\n"
        "Spline.point0.position = (0, 0, 0)\n"
        "Spline.point1.position = (2, 0, 0)\n"
        "Transform.position = (1, 2, 3)\n"
        "[entity id=\"e_77\" parent=\"root\"]\n"
        "Markup.status = \"Proposed\"\n"
        "Name.value = \"AutoId Prefab Marker\"\n"
        "Transform.position = (4, 5, 6)\n";

    auto makeScene = [](std::string_view prefabFile)
    {
        return "[scene name=\"MarkupGameRead\" version=1]\n"
               "[resource id=\"area\" path=\"" +
               std::string(prefabFile) +
               "\"]\n"
               "[entity id=\"lake\"]\n"
               "Markup.status = \"Proposed\"\n"
               "MarkupVolume.shape = Box\n"
               "Name.value = \"Lake Shore\"\n"
               "Spline.type = 0\n"
               "Spline.closed = true\n"
               "Spline.pointCount = 2\n"
               "Spline.point0.position = (0, 0, 0)\n"
               "Spline.point1.position = (4, 0, 0)\n"
               "Transform.position = (40, 0, 12)\n"
               "[entity id=\"e_42\"]\n"
               "Markup.status = \"Proposed\"\n"
               "Name.value = \"AutoId Note\"\n"
               "Transform.position = (3, 0, 4)\n"
               "[entity id=\"pond\"]\n"
               "markup.status = \"Proposed\"\n"
               "name.value = \"Pond\"\n"
               "spline.type = 0\n"
               "spline.pointCount = 2\n"
               "spline.point0.position = (0, 0, 0)\n"
               "spline.point1.position = (1, 0, 0)\n"
               "[entity id=\"road\"]\n"
               "Name.value = \"Road\"\n"
               "Spline.type = 0\n"
               "Spline.closed = false\n"
               "Spline.pointCount = 2\n"
               "Spline.point0.position = (0, 0, 0)\n"
               "Spline.point1.position = (10, 0, 0)\n"
               "[prefab id=\"inst\" source=\"area\"]\n";
    };

    // Control: an editor read of the scene keeps Markup, Name, Spline, and Transform.
    {
        const std::string editorOnlyScene =
            "[scene name=\"MarkupEditorControl\" version=1]\n"
            "[entity id=\"lake\"]\n"
            "Markup.status = \"Proposed\"\n"
            "MarkupVolume.shape = Box\n"
            "Name.value = \"Lake Shore\"\n"
            "Spline.type = 0\n"
            "Spline.closed = true\n"
            "Spline.pointCount = 2\n"
            "Spline.point0.position = (0, 0, 0)\n"
            "Spline.point1.position = (4, 0, 0)\n"
            "Transform.position = (40, 0, 12)\n"
            "[entity id=\"e_42\"]\n"
            "Markup.status = \"Proposed\"\n"
            "Name.value = \"AutoId Note\"\n"
            "Transform.position = (3, 0, 4)\n"
            "[entity id=\"pond\"]\n"
            "markup.status = \"Proposed\"\n"
            "name.value = \"Pond\"\n"
            "spline.type = 0\n"
            "spline.pointCount = 2\n"
            "spline.point0.position = (0, 0, 0)\n"
            "spline.point1.position = (1, 0, 0)\n"
            "[entity id=\"road\"]\n"
            "Name.value = \"Road\"\n"
            "Spline.type = 0\n"
            "Spline.closed = false\n"
            "Spline.pointCount = 2\n"
            "Spline.point0.position = (0, 0, 0)\n"
            "Spline.point1.position = (10, 0, 0)\n";
        const ScopedMarkupService markupService;
        ECS::World editorWorld;
        Scene::SceneDegradation editorReport;
        ASSERT_EQ(LoadPrefabSceneError({}, "markup_read_editor.scene", editorOnlyScene, editorWorld, &editorReport)
                      .message,
                  "");
        ExpectNoSkipsOrUnresolved(editorWorld, editorReport);
        const ECS::EntityHandle lake = FindByTag(editorWorld, "lake");
        ASSERT_TRUE(lake.IsValid());
        EXPECT_TRUE(editorWorld.HasComponent<Components::Markup>(lake));
        EXPECT_TRUE(editorWorld.HasComponent<Components::MarkupVolume>(lake));
        EXPECT_TRUE(editorWorld.HasComponent<Components::SplineComponent>(lake));
        EXPECT_EQ(EntityName(editorWorld, lake), "Lake Shore");
        const ECS::EntityHandle pond = FindByTag(editorWorld, "pond");
        ASSERT_TRUE(pond.IsValid());
        EXPECT_TRUE(editorWorld.HasComponent<Components::Markup>(pond));
        EXPECT_TRUE(editorWorld.HasComponent<Components::SplineComponent>(pond));
        EXPECT_EQ(EntityName(editorWorld, pond), "Pond");
        const ECS::EntityHandle road = FindByTag(editorWorld, "road");
        ASSERT_TRUE(road.IsValid());
        EXPECT_EQ(EntityName(editorWorld, road), "Road");
        EXPECT_TRUE(editorWorld.HasComponent<Components::SplineComponent>(road));
    }

    const GameSceneReads gameReads;

    ECS::World gameWorld;
    Scene::SceneDegradation gameReport;
    ASSERT_EQ(LoadPrefabSceneError({{"markup_read_game.prefab", authoredPrefab}}, "markup_read_game.scene",
                                   makeScene("markup_read_game.prefab"), gameWorld, &gameReport)
                  .message,
              "");
    ExpectNoSkipsOrUnresolved(gameWorld, gameReport);

    const std::string exportedPrefab =
        SceneAssetParser::StripEditorOnlyComponents(authoredPrefab, &IsRegisteredEditorOnlyToken);
    const std::string exportedScene = SceneAssetParser::StripEditorOnlyComponents(
        makeScene("markup_read_exported.prefab"), &IsRegisteredEditorOnlyToken);

    ECS::World exportedWorld;
    Scene::SceneDegradation exportedReport;
    ASSERT_EQ(LoadPrefabSceneError({{"markup_read_exported.prefab", exportedPrefab}}, "markup_read_exported.scene",
                                   exportedScene, exportedWorld, &exportedReport)
                  .message,
              "");
    ExpectNoSkipsOrUnresolved(exportedWorld, exportedReport);

    for (const char* tag : {"lake", "e_42", "pond", "road", "inst", "inst.marker", "inst.e_77"})
        ExpectEntityMatchesExported(gameWorld, exportedWorld, tag);

    const ECS::EntityHandle lake = FindByTag(gameWorld, "lake");
    EXPECT_FALSE(gameWorld.HasComponent<Components::Markup>(lake));
    EXPECT_FALSE(gameWorld.HasComponent<Components::MarkupVolume>(lake));
    EXPECT_FALSE(gameWorld.HasComponent<Components::SplineComponent>(lake));
    EXPECT_EQ(EntityName(gameWorld, lake), "lake");
    ASSERT_NE(gameWorld.GetComponent<Components::Transform>(lake), nullptr);
    EXPECT_DOUBLE_EQ(gameWorld.GetComponent<Components::Transform>(lake)->Position.X, 40.0);
    EXPECT_DOUBLE_EQ(gameWorld.GetComponent<Components::Transform>(lake)->Position.Z, 12.0);

    const ECS::EntityHandle autoId = FindByTag(gameWorld, "e_42");
    EXPECT_FALSE(gameWorld.HasComponent<Components::Markup>(autoId));
    EXPECT_FALSE(gameWorld.HasComponent<Components::Name>(autoId));

    const ECS::EntityHandle pond = FindByTag(gameWorld, "pond");
    EXPECT_FALSE(gameWorld.HasComponent<Components::Markup>(pond));
    EXPECT_FALSE(gameWorld.HasComponent<Components::SplineComponent>(pond));
    EXPECT_EQ(EntityName(gameWorld, pond), "pond");

    const ECS::EntityHandle road = FindByTag(gameWorld, "road");
    EXPECT_EQ(EntityName(gameWorld, road), "Road");
    EXPECT_TRUE(gameWorld.HasComponent<Components::SplineComponent>(road));

    const ECS::EntityHandle marker = FindByTag(gameWorld, "inst.marker");
    EXPECT_FALSE(gameWorld.HasComponent<Components::Markup>(marker));
    EXPECT_FALSE(gameWorld.HasComponent<Components::SplineComponent>(marker));
    EXPECT_EQ(EntityName(gameWorld, marker), "marker");

    const ECS::EntityHandle prefabAutoId = FindByTag(gameWorld, "inst.e_77");
    EXPECT_FALSE(gameWorld.HasComponent<Components::Markup>(prefabAutoId));
    EXPECT_FALSE(gameWorld.HasComponent<Components::Name>(prefabAutoId));
}

static std::string MakeMarkupOverrideScene(std::string_view prefabFile)
{
    return "[scene name=\"MarkupOverride\" version=1]\n"
           "[resource id=\"p\" path=\"" +
           std::string(prefabFile) +
           "\"]\n"
           "[prefab id=\"inst\" source=\"p\"]\n"
           "+blank/Markup\n"
           "blank/Markup.status = \"Proposed\"\n"
           "blank/Name.value = \"Blank Note\"\n"
           "+blank/Spline\n"
           "blank/Spline.type = 0\n"
           "blank/Spline.pointCount = 2\n"
           "blank/Spline.point0.position = (0, 0, 0)\n"
           "blank/Spline.point1.position = (3, 0, 0)\n"
           "+named/Markup\n"
           "named/Markup.status = \"Proposed\"\n"
           "named/Name.value = \"Named Note\"\n"
           "named/Spline.closed = true\n"
           "road/Name.value = \"Overridden Road\"\n"
           "road/Spline.closed = true\n"
           "Name.value = \"Root Override\"\n";
}

static std::string MakeNestedMarkupPrefab(std::string_view baseFile)
{
    return "[prefab version=1]\n"
           "[resource id=\"base\" path=\"" +
           std::string(baseFile) +
           "\"]\n"
           "[entity id=\"root\"]\n"
           "Name.value = \"Nested Parent\"\n"
           "[prefab id=\"child\" parent=\"root\" source=\"base\"]\n";
}

static std::string MakeVariantMarkupPrefab(std::string_view baseFile)
{
    return "[prefab version=1]\n"
           "[resource id=\"base\" path=\"" +
           std::string(baseFile) +
           "\"]\n"
           "[prefab id=\"root\" source=\"base\"]\n"
           "road/Name.value = \"Variant Base Road\"\n";
}

static std::string MakeMarkupRemovalScene(std::string_view baseFile, std::string_view nestedFile,
                                          std::string_view variantFile)
{
    return "[scene name=\"MarkupPrefabRemoval\" version=1]\n"
           "[resource id=\"p\" path=\"" +
           std::string(baseFile) +
           "\"]\n"
           "[resource id=\"nested\" path=\"" +
           std::string(nestedFile) +
           "\"]\n"
           "[resource id=\"variant\" path=\"" +
           std::string(variantFile) +
           "\"]\n"
           "[prefab id=\"inst\" source=\"p\"]\n"
           "-note/Spline\n"
           "note/Name.value = \"Overridden Note\"\n"
           "road/Name.value = \"Sibling Road\"\n"
           "[prefab id=\"added\" source=\"p\"]\n"
           "+note/Spline\n"
           "note/Spline.type = 0\n"
           "note/Spline.pointCount = 2\n"
           "note/Spline.point0.position = (0, 0, 0)\n"
           "note/Spline.point1.position = (3, 0, 0)\n"
           "[prefab id=\"bare_added\" source=\"p\"]\n"
           "+note/Spline\n"
           "[prefab id=\"local_markup\" source=\"p\"]\n"
           "note/Markup.status = \"Approved\"\n"
           "-note/Spline\n"
           "note/Name.value = \"Section Markup Note\"\n"
           "+road/Spline\n"
           "[prefab id=\"unmarked\" source=\"p\"]\n"
           "-note/Markup\n"
           "-note/Spline\n"
           "note/Name.value = \"Now Real\"\n"
           "[prefab id=\"nest\" source=\"nested\"]\n"
           "-child.note/Spline\n"
           "child.note/Name.value = \"Nested Note\"\n"
           "child.road/Name.value = \"Nested Road\"\n"
           "[prefab id=\"var\" source=\"variant\"]\n"
           "-note/Spline\n"
           "note/Name.value = \"Variant Note\"\n"
           "road/Name.value = \"Variant Road\"\n";
}

// A game read skips markup-owned prefab overrides only where that same [prefab] section adds or
// sets Markup at that address (matching StripEditorOnlyComponents's file-local rule), without
// affecting non-markup siblings or overrides in sections that do not carry Markup for the address.
TEST(SceneIO, AGameReadSkipsMarkupOwnedPrefabOverridesWithoutAffectingSiblings)
{
    Scene::EnsureBuiltInSchemasRegistered();
    const ScopedSplineService splines;

    const std::string cleanPrefab =
        "[prefab version=1]\n"
        "[entity id=\"root\"]\n"
        "Name.value = \"Area\"\n"
        "[entity id=\"blank\" parent=\"root\"]\n"
        "Transform.position = (2, 0, 0)\n"
        "[entity id=\"named\" parent=\"root\"]\n"
        "Name.value = \"Base Named\"\n"
        "Spline.type = 0\n"
        "Spline.closed = false\n"
        "Spline.pointCount = 2\n"
        "Spline.point0.position = (0, 0, 0)\n"
        "Spline.point1.position = (2, 0, 0)\n"
        "[entity id=\"road\" parent=\"root\"]\n"
        "Name.value = \"Original Road\"\n"
        "Spline.type = 0\n"
        "Spline.closed = false\n"
        "Spline.pointCount = 2\n"
        "Spline.point0.position = (0, 0, 0)\n"
        "Spline.point1.position = (5, 0, 0)\n";

    // Control: an editor read applies all overrides normally.
    {
        const ScopedMarkupService markupService;
        ECS::World editorWorld;
        Scene::SceneDegradation editorReport;
        ASSERT_EQ(LoadPrefabSceneError({{"markup_ovr_editor.prefab", cleanPrefab}}, "markup_ovr_editor.scene",
                                       MakeMarkupOverrideScene("markup_ovr_editor.prefab"), editorWorld, &editorReport)
                      .message,
                  "");
        ExpectNoSkipsOrUnresolved(editorWorld, editorReport);
        const ECS::EntityHandle blank = FindByTag(editorWorld, "inst.blank");
        ASSERT_TRUE(blank.IsValid());
        EXPECT_TRUE(editorWorld.HasComponent<Components::Markup>(blank));
        EXPECT_TRUE(editorWorld.HasComponent<Components::SplineComponent>(blank));
        EXPECT_EQ(EntityName(editorWorld, blank), "Blank Note");
        const ECS::EntityHandle named = FindByTag(editorWorld, "inst.named");
        ASSERT_TRUE(named.IsValid());
        EXPECT_TRUE(editorWorld.HasComponent<Components::Markup>(named));
        EXPECT_EQ(EntityName(editorWorld, named), "Named Note");
        const ECS::EntityHandle road = FindByTag(editorWorld, "inst.road");
        ASSERT_TRUE(road.IsValid());
        EXPECT_EQ(EntityName(editorWorld, road), "Overridden Road");
        EXPECT_TRUE(editorWorld.HasComponent<Components::SplineComponent>(road));
        EXPECT_EQ(EntityName(editorWorld, FindByTag(editorWorld, "inst")), "Root Override");
    }

    const GameSceneReads gameReads;

    ECS::World gameWorld;
    Scene::SceneDegradation gameReport;
    ASSERT_EQ(LoadPrefabSceneError({{"markup_ovr_game.prefab", cleanPrefab}}, "markup_ovr_game.scene",
                                   MakeMarkupOverrideScene("markup_ovr_game.prefab"), gameWorld, &gameReport)
                  .message,
              "");
    ExpectNoSkipsOrUnresolved(gameWorld, gameReport);

    const std::string exportedPrefab =
        SceneAssetParser::StripEditorOnlyComponents(cleanPrefab, &IsRegisteredEditorOnlyToken);
    const std::string exportedScene = SceneAssetParser::StripEditorOnlyComponents(
        MakeMarkupOverrideScene("markup_ovr_exported.prefab"), &IsRegisteredEditorOnlyToken);

    ECS::World exportedWorld;
    Scene::SceneDegradation exportedReport;
    ASSERT_EQ(LoadPrefabSceneError({{"markup_ovr_exported.prefab", exportedPrefab}}, "markup_ovr_exported.scene",
                                   exportedScene, exportedWorld, &exportedReport)
                  .message,
              "");
    ExpectNoSkipsOrUnresolved(exportedWorld, exportedReport);

    for (const char* tag : {"inst", "inst.blank", "inst.named", "inst.road"})
        ExpectEntityMatchesExported(gameWorld, exportedWorld, tag);

    const ECS::EntityHandle blank = FindByTag(gameWorld, "inst.blank");
    ASSERT_TRUE(blank.IsValid());
    EXPECT_FALSE(gameWorld.HasComponent<Components::Markup>(blank));
    EXPECT_FALSE(gameWorld.HasComponent<Components::SplineComponent>(blank));
    EXPECT_EQ(EntityName(gameWorld, blank), "blank");

    // Member with base Name/Spline in the clean prefab keeps its base Name/Spline while skipping
    // the scene's markup-owned overrides, matching the exported read.
    const ECS::EntityHandle named = FindByTag(gameWorld, "inst.named");
    ASSERT_TRUE(named.IsValid());
    EXPECT_FALSE(gameWorld.HasComponent<Components::Markup>(named));
    EXPECT_EQ(EntityName(gameWorld, named), "Base Named");
    ASSERT_TRUE(gameWorld.HasComponent<Components::SplineComponent>(named));
    const auto* namedSpline = gameWorld.GetComponent<Components::SplineComponent>(named);
    const SplineECS::SplineHandle namedHandle(namedSpline->SplineDataIndex, namedSpline->SplineDataGeneration);
    ASSERT_NE(SplineECS::SplineService::Get().GetSplineData(namedHandle), nullptr);
    EXPECT_FALSE(SplineECS::SplineService::Get().GetSplineData(namedHandle)->Closed);

    const ECS::EntityHandle road = FindByTag(gameWorld, "inst.road");
    ASSERT_TRUE(road.IsValid());
    EXPECT_EQ(EntityName(gameWorld, road), "Overridden Road");
    ASSERT_TRUE(gameWorld.HasComponent<Components::SplineComponent>(road));
    const auto* roadSpline = gameWorld.GetComponent<Components::SplineComponent>(road);
    const SplineECS::SplineHandle roadHandle(roadSpline->SplineDataIndex, roadSpline->SplineDataGeneration);
    ASSERT_NE(SplineECS::SplineService::Get().GetSplineData(roadHandle), nullptr);
    EXPECT_TRUE(SplineECS::SplineService::Get().GetSplineData(roadHandle)->Closed);
    EXPECT_EQ(EntityName(gameWorld, FindByTag(gameWorld, "inst")), "Root Override");

    // Each file is read with the export's file-local rule: a [prefab] section skips Name and Spline
    // lines (-, + and fields) only at an address where that same section adds or sets Markup. The
    // development read matches the exported read for nested prefabs, variants, +Spline and -Spline.
    const std::string markupPrefab =
        "[prefab version=1]\n"
        "[entity id=\"root\"]\n"
        "Name.value = \"Area\"\n"
        "[entity id=\"note\" parent=\"root\"]\n"
        "Markup.status = \"Proposed\"\n"
        "Name.value = \"Original Note\"\n"
        "Spline.type = 0\n"
        "Spline.closed = true\n"
        "Spline.pointCount = 2\n"
        "Spline.point0.position = (0, 0, 0)\n"
        "Spline.point1.position = (1, 0, 0)\n"
        "Transform.position = (1, 0, 0)\n"
        "[entity id=\"road\" parent=\"root\"]\n"
        "Name.value = \"Original Road\"\n";

    ECS::World removalWorld;
    Scene::SceneDegradation removalReport;
    ASSERT_EQ(LoadPrefabSceneError({{"markup_rem_game.prefab", markupPrefab},
                                    {"markup_nested_game.prefab", MakeNestedMarkupPrefab("markup_rem_game.prefab")},
                                    {"markup_variant_game.prefab", MakeVariantMarkupPrefab("markup_rem_game.prefab")}},
                                   "markup_rem_game.scene",
                                   MakeMarkupRemovalScene("markup_rem_game.prefab", "markup_nested_game.prefab",
                                                          "markup_variant_game.prefab"),
                                   removalWorld, &removalReport)
                  .message,
              "");
    ExpectNoUnresolved(removalWorld);

    const std::string exportedMarkupPrefab =
        SceneAssetParser::StripEditorOnlyComponents(markupPrefab, &IsRegisteredEditorOnlyToken);
    const std::string exportedNestedPrefab = SceneAssetParser::StripEditorOnlyComponents(
        MakeNestedMarkupPrefab("markup_rem_exported.prefab"), &IsRegisteredEditorOnlyToken);
    const std::string exportedVariantPrefab = SceneAssetParser::StripEditorOnlyComponents(
        MakeVariantMarkupPrefab("markup_rem_exported.prefab"), &IsRegisteredEditorOnlyToken);
    const std::string exportedRemovalScene = SceneAssetParser::StripEditorOnlyComponents(
        MakeMarkupRemovalScene("markup_rem_exported.prefab", "markup_nested_exported.prefab",
                               "markup_variant_exported.prefab"),
        &IsRegisteredEditorOnlyToken);

    ECS::World exportedRemovalWorld;
    Scene::SceneDegradation exportedRemovalReport;
    ASSERT_EQ(LoadPrefabSceneError({{"markup_rem_exported.prefab", exportedMarkupPrefab},
                                    {"markup_nested_exported.prefab", exportedNestedPrefab},
                                    {"markup_variant_exported.prefab", exportedVariantPrefab}},
                                   "markup_rem_exported.scene", exportedRemovalScene, exportedRemovalWorld,
                                   &exportedRemovalReport)
                  .message,
              "");
    ExpectNoUnresolved(exportedRemovalWorld);

    ExpectReportMatchesExported(removalReport, exportedRemovalReport);
    EXPECT_EQ(removalReport.skips.size(), 4u);
    if (removalReport.skips.size() == 4u)
    {
        EXPECT_EQ(removalReport.skips[0].entityId, "inst.note");
        EXPECT_EQ(removalReport.skips[0].component, "Spline");
        EXPECT_EQ(removalReport.skips[1].entityId, "unmarked.note");
        EXPECT_EQ(removalReport.skips[1].component, "Spline");
        EXPECT_EQ(removalReport.skips[2].entityId, "nest.child.note");
        EXPECT_EQ(removalReport.skips[2].component, "Spline");
        EXPECT_EQ(removalReport.skips[3].entityId, "var.note");
        EXPECT_EQ(removalReport.skips[3].component, "Spline");
    }

    for (const char* tag :
         {"inst.note", "inst.road", "added.note", "bare_added.note", "local_markup.note", "local_markup.road",
          "unmarked.note", "nest.child.note", "nest.child.road", "var.note", "var.road"})
        ExpectEntityMatchesExported(removalWorld, exportedRemovalWorld, tag);

    const ECS::EntityHandle note = FindByTag(removalWorld, "inst.note");
    ASSERT_TRUE(note.IsValid());
    EXPECT_FALSE(removalWorld.HasComponent<Components::Markup>(note));
    EXPECT_FALSE(removalWorld.HasComponent<Components::SplineComponent>(note));
    EXPECT_EQ(EntityName(removalWorld, note), "Overridden Note");
    EXPECT_EQ(EntityName(removalWorld, FindByTag(removalWorld, "inst.road")), "Sibling Road");

    const ECS::EntityHandle addedNote = FindByTag(removalWorld, "added.note");
    ASSERT_TRUE(addedNote.IsValid());
    EXPECT_FALSE(removalWorld.HasComponent<Components::Markup>(addedNote));
    EXPECT_TRUE(removalWorld.HasComponent<Components::SplineComponent>(addedNote));
    EXPECT_EQ(EntityName(removalWorld, addedNote), "note");

    const ECS::EntityHandle bareAddedNote = FindByTag(removalWorld, "bare_added.note");
    ASSERT_TRUE(bareAddedNote.IsValid());
    EXPECT_FALSE(removalWorld.HasComponent<Components::Markup>(bareAddedNote));
    EXPECT_TRUE(removalWorld.HasComponent<Components::SplineComponent>(bareAddedNote));
    EXPECT_EQ(EntityName(removalWorld, bareAddedNote), "note");

    const ECS::EntityHandle localMarkupNote = FindByTag(removalWorld, "local_markup.note");
    ASSERT_TRUE(localMarkupNote.IsValid());
    EXPECT_FALSE(removalWorld.HasComponent<Components::Markup>(localMarkupNote));
    EXPECT_FALSE(removalWorld.HasComponent<Components::SplineComponent>(localMarkupNote));
    EXPECT_EQ(EntityName(removalWorld, localMarkupNote), "note");
    EXPECT_TRUE(removalWorld.HasComponent<Components::SplineComponent>(FindByTag(removalWorld, "local_markup.road")));

    const ECS::EntityHandle unmarkedNote = FindByTag(removalWorld, "unmarked.note");
    ASSERT_TRUE(unmarkedNote.IsValid());
    EXPECT_FALSE(removalWorld.HasComponent<Components::Markup>(unmarkedNote));
    EXPECT_FALSE(removalWorld.HasComponent<Components::SplineComponent>(unmarkedNote));
    EXPECT_EQ(EntityName(removalWorld, unmarkedNote), "Now Real");

    const ECS::EntityHandle nestedNote = FindByTag(removalWorld, "nest.child.note");
    ASSERT_TRUE(nestedNote.IsValid());
    EXPECT_FALSE(removalWorld.HasComponent<Components::Markup>(nestedNote));
    EXPECT_FALSE(removalWorld.HasComponent<Components::SplineComponent>(nestedNote));
    EXPECT_EQ(EntityName(removalWorld, nestedNote), "Nested Note");
    EXPECT_EQ(EntityName(removalWorld, FindByTag(removalWorld, "nest.child.road")), "Nested Road");

    const ECS::EntityHandle variantNote = FindByTag(removalWorld, "var.note");
    ASSERT_TRUE(variantNote.IsValid());
    EXPECT_FALSE(removalWorld.HasComponent<Components::Markup>(variantNote));
    EXPECT_FALSE(removalWorld.HasComponent<Components::SplineComponent>(variantNote));
    EXPECT_EQ(EntityName(removalWorld, variantNote), "Variant Note");
    EXPECT_EQ(EntityName(removalWorld, FindByTag(removalWorld, "var.road")), "Variant Road");
}

// Design driven fields 3e: no committed scene or prefab holds a line of a field that another component drives, such
// as the rotation and the color of a sun that a Sky Environment drives. A save leaves such a line out, so a file that
// held one would change at its first save with no edit.
TEST(SceneIO, CommittedScenesHoldNoLineOfAFieldThatAnotherComponentDrives)
{
    Scene::EnsureTerrainSceneSchemasRegistered();
    const ScopedSplineService splines;
    const std::filesystem::path repo(GE_REPO_SOURCE_DIR);
    int drivenFields = 0;
    for (const std::filesystem::path& file : CommittedScenesAndPrefabs(repo))
    {
        const auto relative = file.lexically_relative(repo).generic_string();
        ECS::World world;
        const Scene::SceneInstantiateResult readResult = ReadCommittedScene(world, file, repo);
        if (!readResult)
        {
            ADD_FAILURE() << relative << ": " << readResult.Error->message;
            continue;
        }
        Scene::DrivenFieldList list;
        Scene::CollectDrivenFields(world, list);
        std::ifstream stream(file, std::ios::binary);
        const std::string text((std::istreambuf_iterator<char>(stream)), std::istreambuf_iterator<char>());
        for (const Scene::DrivenFieldList::Entry& entry : list.Entries)
        {
            const auto* tag = world.GetComponent<Components::SceneEntityTag>(entry.Target);
            const std::string_view token = Scene::SceneSchemaRegistry::SchemaTokenForComponentType(entry.TargetType);
            if (!tag || token.empty())
                continue;
            ++drivenFields;
            const std::string key = std::string(token) + "." + entry.Property;
            EXPECT_FALSE(EntityBlockHoldsKey(text, tag->View(), key))
                << relative << ": the entity " << tag->View() << " holds " << key << ", which another component sets "
                << "each frame. Delete the line.";
        }
    }
    ::testing::Test::RecordProperty("DrivenFields", drivenFields);
    EXPECT_GT(drivenFields, 0) << "no committed scene holds a driven field, so the test checks nothing";
}

// The tiled-stream fixture (Engine/Tests/Fixtures/TerrainTiledStream, made by its generate_fixture.py):
// one 8192 m terrain at 1 sample a meter, which streams as 8 x 8 tiles, and one copy of the 32 modifier
// volumes of ComposedIsland-mintgate.scene on each of the 13 tiles the camera path crosses.
TEST(SceneIO, TiledStreamFixtureHasEightByEightTilesAndModifiersOnEveryPathTile)
{
    const auto scenePath =
        ResolveStagedFixturePath("Engine/Tests/Fixtures/TerrainTiledStream/Assets/Scenes/TiledStream.scene");
    ASSERT_TRUE(std::filesystem::exists(scenePath)) << scenePath.string();
    Scene::EnsureTerrainSceneSchemasRegistered();
    const ScopedSplineService splines;

    ECS::World world;
    Scene::SceneReadOptions opts;
    opts.AssetRootOverride = scenePath.parent_path().parent_path();
    const Scene::SceneInstantiateResult readResult = Scene::ReadSceneInto(world, scenePath, opts);
    ASSERT_TRUE(readResult) << readResult.Error->message;

    const auto* terrain = world.GetComponent<Components::Terrain>(FindByTag(world, "terrain"));
    ASSERT_NE(terrain, nullptr);
    const TerrainECS::TerrainSizingPlan plan =
        TerrainECS::DeriveTerrainSizingPlan(terrain->SizeX, terrain->SizeZ, terrain->SamplesPerMeter);
    constexpr uint32 kTilesPerAxis = 8;
    EXPECT_EQ(plan.TilesPerAxisX, kTilesPerAxis);
    EXPECT_EQ(plan.TilesPerAxisZ, kTilesPerAxis);

    // A local volume belongs to the tile under its entity position: the copies are moved by their
    // tile's centre, and a spline's points are local to that position.
    uint32 globalVolumes = 0;
    std::vector<Mathematics::WorldPosition> localVolumePositions;
    world.Query<ECS::Read<Components::TerrainModifierVolume>, ECS::Read<Components::Transform>>().Each(
        [&globalVolumes, &localVolumePositions](const Components::TerrainModifierVolume& volume,
                                                const Components::Transform& transform)
        {
            if (volume.Shape == Components::TerrainVolumeShape::Global)
                ++globalVolumes;
            else
                localVolumePositions.push_back(transform.GetPosition());
        });
    EXPECT_EQ(globalVolumes, 2u) << "the Generated noise and the surface rules";

    uint32 volumesPerTile[kTilesPerAxis][kTilesPerAxis] = {};
    for (const Mathematics::WorldPosition& position : localVolumePositions)
    {
        const double tileX = std::floor((position.X + terrain->SizeX * 0.5) / plan.TileWorldSize);
        const double tileZ = std::floor((position.Z + terrain->SizeZ * 0.5) / plan.TileWorldSize);
        ASSERT_TRUE(tileX >= 0.0 && tileX < kTilesPerAxis && tileZ >= 0.0 && tileZ < kTilesPerAxis)
            << "a modifier volume outside the terrain at (" << position.X << ", " << position.Z << ')';
        ++volumesPerTile[static_cast<uint32>(tileZ)][static_cast<uint32>(tileX)];
    }

    constexpr uint32 kPathTiles = 13;
    constexpr uint32 kModifiersPerTile = 32;
    uint32 tilesWithModifiers = 0;
    for (uint32 tileZ = 0; tileZ < kTilesPerAxis; ++tileZ)
    {
        for (uint32 tileX = 0; tileX < kTilesPerAxis; ++tileX)
        {
            if (volumesPerTile[tileZ][tileX] == 0)
                continue;
            ++tilesWithModifiers;
            EXPECT_EQ(volumesPerTile[tileZ][tileX], kModifiersPerTile) << "tile " << tileX << ',' << tileZ;
        }
    }
    EXPECT_EQ(tilesWithModifiers, kPathTiles);
}

namespace
{
// True when the probe accepts a camera at `point`, by the rule of ReflectionProbeSystem::Update: with box
// projection the point is inside the unit box under the transform; without it, inside the ellipsoid that
// the box bounds.
bool ProbeVolumeHolds(const Components::ReflectionProbe& probe, const Components::Transform& transform,
                      const Mathematics::WorldPosition& point)
{
    const Mathematics::Vector3 scale = transform.GetScale();
    const Mathematics::Vector3 local = transform.GetRotation().Conjugated().Rotate(point - transform.GetPosition());
    const float32 nx = local.x / (scale.x * 0.5f);
    const float32 ny = local.y / (scale.y * 0.5f);
    const float32 nz = local.z / (scale.z * 0.5f);
    if (probe.BoxProjection)
        return std::abs(nx) <= 1.0f && std::abs(ny) <= 1.0f && std::abs(nz) <= 1.0f;
    return nx * nx + ny * ny + nz * nz <= 1.0f;
}

// The regular file that `relative` names under `root`, when the disk spells each name as `relative` does: a name in
// another letter case is not found, as on a case-sensitive file system, also where the file system ignores case.
std::filesystem::path FindFileSpelledExactly(const std::filesystem::path& root, const std::filesystem::path& relative)
{
    const std::filesystem::path file = FileSystem::PathAsOnDisk(root / relative);
    std::error_code error;
    const bool spelledSo = file.lexically_relative(FileSystem::PathAsOnDisk(root)) == relative;
    return spelledSo && std::filesystem::is_regular_file(file, error) ? file : std::filesystem::path{};
}

// Adds each path that `file` names, as the export's dependency walk reads it, with `file` beside it.
void AddPathsNamedBy(std::vector<std::pair<std::string, std::filesystem::path>>& named,
                     const std::filesystem::path& file, AssetType type)
{
    AssetMetadata md{};
    md.Guid = GUID::Derive(GUID::Null(), PathToUtf8(file));
    md.Type = type;
    md.Path = file;
    md.Name = PathToUtf8(file.stem());
    md.Extension = PathToUtf8(file.extension());
    for (std::string& path : AssetDependencyExtractor::ExtractDependencies(md).DependencyPaths)
        named.emplace_back(std::move(path), file);
}
} // namespace

// The handle frame bench (Engine/Tests/Fixtures/HandleFrameBench, made by its generate_fixture.py) holds what
// its timing pose reads: buoyant bodies for the buoyancy queries, the water interaction map and the
// extraction's movers, animated skinned models for the always-refresh set, emitters for the particle caches,
// and a probe that accepts the camera of the pose `harbor/dock`. A count that drops makes the pose read less.
TEST(SceneIO, HandleFrameBenchHoldsTheContentItsPoseReads)
{
    constexpr uint32 kCrates = 1024;
    constexpr uint32 kFoxes = 256;
    constexpr uint32 kEmitters = 256;
    constexpr uint32 kOceans = 1;
    constexpr uint32 kProbesHoldingCamera = 1;

    const auto scenePath =
        ResolveStagedFixturePath("Engine/Tests/Fixtures/HandleFrameBench/Assets/Scenes/HandleFrame.scene");
    ASSERT_TRUE(std::filesystem::exists(scenePath)) << scenePath.string();

    // The resolver gives the Fox model a GUID only because its file is in the fixture.
    const std::filesystem::path assetRoot = scenePath.parent_path().parent_path();
    FakeAssetResolver resolver;
    resolver.SetRoot(assetRoot);
    resolver.SetMintRequiresFileOnDisk(true);
    ECS::World world;
    Scene::SceneReadOptions opts;
    opts.AssetResolver = &resolver;
    opts.AssetRootOverride = assetRoot;
    const Scene::SceneInstantiateResult readResult = Scene::ReadSceneInto(world, scenePath, opts);
    ASSERT_TRUE(readResult) << readResult.Error->message;

    uint32 buoyantBodies = 0;
    world.Query<ECS::Read<Components::OceanBuoyancy>, ECS::Read<Components::PhysicsBody>,
                ECS::Read<Components::BoxColliderShape>>()
        .Each(
            [&buoyantBodies](const Components::OceanBuoyancy&, const Components::PhysicsBody& body,
                             const Components::BoxColliderShape&)
            {
                if (body.motionType == Physics::MotionType::Dynamic && !body.allowSleep)
                    ++buoyantBodies;
            });
    EXPECT_EQ(buoyantBodies, kCrates) << "awake dynamic bodies with buoyancy and a box collider";

    uint32 waterInteractions = 0;
    world.Query<ECS::Read<Components::OceanWaterInteraction>, ECS::Read<Components::OceanBuoyancy>>().Each(
        [&waterInteractions](const Components::OceanWaterInteraction&, const Components::OceanBuoyancy&)
        { ++waterInteractions; });
    EXPECT_EQ(waterInteractions, kCrates) << "crates that keep an entry in the water interaction map";

    uint32 playingAnimators = 0;
    uint32 animatedModels = 0;
    world.Query<ECS::Read<Components::Animator>, ECS::Read<Components::MeshRenderer>>().Each(
        [&playingAnimators, &animatedModels](const Components::Animator& animator, const Components::MeshRenderer& renderer)
        {
            if (!animator.active || animator.AssignedAnimation().empty())
                return;
            ++playingAnimators;
            if (!renderer.modelAssetGuid.ToGuid().IsNull())
                ++animatedModels;
        });
    EXPECT_EQ(playingAnimators, kFoxes) << "animators that play a clip";
    EXPECT_EQ(animatedModels, kFoxes) << "of those, renderers with a model";

    uint32 emitters = 0;
    world.Query<ECS::Read<Components::ParticleEmitter3D>>().Each([&emitters](const Components::ParticleEmitter3D&)
                                                                  { ++emitters; });
    EXPECT_EQ(emitters, kEmitters);

    uint32 oceans = 0;
    world.Query<ECS::Read<Components::OceanSurface>>().Each([&oceans](const Components::OceanSurface&) { ++oceans; });
    EXPECT_EQ(oceans, kOceans);

    std::ifstream posesFile(assetRoot.parent_path() / "Poses.json");
    const nlohmann::json poses = nlohmann::json::parse(posesFile, nullptr, /*allow_exceptions=*/false);
    const nlohmann::json position = poses.value(nlohmann::json::json_pointer("/layouts/harbor/poses/dock/position"),
                                                nlohmann::json::array());
    ASSERT_EQ(position.size(), 3u) << "Poses.json holds no position for harbor/dock";
    const Mathematics::WorldPosition camera{position[0].get<double>(), position[1].get<double>(),
                                            position[2].get<double>()};
    uint32 probesHoldingCamera = 0;
    world.Query<ECS::Read<Components::ReflectionProbe>, ECS::Read<Components::Transform>>().Each(
        [&camera, &probesHoldingCamera](const Components::ReflectionProbe& probe, const Components::Transform& transform)
        {
            if (ProbeVolumeHolds(probe, transform, camera))
                ++probesHoldingCamera;
        });
    EXPECT_EQ(probesHoldingCamera, kProbesHoldingCamera);
}

// Every path that the handle frame bench's scene, each prefab it instantiates and each material names, as the
// export's dependency walk reads them, is a file of the fixture spelled in its letter case on disk. A name that
// only a file system which ignores case finds loads on macOS and Windows and is missing on Linux.
TEST(SceneIO, HandleFrameBenchNamesOnlyFilesItHoldsInTheirLetterCase)
{
    // The scene names 2 textures, a material and its 4 prefabs; the prefabs name 2 materials and the Fox model.
    constexpr size_t kNamedPaths = 10;

    const auto fixtureRoot = ResolveStagedFixturePath("Engine/Tests/Fixtures/HandleFrameBench");
    const std::filesystem::path assetRoot = fixtureRoot / "Assets";
    const std::string startupScene = LoadGameConfig(fixtureRoot / "game.config").startupScene;
    const std::filesystem::path scenePath = FindFileSpelledExactly(assetRoot, PathFromUtf8(startupScene));
    ASSERT_FALSE(scenePath.empty()) << "game.config names \"" << startupScene << "\", no file spelled so";

    // Each path, with the file that names it.
    std::vector<std::pair<std::string, std::filesystem::path>> named;
    AddPathsNamedBy(named, scenePath, AssetType::Scene);

    // The paths of a prefab or a material join the list as its file is found.
    for (size_t i = 0; i < named.size(); ++i)
    {
        const std::string path = named[i].first;
        const std::filesystem::path namedBy = named[i].second;
        const std::filesystem::path file = FindFileSpelledExactly(assetRoot, PathFromUtf8(path));
        EXPECT_FALSE(file.empty()) << "\"" << path << "\", named by "
                                   << PathToUtf8(namedBy.lexically_relative(assetRoot))
                                   << ", is no file under " << PathToUtf8(assetRoot) << " spelled in that letter case";
        if (file.extension() == ".prefab")
            AddPathsNamedBy(named, file, AssetType::Prefab);
        else if (file.extension() == ".material")
            AddPathsNamedBy(named, file, AssetType::Material);
    }
    EXPECT_EQ(named.size(), kNamedPaths);
}

// The fixed step bench (Engine/Tests/Fixtures/FixedStepBench, made by its generate_fixture.py) holds the bodies
// that its systems move and count, under the names that they look for. A box that may sleep, or a name that
// changes, makes the scene do less work with no error.
TEST(SceneIO, FixedStepBenchHoldsTheBodiesItsSystemsMove)
{
    constexpr uint32 kWalkers = 50;
    constexpr uint32 kBoxes = 300;
    constexpr uint32 kKinematicFloors = 1;
    constexpr uint32 kStaticBodies = 5; // the ground and the four walls of the tray

    const auto fixtureRoot = ResolveStagedFixturePath("Engine/Tests/Fixtures/FixedStepBench");
    const std::filesystem::path assetRoot = fixtureRoot / "Assets";
    const std::string startupScene = LoadGameConfig(fixtureRoot / "game.config").startupScene;
    ECS::World world;
    Scene::SceneReadOptions opts;
    opts.AssetRootOverride = assetRoot;
    const Scene::SceneInstantiateResult readResult =
        Scene::ReadSceneInto(world, assetRoot / PathFromUtf8(startupScene), opts);
    ASSERT_TRUE(readResult) << readResult.Error->message;

    uint32 walkers = 0;
    world.Query<ECS::Read<Components::CharacterController>, ECS::Read<Components::Name>>().Each(
        [&walkers](const Components::CharacterController&, const Components::Name& name)
        { walkers += name.View().starts_with("Walker ") ? 1 : 0; });
    EXPECT_EQ(walkers, kWalkers);

    uint32 boxes = 0;
    uint32 kinematicFloors = 0;
    uint32 staticBodies = 0;
    world.Query<ECS::Read<Components::PhysicsBody>, ECS::Read<Components::BoxColliderShape>, ECS::Read<Components::Name>>()
        .Each(
            [&](const Components::PhysicsBody& body, const Components::BoxColliderShape&, const Components::Name& name)
            {
                if (body.motionType == Physics::MotionType::Static)
                    ++staticBodies;
                else if (body.motionType == Physics::MotionType::Kinematic)
                    kinematicFloors += name.View() == "Tray Floor" ? 1 : 0;
                else
                    boxes += !body.allowSleep && name.View().starts_with("Box ") ? 1 : 0;
            });
    EXPECT_EQ(boxes, kBoxes) << "dynamic boxes that never sleep";
    EXPECT_EQ(kinematicFloors, kKinematicFloors);
    EXPECT_EQ(staticBodies, kStaticBodies);
}

// The values of generate_fixture.py that set what the fixture measures: the streaming radius, the far
// clip, and the camera path from tile (0,2) east along the row to tile (7,2), then north-west to tile (2,7).
TEST(SceneIO, TiledStreamFixtureKeepsItsStreamingRadiusFarClipAndCameraPath)
{
    const auto assetRoot = ResolveStagedFixturePath("Engine/Tests/Fixtures/TerrainTiledStream/Assets");
    const auto scenePath = assetRoot / "Scenes/TiledStream.scene";
    ASSERT_TRUE(std::filesystem::exists(scenePath)) << scenePath.string();
    Scene::EnsureTerrainSceneSchemasRegistered();
    const ScopedSplineService splines;

    ECS::World world;
    Scene::SceneReadOptions opts;
    opts.AssetRootOverride = assetRoot;
    const Scene::SceneInstantiateResult readResult = Scene::ReadSceneInto(world, scenePath, opts);
    ASSERT_TRUE(readResult) << readResult.Error->message;

    constexpr float32 kStreamingRadius = 2048.0f;
    constexpr float32 kFarClip = 1000.0f;
    const auto* terrain = world.GetComponent<Components::Terrain>(FindByTag(world, "terrain"));
    ASSERT_NE(terrain, nullptr);
    EXPECT_EQ(terrain->StreamingRadius, kStreamingRadius);
    const auto* camera = world.GetComponent<Components::Camera>(FindByTag(world, "main_camera"));
    ASSERT_NE(camera, nullptr);
    EXPECT_EQ(camera->FarZ, kFarClip);

    std::ifstream file(assetRoot / "Timelines/TiledStreamPath.timeline");
    const nlohmann::json document = nlohmann::json::parse(file, nullptr, /*allow_exceptions=*/false);
    Animation::Timeline timeline;
    std::string error;
    ASSERT_TRUE(Animation::LoadTimelineFromJson(document, timeline, &error)) << error;
    const auto path = std::find_if(timeline.Tracks.begin(), timeline.Tracks.end(),
                                   [](const Animation::TimelineTrack& track)
                                   { return track.Type == Animation::TimelineTrackType::Position3D; });
    ASSERT_NE(path, timeline.Tracks.end());
    // The keys: the start, the end of the hold at the start, the corner at tile (7,2), the end.
    constexpr std::size_t kPathKeyCount = 4;
    constexpr std::size_t kCornerKey = 2;
    ASSERT_EQ(path->ValueKeys.size(), kPathKeyCount);

    constexpr float32 kPathEndSeconds = 298.175469f;
    constexpr float32 kTimeTolerance = 1.0e-3f;
    const Mathematics::Vector3 pathStart(-3584.0f, 300.0f, -1536.0f);
    const Mathematics::Vector3 pathCorner(3584.0f, 300.0f, -1536.0f);
    const Mathematics::Vector3 pathEnd(-1536.0f, 300.0f, 3584.0f);
    const Animation::TimelineValueKey& first = path->ValueKeys.front();
    const Animation::TimelineValueKey& corner = path->ValueKeys[kCornerKey];
    const Animation::TimelineValueKey& last = path->ValueKeys.back();
    EXPECT_EQ(corner.Value[0], pathCorner.x);
    EXPECT_EQ(corner.Value[1], pathCorner.y);
    EXPECT_EQ(corner.Value[2], pathCorner.z);
    EXPECT_NEAR(last.Time, kPathEndSeconds, kTimeTolerance);
    EXPECT_EQ(first.Value[0], pathStart.x);
    EXPECT_EQ(first.Value[1], pathStart.y);
    EXPECT_EQ(first.Value[2], pathStart.z);
    EXPECT_EQ(last.Value[0], pathEnd.x);
    EXPECT_EQ(last.Value[1], pathEnd.y);
    EXPECT_EQ(last.Value[2], pathEnd.z);
}

TEST(SceneIO, SaveThenLoad_RoundTripTerrainNoiseErosionFields)
{
    const auto scenePath = MakeTempPath("terrain_noise_erosion_roundtrip.scene");
    Scene::EnsureTerrainSceneSchemasRegistered();

    ECS::World w1;
    const ECS::EntityHandle e = w1.CreateEntity();
    ASSERT_TRUE(e.IsValid());
    w1.AddComponentImmediate(e, Components::MakeSceneEntityTag("erode"));

    Components::TerrainModifierVolume volume{};
    volume.Shape = Components::TerrainVolumeShape::Circle;
    volume.Radius = 60.0f;
    w1.AddComponentImmediate(e, volume);

    Components::TerrainNoiseEffect noise{};
    noise.FeatureSize = 37.5f;
    noise.Amplitude = 14.0f;
    // Every erosion field set to something distinct from its default, so a field
    // dropped from either the writer or the reader shows up as a mismatch rather
    // than as a default that happens to agree.
    noise.ErosionStrength = 0.85f;
    noise.ErosionOctaves = 6u;
    noise.ErosionFrequency = 3.25f;
    noise.ErosionDetail = 0.4f;
    noise.ErosionGullyWeight = 0.7f;
    noise.ErosionEdgeRounding = 0.15f;
    noise.ErosionFade = 0.55f;
    w1.AddComponentImmediate(e, noise);

    ASSERT_TRUE(Scene::WriteSceneFile(w1, scenePath, Scene::SceneWriteOptions{}));

    std::string saved;
    ASSERT_TRUE(ReadFile(scenePath, saved));
    EXPECT_NE(saved.find("TerrainNoiseEffect.featureSize = 37.5\n"), std::string::npos) << saved;
    EXPECT_NE(saved.find("TerrainNoiseEffect.erosionStrength = "), std::string::npos);
    EXPECT_NE(saved.find("TerrainNoiseEffect.erosionOctaves = 6"), std::string::npos);
    EXPECT_NE(saved.find("TerrainNoiseEffect.erosionEdgeRounding = "), std::string::npos);

    ECS::World w2;
    Scene::SceneInstantiateOptions opts{};
    opts.ClearWorldFirst = true;
    ASSERT_TRUE(Scene::ReadSceneInto(w2, scenePath, {}, opts));

    const auto loaded = FindByTag(w2, "erode");
    ASSERT_TRUE(loaded.IsValid());
    const auto* out = w2.GetComponent<Components::TerrainNoiseEffect>(loaded);
    ASSERT_NE(out, nullptr);
    EXPECT_FLOAT_EQ(out->FeatureSize, 37.5f);
    EXPECT_FLOAT_EQ(out->Amplitude, 14.0f);
    EXPECT_FLOAT_EQ(out->ErosionStrength, 0.85f);
    EXPECT_EQ(out->ErosionOctaves, 6u);
    EXPECT_FLOAT_EQ(out->ErosionFrequency, 3.25f);
    EXPECT_FLOAT_EQ(out->ErosionDetail, 0.4f);
    EXPECT_FLOAT_EQ(out->ErosionGullyWeight, 0.7f);
    EXPECT_FLOAT_EQ(out->ErosionEdgeRounding, 0.15f);
    EXPECT_FLOAT_EQ(out->ErosionFade, 0.55f);
}

// A save writes a terrain float as the shortest text that loads back to the same value, so a load and a
// save keep a converted Feature Size as it was written.
TEST(SceneIO, LoadThenSave_KeepsATerrainFloatThatNeedsEightDigits)
{
    const auto scenePath = MakeTempPath("terrain_noise_feature_size_digits.scene");
    Scene::EnsureTerrainSceneSchemasRegistered();
    const std::string src = "[scene name=\"NoiseDigits\" version=1]\n"
                            "\n"
                            "[entity id=\"bumps\"]\n"
                            "TerrainModifierVolume.shape = 1\n"
                            "TerrainNoiseEffect.featureSize = 42.666668\n";

    ECS::World w;
    const Scene::SceneDegradation report = LoadSceneTextWithReport(w, scenePath, src);
    EXPECT_TRUE(report.skips.empty());
    const auto savedPath = MakeTempPath("terrain_noise_feature_size_digits_saved.scene");
    ASSERT_TRUE(Scene::WriteSceneFile(w, savedPath, Scene::SceneWriteOptions{}));
    std::string saved;
    ASSERT_TRUE(ReadFile(savedPath, saved));
    EXPECT_NE(saved.find("TerrainNoiseEffect.featureSize = 42.666668\n"), std::string::npos) << saved;
}

// Saving and reloading a scene preserves NaN (with sign), infinities and -0 across a terrain schema,
// a built-in schema and a reflected schema with no degradation skips.
TEST(SceneIO, SaveAndLoad_PreservesNonFiniteAndNegativeZeroFloatsAcrossSchemas)
{
    Scene::EnsureBuiltInSchemasRegistered();
    Scene::EnsureTerrainSceneSchemasRegistered();

    constexpr float kPosNan = std::numeric_limits<float>::quiet_NaN();
    const float kNegNan = -std::numeric_limits<float>::quiet_NaN();
    constexpr float kPosInf = std::numeric_limits<float>::infinity();
    constexpr float kNegInf = -std::numeric_limits<float>::infinity();
    constexpr float kNegZero = -0.0f;

    const auto scenePath = MakeTempPath("scene_float_special_values_roundtrip.scene");
    ECS::World source;
    const ECS::EntityHandle entity = source.CreateEntity();
    ASSERT_TRUE(entity.IsValid());
    source.AddComponentImmediate(entity, Components::MakeSceneEntityTag("spec"));

    Components::TerrainModifierVolume volume{};
    volume.Shape = Components::TerrainVolumeShape::Global;
    source.AddComponentImmediate(entity, volume);

    Components::TerrainNoiseEffect noise{};
    noise.Amplitude = kPosNan;
    noise.FeatureSize = kNegNan;
    noise.Lacunarity = kPosInf;
    noise.Persistence = kNegInf;
    noise.BlendSmoothing = kNegZero;
    source.AddComponentImmediate(entity, noise);

    Components::PhysicsBody body{};
    body.mass = kPosNan;
    body.linearDamping = kNegNan;
    body.angularDamping = kPosInf;
    body.gravityScale = kNegInf;
    body.material.friction = kNegZero;
    source.AddComponentImmediate(entity, body);

    const float singleCases[] = {kPosNan, kPosInf, kNegInf, kNegZero};
    constexpr std::string_view kSingleTags[] = {"lod0", "lod1", "lod2", "lod3"};
    for (size_t caseIndex = 0; caseIndex < 4; ++caseIndex)
    {
        const ECS::EntityHandle probe = source.CreateEntity();
        source.AddComponentImmediate(probe, Components::MakeSceneEntityTag(kSingleTags[caseIndex]));
        Components::LODGroup lodGroup{};
        lodGroup.Bias = singleCases[caseIndex];
        source.AddComponentImmediate(probe, lodGroup);
        Components::GroundStreamingSource streamingSource{};
        streamingSource.Radius = singleCases[caseIndex];
        source.AddComponentImmediate(probe, streamingSource);
    }

    ASSERT_TRUE(Scene::WriteSceneFile(source, scenePath, Scene::SceneWriteOptions{}));

    ECS::World loaded;
    const Scene::SceneInstantiateResult readResult = Scene::ReadSceneInto(loaded, scenePath, Scene::SceneReadOptions{});
    ASSERT_TRUE(readResult) << readResult.Error->message;
    EXPECT_TRUE(readResult.Degradation.skips.empty());

    const ECS::EntityHandle loadedEntity = FindByTag(loaded, "spec");
    ASSERT_TRUE(loadedEntity.IsValid());

    const auto* loadedNoise = loaded.GetComponent<Components::TerrainNoiseEffect>(loadedEntity);
    ASSERT_NE(loadedNoise, nullptr);
    EXPECT_TRUE(std::isnan(loadedNoise->Amplitude) && !std::signbit(loadedNoise->Amplitude));
    EXPECT_TRUE(std::isnan(loadedNoise->FeatureSize) && std::signbit(loadedNoise->FeatureSize));
    EXPECT_EQ(loadedNoise->Lacunarity, kPosInf);
    EXPECT_EQ(loadedNoise->Persistence, kNegInf);
    EXPECT_EQ(loadedNoise->BlendSmoothing, 0.0f);
    EXPECT_TRUE(std::signbit(loadedNoise->BlendSmoothing));

    const auto* loadedBody = loaded.GetComponent<Components::PhysicsBody>(loadedEntity);
    ASSERT_NE(loadedBody, nullptr);
    EXPECT_TRUE(std::isnan(loadedBody->mass) && !std::signbit(loadedBody->mass));
    EXPECT_TRUE(std::isnan(loadedBody->linearDamping) && std::signbit(loadedBody->linearDamping));
    EXPECT_EQ(loadedBody->angularDamping, kPosInf);
    EXPECT_EQ(loadedBody->gravityScale, kNegInf);
    EXPECT_EQ(loadedBody->material.friction, 0.0f);
    EXPECT_TRUE(std::signbit(loadedBody->material.friction));

    for (size_t caseIndex = 0; caseIndex < 4; ++caseIndex)
    {
        const ECS::EntityHandle loadedProbe = FindByTag(loaded, std::string(kSingleTags[caseIndex]));
        ASSERT_TRUE(loadedProbe.IsValid()) << kSingleTags[caseIndex];
        const auto* loadedLod = loaded.GetComponent<Components::LODGroup>(loadedProbe);
        const auto* loadedStreaming = loaded.GetComponent<Components::GroundStreamingSource>(loadedProbe);
        ASSERT_NE(loadedLod, nullptr);
        ASSERT_NE(loadedStreaming, nullptr);
        const float expected = singleCases[caseIndex];
        for (const float actual : {loadedLod->Bias, loadedStreaming->Radius})
        {
            if (std::isnan(expected))
            {
                EXPECT_TRUE(std::isnan(actual));
                EXPECT_EQ(std::signbit(actual), std::signbit(expected));
            }
            else
            {
                EXPECT_EQ(actual, expected);
                EXPECT_EQ(std::signbit(actual), std::signbit(expected));
            }
        }
    }
}

// Non-finite float tokens in integer fields are refused cleanly without converting NaN or infinity.
TEST(SceneIO, Load_NonFiniteValuesInIntegerFieldsAreRefused)
{
    Scene::EnsureBuiltInSchemasRegistered();
    Scene::EnsureTerrainSceneSchemasRegistered();
    Scene::EnsureTerrainGrassSceneSchemasRegistered();

    const auto scenePath = MakeTempPath("scene_nonfinite_integer_refused.scene");
    const std::string text = "[scene name=\"NonFiniteInt\" version=1]\n"
                             "\n"
                             "[entity id=\"badints\"]\n"
                             "TerrainModifierVolume.shape = 1\n"
                             "TerrainNoiseEffect.amplitude = 2.0\n"
                             "TerrainNoiseEffect.octaves = nan\n"
                             "TerrainNoiseEffect.seed = inf\n"
                             "PhysicsBody.mass = 3.0\n"
                             "PhysicsBody.motionType = nan\n"
                             "TerrainGrass.bladeHeight = 0.5\n"
                             "TerrainGrass.bladeSegments = -inf\n";

    ECS::World world;
    const Scene::SceneDegradation report = LoadSceneTextWithReport(world, scenePath, text);
    EXPECT_EQ(report.skips.size(), 4u);

    const ECS::EntityHandle entity = FindByTag(world, "badints");
    ASSERT_TRUE(entity.IsValid());
    const auto* noise = world.GetComponent<Components::TerrainNoiseEffect>(entity);
    ASSERT_NE(noise, nullptr);
    EXPECT_EQ(noise->Octaves, Components::TerrainNoiseEffect{}.Octaves);
    EXPECT_EQ(noise->Seed, Components::TerrainNoiseEffect{}.Seed);
    const auto* body = world.GetComponent<Components::PhysicsBody>(entity);
    ASSERT_NE(body, nullptr);
    EXPECT_EQ(body->motionType, Components::PhysicsBody{}.motionType);
    const auto* grass = world.GetComponent<Components::TerrainGrass>(entity);
    ASSERT_NE(grass, nullptr);
    EXPECT_EQ(grass->BladeSegments, Components::TerrainGrass{}.BladeSegments);
}

// A reflected field with a declared load range refuses NaN and infinity on both the scalar
// ApplyLoadClamp path and the split-element RGB path, keeping the value it held before the
// line while finite out-of-range values still clamp to the declared bounds.
TEST(SceneIO, Load_NonFiniteValuesInClampedReflectedFieldsAreRefusedAndKeepPriorValues)
{
    static const bool probeRegistered = []
    {
        const ECS::ComponentTypeId typeId = ECS::GetComponentTypeId<ClampedSplitRgbProbe>();
        ECS::ComponentFieldRegistry::Register(typeId, ECS::Reflection<ClampedSplitRgbProbe>::Fields,
                                              ECS::ComponentTypeName<ClampedSplitRgbProbe>());
        const ClampedSplitRgbProbe defaults{};
        ECS::ComponentFactory::RegisterDefaultBytes(typeId, &defaults, sizeof(defaults), true);
        static constexpr Rendering::EffectFieldIO kProbeIO[] = {
            {.FieldName = "Tint", .HasClamp = true, .ClampMin = 0.0f, .ClampMax = 1.0f, .SplitRgb = true},
        };
        Rendering::PostProcessEffectDescriptor desc{};
        desc.Type = typeId;
        desc.ComponentName = "ClampedSplitRgbProbe";
        desc.DisplayName = "Clamped Split RGB Probe";
        desc.FieldIO = kProbeIO;
        desc.DrawnBy = {"ClampedSplitRgbProbe"};
        desc.IsOn = +[](const ECS::World&, const ECS::EntityHandle&) { return false; };
        Rendering::PostProcessEffectRegistry::Register(desc);
        return true;
    }();
    ASSERT_TRUE(probeRegistered);

    const auto scenePath = MakeTempPath("scene_nonfinite_clamped_reflected.scene");
    const std::string text = "[scene name=\"NonFiniteClamped\" version=1]\n"
                             "\n"
                             "[entity id=\"badclamp\"]\n"
                             "VignetteEffect.rounded = true\n"
                             "VignetteEffect.intensity = nan\n"
                             "VignetteEffect.smoothness = inf\n"
                             "DebandEffect.thresholdLsb = -inf\n"
                             "ClampedSplitRgbProbe.tintR = nan\n"
                             "ClampedSplitRgbProbe.tintG = inf\n"
                             "ClampedSplitRgbProbe.tintB = -inf\n"
                             "\n"
                             "[entity id=\"finiteclamp\"]\n"
                             "VignetteEffect.intensity = 2.5\n"
                             "DebandEffect.thresholdLsb = 99\n"
                             "ClampedSplitRgbProbe.tintR = 2.5\n"
                             "ClampedSplitRgbProbe.tintG = -1.0\n"
                             "ClampedSplitRgbProbe.tintB = 0.4\n";

    ECS::World world;
    const Scene::SceneDegradation report = LoadSceneTextWithReport(world, scenePath, text);
    EXPECT_EQ(report.skips.size(), 6u);

    const ECS::EntityHandle badEntity = FindByTag(world, "badclamp");
    ASSERT_TRUE(badEntity.IsValid());

    const auto* vignette = world.GetComponent<Components::VignetteEffect>(badEntity);
    ASSERT_NE(vignette, nullptr);
    EXPECT_TRUE(vignette->Rounded);
    EXPECT_TRUE(std::isfinite(vignette->Intensity));
    EXPECT_FLOAT_EQ(vignette->Intensity, Components::VignetteEffect{}.Intensity);
    EXPECT_TRUE(std::isfinite(vignette->Smoothness));
    EXPECT_FLOAT_EQ(vignette->Smoothness, Components::VignetteEffect{}.Smoothness);

    const auto* deband = world.GetComponent<Components::DebandEffect>(badEntity);
    ASSERT_NE(deband, nullptr);
    EXPECT_TRUE(std::isfinite(deband->ThresholdLsb));
    EXPECT_FLOAT_EQ(deband->ThresholdLsb, Components::DebandEffect{}.ThresholdLsb);

    const auto* splitProbe = world.GetComponent<ClampedSplitRgbProbe>(badEntity);
    ASSERT_NE(splitProbe, nullptr);
    const ClampedSplitRgbProbe splitDefaults{};
    for (int channel = 0; channel < 3; ++channel)
    {
        EXPECT_TRUE(std::isfinite(splitProbe->Tint[channel])) << "channel " << channel;
        EXPECT_FLOAT_EQ(splitProbe->Tint[channel], splitDefaults.Tint[channel]) << "channel " << channel;
    }

    const ECS::EntityHandle finiteEntity = FindByTag(world, "finiteclamp");
    ASSERT_TRUE(finiteEntity.IsValid());
    const auto* finiteVignette = world.GetComponent<Components::VignetteEffect>(finiteEntity);
    ASSERT_NE(finiteVignette, nullptr);
    EXPECT_FLOAT_EQ(finiteVignette->Intensity, 1.0f);
    const auto* finiteDeband = world.GetComponent<Components::DebandEffect>(finiteEntity);
    ASSERT_NE(finiteDeband, nullptr);
    EXPECT_FLOAT_EQ(finiteDeband->ThresholdLsb, 16.0f);
    const auto* finiteSplit = world.GetComponent<ClampedSplitRgbProbe>(finiteEntity);
    ASSERT_NE(finiteSplit, nullptr);
    EXPECT_FLOAT_EQ(finiteSplit->Tint[0], 1.0f);
    EXPECT_FLOAT_EQ(finiteSplit->Tint[1], 0.0f);
    EXPECT_FLOAT_EQ(finiteSplit->Tint[2], 0.4f);
}

// Hand-written built-in schemas refuse non-finite values at clamped float fields and keep
// the value held before the refused line (here, authored in a prefab), while finite
// out-of-range values still clamp.
TEST(SceneIO, Load_NonFiniteValuesInClampedBuiltInSchemaFieldsAreRefusedAndKeepPriorValues)
{
    Scene::EnsureBuiltInSchemasRegistered();

    const auto scenePath = MakeTempPath("scene_nonfinite_clamped_builtin.scene");
    const auto prefabPath = scenePath.parent_path() / "scene_nonfinite_clamped_builtin_base.prefab";
    ASSERT_TRUE(WriteFile(prefabPath,
                          "[prefab version=1]\n"
                          "\n"
                          "[entity id=\"root\"]\n"
                          "Camera.aperture = 4.0\n"
                          "Camera.apertureRotation = 90\n"
                          "Camera.sensorHeightMm = 36\n"
                          "SkyEnvironment.sunSize2D = 2.5\n"
                          "SkyEnvironment.skyPan2D = 0.25\n"
                          "VolumetricFogEffect.heatHazeStrength = 0.4\n"
                          "VolumetricFogEffect.heatHazeScale = 2.0\n"
                          "BloomEffect.radius = 4.0\n"));

    const std::string text = "[scene name=\"NonFiniteClampedBuiltIn\" version=1]\n"
                             "[resource id=\"base\" path=\"scene_nonfinite_clamped_builtin_base.prefab\"]\n"
                             "\n"
                             "[prefab id=\"bad\" source=\"base\"]\n"
                             "Camera.aperture = nan\n"
                             "Camera.apertureRotation = inf\n"
                             "Camera.sensorHeightMm = -inf\n"
                             "SkyEnvironment.sunSize2D = nan\n"
                             "SkyEnvironment.skyPan2D = inf\n"
                             "VolumetricFogEffect.heatHazeStrength = nan\n"
                             "VolumetricFogEffect.heatHazeScale = -inf\n"
                             "BloomEffect.radius = nan\n"
                             "\n"
                             "[entity id=\"finite\"]\n"
                             "Camera.aperture = 0.1\n"
                             "Camera.apertureRotation = 500\n"
                             "Camera.focusDistance = 0\n"
                             "SkyEnvironment.skyPan2D = -5\n"
                             "BloomEffect.radius = 99\n";

    ECS::World world;
    const Scene::SceneDegradation report = LoadSceneTextWithReport(world, scenePath, text);
    EXPECT_EQ(report.skips.size(), 8u);

    const ECS::EntityHandle bad = FindByTag(world, "bad");
    ASSERT_TRUE(bad.IsValid());

    const auto* cam = world.GetComponent<Components::Camera>(bad);
    ASSERT_NE(cam, nullptr);
    EXPECT_TRUE(std::isfinite(cam->Aperture));
    EXPECT_FLOAT_EQ(cam->Aperture, 4.0f);
    EXPECT_TRUE(std::isfinite(cam->ApertureRotation));
    EXPECT_FLOAT_EQ(cam->ApertureRotation, 90.0f);
    EXPECT_TRUE(std::isfinite(cam->SensorHeightMm));
    EXPECT_FLOAT_EQ(cam->SensorHeightMm, 36.0f);

    const auto* sky = world.GetComponent<Components::SkyEnvironment>(bad);
    ASSERT_NE(sky, nullptr);
    EXPECT_TRUE(std::isfinite(sky->SunSize2D));
    EXPECT_FLOAT_EQ(sky->SunSize2D, 2.5f);
    EXPECT_TRUE(std::isfinite(sky->SkyPan2D));
    EXPECT_FLOAT_EQ(sky->SkyPan2D, 0.25f);

    const auto* heat = world.GetComponent<Components::HeatDistortionEffect>(bad);
    ASSERT_NE(heat, nullptr);
    EXPECT_TRUE(std::isfinite(heat->Strength));
    EXPECT_FLOAT_EQ(heat->Strength, 0.4f);
    EXPECT_TRUE(std::isfinite(heat->Scale));
    EXPECT_FLOAT_EQ(heat->Scale, 2.0f);

    const auto* bloom = world.GetComponent<Components::BloomEffect>(bad);
    ASSERT_NE(bloom, nullptr);
    EXPECT_TRUE(std::isfinite(bloom->Radius));
    EXPECT_FLOAT_EQ(bloom->Radius, 4.0f);

    const ECS::EntityHandle finite = FindByTag(world, "finite");
    ASSERT_TRUE(finite.IsValid());
    const auto* finiteCam = world.GetComponent<Components::Camera>(finite);
    ASSERT_NE(finiteCam, nullptr);
    EXPECT_FLOAT_EQ(finiteCam->Aperture, Components::Camera::kApertureMin);
    EXPECT_FLOAT_EQ(finiteCam->ApertureRotation, 360.0f);
    EXPECT_FLOAT_EQ(finiteCam->FocusDistance, Components::Camera::kFocusDistanceMin);
    const auto* finiteSky = world.GetComponent<Components::SkyEnvironment>(finite);
    ASSERT_NE(finiteSky, nullptr);
    EXPECT_FLOAT_EQ(finiteSky->SkyPan2D, -1.0f);
    const auto* finiteBloom = world.GetComponent<Components::BloomEffect>(finite);
    ASSERT_NE(finiteBloom, nullptr);
    EXPECT_FLOAT_EQ(finiteBloom->Radius, 7.0f);
}

// Terrain and TerrainGrass hand-written schemas refuse non-finite values at clamped float
// fields and keep the value held before the refused line (here, authored in a prefab), while
// finite out-of-range values still clamp.
TEST(SceneIO, Load_NonFiniteValuesInClampedTerrainSchemaFieldsAreRefusedAndKeepPriorValues)
{
    Scene::EnsureTerrainSceneSchemasRegistered();
    Scene::EnsureTerrainGrassSceneSchemasRegistered();

    const auto scenePath = MakeTempPath("scene_nonfinite_clamped_terrain.scene");
    const auto terrainPrefabPath = scenePath.parent_path() / "scene_nonfinite_clamped_terrain_base.prefab";
    const auto grassPrefabPath = scenePath.parent_path() / "scene_nonfinite_clamped_grass_base.prefab";
    ASSERT_TRUE(WriteFile(terrainPrefabPath,
                          "[prefab version=1]\n"
                          "\n"
                          "[entity id=\"root\"]\n"
                          "Terrain.layerTiling0 = 2.5\n"
                          "Terrain.grassTranslucency = 0.4\n"
                          "Terrain.grassBladeHeight = 0.8\n"));
    ASSERT_TRUE(WriteFile(grassPrefabPath,
                          "[prefab version=1]\n"
                          "\n"
                          "[entity id=\"root\"]\n"
                          "TerrainGrass.hueVariation = 0.3\n"
                          "TerrainGrass.range = 80\n"));

    const std::string text = "[scene name=\"NonFiniteClampedTerrain\" version=1]\n"
                             "[resource id=\"terrainBase\" path=\"scene_nonfinite_clamped_terrain_base.prefab\"]\n"
                             "[resource id=\"grassBase\" path=\"scene_nonfinite_clamped_grass_base.prefab\"]\n"
                             "\n"
                             "[prefab id=\"badterrain\" source=\"terrainBase\"]\n"
                             "Terrain.layerTiling0 = nan\n"
                             "Terrain.grassTranslucency = nan\n"
                             "Terrain.grassBladeHeight = inf\n"
                             "\n"
                             "[prefab id=\"badgrass\" source=\"grassBase\"]\n"
                             "TerrainGrass.hueVariation = nan\n"
                             "TerrainGrass.range = inf\n"
                             "\n"
                             "[entity id=\"finiteterrain\"]\n"
                             "Terrain.layerTiling0 = -3\n"
                             "Terrain.grassTranslucency = 5\n"
                             "TerrainGrass.hueVariation = 2.5\n";

    ECS::World world;
    const Scene::SceneDegradation report = LoadSceneTextWithReport(world, scenePath, text);
    EXPECT_EQ(report.skips.size(), 5u);

    const ECS::EntityHandle badTerrain = FindByTag(world, "badterrain");
    ASSERT_TRUE(badTerrain.IsValid());
    const auto* terrain = world.GetComponent<Components::Terrain>(badTerrain);
    ASSERT_NE(terrain, nullptr);
    EXPECT_TRUE(std::isfinite(terrain->LayerTiling[0]));
    EXPECT_FLOAT_EQ(terrain->LayerTiling[0], 2.5f);
    const auto* legacyGrass = world.GetComponent<Components::TerrainGrass>(badTerrain);
    ASSERT_NE(legacyGrass, nullptr);
    EXPECT_TRUE(std::isfinite(legacyGrass->Translucency));
    EXPECT_FLOAT_EQ(legacyGrass->Translucency, 0.4f);
    EXPECT_FLOAT_EQ(legacyGrass->LightBlendHeight, 0.75f);
    EXPECT_TRUE(std::isfinite(legacyGrass->BladeHeight));
    EXPECT_FLOAT_EQ(legacyGrass->BladeHeight, 0.8f);

    const ECS::EntityHandle badGrass = FindByTag(world, "badgrass");
    ASSERT_TRUE(badGrass.IsValid());
    const auto* grass = world.GetComponent<Components::TerrainGrass>(badGrass);
    ASSERT_NE(grass, nullptr);
    EXPECT_TRUE(std::isfinite(grass->HueVariation));
    EXPECT_FLOAT_EQ(grass->HueVariation, 0.3f);
    EXPECT_TRUE(std::isfinite(grass->Range));
    EXPECT_FLOAT_EQ(grass->Range, 80.0f);

    const ECS::EntityHandle finite = FindByTag(world, "finiteterrain");
    ASSERT_TRUE(finite.IsValid());
    const auto* finiteTerrain = world.GetComponent<Components::Terrain>(finite);
    ASSERT_NE(finiteTerrain, nullptr);
    EXPECT_FLOAT_EQ(finiteTerrain->LayerTiling[0], 0.0f);
    const auto* finiteGrass = world.GetComponent<Components::TerrainGrass>(finite);
    ASSERT_NE(finiteGrass, nullptr);
    EXPECT_FLOAT_EQ(finiteGrass->Translucency, Components::kMaxTerrainGrassTranslucency);
    EXPECT_FLOAT_EQ(finiteGrass->HueVariation, 1.0f);
}

// ParseValue keeps -0 as Float(-0.0) for float fields, while SceneValue integer readers
// (asset-reference clear-slot, subscene enabled flag, render layer mask, model material slot
// index) accept -0 as integer 0 and still refuse +0.0, non-zero floats, and non-finite tokens.
TEST(SceneIO, NegativeZeroIsAcceptedAsIntegerZeroAcrossSceneValueReaders)
{
    // 1. Asset reference clear-slot: TryResolveAssetReference and schema clear-slot both accept -0.
    {
        Scene::SceneValue negZero{};
        ASSERT_TRUE(Scene::ParseValue("-0", negZero));
        AssetReference resolved{};
        resolved.guid = GUID::Generate();
        std::string err;
        ASSERT_TRUE(Scene::TryResolveAssetReference(Scene::SceneReadContext{}, negZero, AssetType::Material, resolved,
                                                    &err))
            << err;
        EXPECT_TRUE(resolved.guid.IsNull());

        for (const char* refused : {"0.0", "1.0", "nan", "inf"})
        {
            Scene::SceneValue bad{};
            ASSERT_TRUE(Scene::ParseValue(refused, bad)) << refused;
            AssetReference ref{};
            EXPECT_FALSE(Scene::TryResolveAssetReference(Scene::SceneReadContext{}, bad, AssetType::Material, ref,
                                                         &err))
                << refused;
        }

        const auto clearPath = MakeTempPath("scene_asset_clear_negzero.scene");
        const std::string clearText = "[scene name=\"ClearNegZero\" version=1]\n"
                                      "\n"
                                      "[entity id=\"mesh\"]\n"
                                      "MeshRenderer.material = -0\n";
        ECS::World clearWorld;
        const Scene::SceneDegradation clearReport = LoadSceneTextWithReport(clearWorld, clearPath, clearText);
        EXPECT_TRUE(clearReport.skips.empty());
        const auto* mr = clearWorld.GetComponent<Components::MeshRenderer>(FindByTag(clearWorld, "mesh"));
        ASSERT_NE(mr, nullptr);
        EXPECT_TRUE(mr->materialAssetGuid.ToGuid().IsNull());
    }

    // 2. Subscene enabled flag accepts -0 as disabled (false) and refuses non-integer floats.
    {
        Scene::SceneDoc doc{};
        std::string err;
        int errLine = 0;
        const std::string okSubscene = "[scene name=\"SubsceneNegZero\" version=1]\n"
                                       "\n"
                                       "[subscene id=\"area\" source=\"chunk.scene\"]\n"
                                       "enabled = -0\n";
        ASSERT_TRUE(Scene::ParseDocument("subscene_negzero.scene", okSubscene, doc, &err, &errLine)) << err;
        ASSERT_EQ(doc.subscenes.size(), 1u);
        EXPECT_FALSE(doc.subscenes[0].enabled);

        for (const char* refused : {"0.0", "1.0", "nan", "inf"})
        {
            Scene::SceneDoc badDoc{};
            const std::string badSubscene = "[scene name=\"SubsceneBad\" version=1]\n"
                                            "\n"
                                            "[subscene id=\"area\" source=\"chunk.scene\"]\n"
                                            "enabled = " +
                                            std::string(refused) + "\n";
            EXPECT_FALSE(Scene::ParseDocument("subscene_bad.scene", badSubscene, badDoc, &err, &errLine)) << refused;
        }
    }

    // 3. Render layer mask accepts -0 as layer 0 and refuses duplicates or other float spellings.
    {
        Rendering::RenderLayerMask mask = Rendering::RenderLayerMask::None();
        std::string err;
        ASSERT_TRUE(Scene::ParseRenderLayerMask("[-0]", "renderLayers", mask, &err)) << err;
        EXPECT_EQ(mask, Rendering::RenderLayerMask::FromLayer(0));

        ASSERT_TRUE(Scene::ParseRenderLayerMask("[-0, 3]", "renderLayers", mask, &err)) << err;
        EXPECT_EQ(mask, Rendering::RenderLayerMask::FromLayer(0) | Rendering::RenderLayerMask::FromLayer(3));

        for (const char* refused : {"[0, -0]", "[0.0]", "[1.0]", "[nan]", "[inf]"})
        {
            Rendering::RenderLayerMask untouched = Rendering::RenderLayerMask::FromLayer(5);
            EXPECT_FALSE(Scene::ParseRenderLayerMask(refused, "renderLayers", untouched, &err)) << refused;
            EXPECT_EQ(untouched, Rendering::RenderLayerMask::FromLayer(5)) << refused;
        }
    }

    // 4. Model material slot table accepts -0 as slot index 0 and refuses other float spellings.
    {
        const GUID matGuid = GUID::Generate();
        const std::string matRef = "[guid=\"" + matGuid.ToString() + "\"]";
        std::vector<ModelMaterialSlotAssignment> slots;
        ASSERT_TRUE(DecodeModelMaterialSlots("[(\"Bark\", -0, " + matRef + ")]", slots));
        ASSERT_EQ(slots.size(), 1u);
        EXPECT_EQ(slots[0].SlotName, "Bark");
        EXPECT_EQ(slots[0].SlotIndex, 0u);
        EXPECT_EQ(slots[0].Material, matGuid);

        for (const char* refused : {"0.0", "1.0", "nan", "inf"})
        {
            std::vector<ModelMaterialSlotAssignment> badSlots;
            EXPECT_FALSE(DecodeModelMaterialSlots("[(\"Bark\", " + std::string(refused) + ", " + matRef + ")]",
                                                  badSlots))
                << refused;
        }
    }

    // 5. Embedded materializer accepts -0 as integer 0 (matching whole-number property storage).
    {
        const auto embedPath = MakeTempPath("embed_material_negzero.scene");
        ASSERT_TRUE(WriteFile(embedPath, MakeMaterialEmbedScene("user0 = -0\n")));
        AssetManager assets;
        const EmbeddedMaterialLoad load = LoadWithEngineEmbedMaterializer(embedPath, assets);
        ASSERT_NE(load.Material, nullptr) << FirstSkipMessage(load);
        EXPECT_TRUE(load.Degradation.skips.empty()) << FirstSkipMessage(load);
        const MaterialDocument& document = load.Material->GetDocument();
        ASSERT_TRUE(document.properties.contains("user0"));
        EXPECT_EQ(document.properties.at("user0"), MaterialValue(int32_t{0}));
    }
}

// Header version is parsed through Scene::ParseInteger rather than std::atoi so malformed or
// overflowing tokens (including trailing text like "1abc") are refused cleanly with line 1.
TEST(SceneIO, ParseDocument_RefusesMalformedAndOutOfRangeHeaderVersion)
{
    for (const char* badVersion : {"abc", "1abc", "999999999999", "1.0"})
    {
        Scene::SceneDoc doc{};
        std::string err;
        int errLine = 0;
        const std::string text = std::string("[scene name=\"BadVer\" version=") + badVersion + "]\n";
        EXPECT_FALSE(Scene::ParseDocument("bad_version.scene", text, doc, &err, &errLine)) << badVersion;
        EXPECT_EQ(errLine, 1) << badVersion;
        EXPECT_FALSE(err.empty()) << badVersion;
    }

    Scene::SceneDoc v2Doc{};
    std::string err;
    int errLine = 0;
    ASSERT_TRUE(Scene::ParseDocument("v2.scene", "[scene name=\"V2\" version=2]\n", v2Doc, &err, &errLine)) << err;
    EXPECT_EQ(v2Doc.version, 2);
    EXPECT_FALSE(Scene::ValidateDocument(v2Doc, &err, &errLine));
    EXPECT_EQ(err, "Unsupported version");
}

// A Noise effect line with a field the effect does not have (a frequency) is a load report row; the
// effect loads with the rest of its lines and the default Feature Size.
TEST(SceneIO, Load_ANoiseEffectFieldItDoesNotHaveIsReportedAndTheRestApplies)
{
    const auto scenePath = MakeTempPath("terrain_noise_unknown_field.scene");
    Scene::EnsureTerrainSceneSchemasRegistered();
    const std::string src = "[scene name=\"NoiseUnknownField\" version=1]\n"
                            "\n"
                            "[entity id=\"bumps\"]\n"
                            "TerrainModifierVolume.shape = 1\n"
                            "TerrainNoiseEffect.frequency = 8\n"
                            "TerrainNoiseEffect.amplitude = 7\n";

    ECS::World w;
    const Scene::SceneDegradation report = LoadSceneTextWithReport(w, scenePath, src);
    ExpectOnlyUnknownFieldRows(report, scenePath, "bumps", "TerrainNoiseEffect", {{"frequency", 5}});
    const auto* noise = w.GetComponent<Components::TerrainNoiseEffect>(FindByTag(w, "bumps"));
    ASSERT_NE(noise, nullptr);
    EXPECT_EQ(noise->FeatureSize, Components::TerrainNoiseEffect{}.FeatureSize);
    EXPECT_EQ(noise->Amplitude, 7.0f);
}

// respectClaims round-trips on a NON-pooled blend.
//
// The flag is read on every blend mode, so the schema must carry it on every
// blend mode too. It always parsed and always serialized — the schema never
// gated it on Average — and this pins that, because the combination is now
// load-bearing rather than inert and a "tidy-up" that dropped the line off the
// non-pooled path would silently disarm every claim-respecting region that does
// not pool.
TEST(SceneIO, TerrainFlattenEffect_RespectClaimsRoundTripsOnANonPooledBlend)
{
    const auto scenePath = MakeTempPath("terrain_flatten_claims_unpooled.scene");
    const std::string src =
        "[scene name=\"UnpooledClaimant\" version=1]\n"
        "\n"
        "[entity id=\"cutting\"]\n"
        "Transform.position = (0, 0, 0)\n"
        "Transform.rotation = (0, 0, 0, 1)\n"
        "Transform.scale = (1, 1, 1)\n"
        "TerrainFlattenEffect.blend = 4\n"          // Min, the CUT operator — not Average
        "TerrainFlattenEffect.targetHeight = 12.5\n"
        "TerrainFlattenEffect.useVolumeHeight = false\n"
        "TerrainFlattenEffect.respectClaims = true\n"
        "TerrainModifierVolume.shape = 0\n"
        "TerrainModifierVolume.priority = 3\n";
    ASSERT_TRUE(WriteFile(scenePath, src));

    ECS::World w1;
    ASSERT_TRUE(Scene::ReadSceneInto(w1, scenePath,
                                     Scene::SceneReadOptions{}));
    const auto loaded = FindByTag(w1, "cutting");
    ASSERT_TRUE(loaded.IsValid());
    const auto* flatten = w1.GetComponent<Components::TerrainFlattenEffect>(loaded);
    ASSERT_NE(flatten, nullptr);
    EXPECT_EQ(flatten->Blend, Components::TerrainModifierBlend::Min)
        << "the authored operator must survive: Average would make this a different feature";
    EXPECT_TRUE(flatten->RespectClaims)
        << "respectClaims must load on a non-pooled blend — the combination the bake now honours";

    const auto savedPath = MakeTempPath("terrain_flatten_claims_unpooled_saved.scene");
    ASSERT_TRUE(Scene::WriteSceneFile(w1, savedPath, Scene::SceneWriteOptions{}));
    std::string saved;
    ASSERT_TRUE(ReadFile(savedPath, saved));
    EXPECT_NE(saved.find("TerrainFlattenEffect.respectClaims = true"), std::string::npos)
        << "the flag must be WRITTEN on a non-pooled blend, or a save silently disarms the region";
    EXPECT_NE(saved.find("TerrainFlattenEffect.blend = 4"), std::string::npos);

    ECS::World w2;
    ASSERT_TRUE(Scene::ReadSceneInto(w2, savedPath,
                                     Scene::SceneReadOptions{}));
    const auto reloaded = FindByTag(w2, "cutting");
    ASSERT_TRUE(reloaded.IsValid());
    const auto* out = w2.GetComponent<Components::TerrainFlattenEffect>(reloaded);
    ASSERT_NE(out, nullptr);
    EXPECT_EQ(out->Blend, Components::TerrainModifierBlend::Min);
    EXPECT_TRUE(out->RespectClaims);
    EXPECT_FLOAT_EQ(out->TargetHeight, 12.5f);
}

// respectClaims round-trips on the two SPLAT effects.
//
// Same field, same semantics as the height effects carry, and it decides whether
// claimed ground keeps the material its claimant painted. Both are pinned in one
// test because they must not drift apart: a rules effect IS a paint write whose
// strength came from its conditions.
TEST(SceneIO, TerrainSplatEffects_RespectClaimsRoundTrips)
{
    const auto scenePath = MakeTempPath("terrain_splat_claims.scene");
    const std::string src =
        "[scene name=\"SplatClaims\" version=1]\n"
        "\n"
        "[entity id=\"surface\"]\n"
        "Transform.position = (0, 0, 0)\n"
        "Transform.rotation = (0, 0, 0, 1)\n"
        "Transform.scale = (1, 1, 1)\n"
        "TerrainPaintLayerEffect.layerIndex = 2\n"
        "TerrainPaintLayerEffect.strength = 0.75\n"
        "TerrainPaintLayerEffect.replace = true\n"
        "TerrainPaintLayerEffect.respectClaims = true\n"
        "TerrainSurfaceRulesEffect.ruleCount = 1\n"
        "TerrainSurfaceRulesEffect.respectClaims = true\n"
        "TerrainSurfaceRulesEffect.rule0.material = 3\n"
        "TerrainSurfaceRulesEffect.rule0.strength = 1\n"
        "TerrainSurfaceRulesEffect.rule0.replace = false\n"
        "TerrainSurfaceRulesEffect.rule0.conditionCount = 0\n"
        "TerrainModifierVolume.shape = 0\n"
        "TerrainModifierVolume.priority = 5\n";
    ASSERT_TRUE(WriteFile(scenePath, src));

    ECS::World w1;
    ASSERT_TRUE(Scene::ReadSceneInto(w1, scenePath,
                                     Scene::SceneReadOptions{}));
    const auto loaded = FindByTag(w1, "surface");
    ASSERT_TRUE(loaded.IsValid());

    const auto* paint = w1.GetComponent<Components::TerrainPaintLayerEffect>(loaded);
    ASSERT_NE(paint, nullptr);
    EXPECT_TRUE(paint->RespectClaims);
    EXPECT_EQ(paint->LayerIndex, 2u);

    const auto* rules = w1.GetComponent<Components::TerrainSurfaceRulesEffect>(loaded);
    ASSERT_NE(rules, nullptr);
    EXPECT_TRUE(rules->RespectClaims);
    EXPECT_EQ(rules->RuleCount, 1u);

    const auto savedPath = MakeTempPath("terrain_splat_claims_saved.scene");
    ASSERT_TRUE(Scene::WriteSceneFile(w1, savedPath, Scene::SceneWriteOptions{}));
    std::string saved;
    ASSERT_TRUE(ReadFile(savedPath, saved));
    EXPECT_NE(saved.find("TerrainPaintLayerEffect.respectClaims = true"), std::string::npos)
        << "a save that drops the flag silently disarms every claim-respecting paint stroke";
    EXPECT_NE(saved.find("TerrainSurfaceRulesEffect.respectClaims = true"), std::string::npos);

    ECS::World w2;
    ASSERT_TRUE(Scene::ReadSceneInto(w2, savedPath,
                                     Scene::SceneReadOptions{}));
    const auto reloaded = FindByTag(w2, "surface");
    ASSERT_TRUE(reloaded.IsValid());
    const auto* outPaint = w2.GetComponent<Components::TerrainPaintLayerEffect>(reloaded);
    ASSERT_NE(outPaint, nullptr);
    EXPECT_TRUE(outPaint->RespectClaims);
    EXPECT_FLOAT_EQ(outPaint->Strength, 0.75f);
    const auto* outRules = w2.GetComponent<Components::TerrainSurfaceRulesEffect>(reloaded);
    ASSERT_NE(outRules, nullptr);
    EXPECT_TRUE(outRules->RespectClaims);
    EXPECT_EQ(outRules->RuleCount, 1u);
}

// A Latitude condition (kind 5) loads, saves and loads again with its band.
TEST(SceneIO, TerrainSurfaceRules_LatitudeConditionRoundTrips)
{
    const auto scenePath = MakeTempPath("terrain_rules_latitude.scene");
    const std::string src =
        "[scene name=\"RulesLatitude\" version=1]\n"
        "\n"
        "[entity id=\"rules\"]\n"
        "TerrainSurfaceRulesEffect.ruleCount = 1\n"
        "TerrainSurfaceRulesEffect.rule0.material = 3\n"
        "TerrainSurfaceRulesEffect.rule0.replace = true\n"
        "TerrainSurfaceRulesEffect.rule0.conditionCount = 1\n"
        "TerrainSurfaceRulesEffect.rule0.condition0.kind = 5\n"
        "TerrainSurfaceRulesEffect.rule0.condition0.min = 70\n"
        "TerrainSurfaceRulesEffect.rule0.condition0.max = 90\n"
        "TerrainSurfaceRulesEffect.rule0.condition0.feather = 8\n";
    ASSERT_TRUE(WriteFile(scenePath, src));

    ECS::World w1;
    ASSERT_TRUE(Scene::ReadSceneInto(w1, scenePath, Scene::SceneReadOptions{}));
    const auto loaded = FindByTag(w1, "rules");
    ASSERT_TRUE(loaded.IsValid());
    const auto savedPath = MakeTempPath("terrain_rules_latitude_saved.scene");
    ASSERT_TRUE(Scene::WriteSceneFile(w1, savedPath, Scene::SceneWriteOptions{}));

    ECS::World w2;
    ASSERT_TRUE(Scene::ReadSceneInto(w2, savedPath, Scene::SceneReadOptions{}));
    const auto reloaded = FindByTag(w2, "rules");
    ASSERT_TRUE(reloaded.IsValid());
    const auto* rules = w2.GetComponent<Components::TerrainSurfaceRulesEffect>(reloaded);
    ASSERT_NE(rules, nullptr);
    ASSERT_EQ(rules->Rules[0].ConditionCount, 1u);
    const Components::TerrainRuleCondition& c = rules->Rules[0].Conditions[0];
    EXPECT_EQ(c.Kind, Components::TerrainRuleConditionKind::LatitudeDegrees);
    EXPECT_FLOAT_EQ(c.Min, 70.0f);
    EXPECT_FLOAT_EQ(c.Max, 90.0f);
    EXPECT_FLOAT_EQ(c.Feather, 8.0f);
}

// Height conditions are in meters only. Kind 3 (a fraction of the height range) is refused:
// the load report names the line and the fix, and the condition keeps its default kind and the
// refused number for the Inspector's mark.
TEST(SceneIO, TerrainSurfaceRules_FractionHeightConditionIsRefusedWithTheFix)
{
    const auto scenePath = MakeTempPath("terrain_rules_fraction_kind.scene");
    const std::string src =
        "[scene name=\"FractionKind\" version=1]\n"
        "\n"
        "[entity id=\"rules\"]\n"
        "TerrainSurfaceRulesEffect.ruleCount = 1\n"
        "TerrainSurfaceRulesEffect.rule0.material = 3\n"
        "TerrainSurfaceRulesEffect.rule0.conditionCount = 1\n"
        "TerrainSurfaceRulesEffect.rule0.condition0.kind = 3\n"
        "TerrainSurfaceRulesEffect.rule0.condition0.min = 0.85\n"
        "TerrainSurfaceRulesEffect.rule0.condition0.max = 1\n";

    ECS::World w;
    const Scene::SceneDegradation report = LoadSceneTextWithReport(w, scenePath, src);
    ASSERT_EQ(report.skips.size(), 1u);
    const Scene::SceneDegradation::Skip& skip = report.skips[0];
    EXPECT_EQ(skip.entityId, "rules");
    EXPECT_EQ(skip.component, "TerrainSurfaceRulesEffect");
    EXPECT_EQ(skip.line, 7);
    EXPECT_EQ(skip.message, "Rule 1, Condition 1 measures height as a fraction of the range, which is not "
                            "supported. Pick Height (meters) under Measures and type the band in meters "
                            "above the terrain's base.");

    const auto* rules = w.GetComponent<Components::TerrainSurfaceRulesEffect>(FindByTag(w, "rules"));
    ASSERT_NE(rules, nullptr);
    EXPECT_NE(rules->Rules[0].Conditions[0].Kind, static_cast<Components::TerrainRuleConditionKind>(3));
    EXPECT_EQ(rules->Rules[0].Conditions[0].RefusedKind, 3u);
}

// A kind number that never existed is refused without the meters hint.
TEST(SceneIO, TerrainSurfaceRules_AnUnknownConditionKindIsRefusedWithoutTheMetersHint)
{
    const auto scenePath = MakeTempPath("terrain_rules_unknown_kind.scene");
    const std::string src =
        "[scene name=\"UnknownKind\" version=1]\n"
        "\n"
        "[entity id=\"rules\"]\n"
        "TerrainSurfaceRulesEffect.ruleCount = 1\n"
        "TerrainSurfaceRulesEffect.rule0.conditionCount = 2\n"
        "TerrainSurfaceRulesEffect.rule0.condition1.kind = 7\n";

    ECS::World w;
    const Scene::SceneDegradation report = LoadSceneTextWithReport(w, scenePath, src);
    ASSERT_EQ(report.skips.size(), 1u);
    EXPECT_EQ(report.skips[0].message,
              "Rule 1, Condition 2 has kind 7, which is not a condition kind. Pick a kind under Measures.");

    const auto* rules = w.GetComponent<Components::TerrainSurfaceRulesEffect>(FindByTag(w, "rules"));
    ASSERT_NE(rules, nullptr);
    EXPECT_EQ(rules->Rules[0].Conditions[1].RefusedKind, 7u);
}

// Regression test for the case-mismatch silent-failure bug: schemas that
// override EnumerateAssetReferences MUST emit property names in the same
// case ApplyProperty accepts (lowercase, since SceneIO case-folds property
// dispatch). The Missing Assets panel's "Remove from scene" action feeds
// the visitor's prop name straight into ApplyProperty(prop, "0", ...) — if
// the case doesn't match, the slot silently isn't cleared.
TEST(SceneIO_SchemaContract, EnumerateVisitorPropertyNamesMatchApplyProperty)
{
    ECS::World w;
    auto e = w.CreateEntity();
    w.AddComponentImmediate(e, Components::MakeSceneEntityTag("ent"));

    // Seed an entity with a real asset reference via the schema's own
    // ApplyProperty so we know the slot is initially populated.
    const auto* schema = Scene::SceneSchemaRegistry::Find("MatUserV2");
    ASSERT_NE(schema, nullptr);
    const GUID seededGuid = GUID::Derive(GUID::Null(), "round-trip-seed");
    const std::string seedValue = std::string("[guid=\"") + seededGuid.ToString() + "\"]";
    std::string err;
    Scene::SceneReadContext ctx{};
    ASSERT_TRUE(schema->ApplyProperty(w, e, ctx, "mat", seedValue, &err)) << err;

    auto* mu = w.GetComponent<MatUserV2>(e);
    ASSERT_NE(mu, nullptr);
    ASSERT_NE(mu->guid[0], '\0') << "seed didn't populate the slot";

    // Walk the schema's references and feed each (prop, "0") back through
    // ApplyProperty. If the visitor emits a case the schema doesn't accept,
    // the call silently succeeds-without-clearing — caught by the post-check.
    bool visited = false;
    schema->EnumerateAssetReferences(w, e,
                                     [&](const GUID&, AssetType, std::string_view, std::string_view propertyName)
                                     {
                                         visited = true;
                                         std::string clearErr;
                                         EXPECT_TRUE(schema->ApplyProperty(w, e, ctx, propertyName, "0", &clearErr))
                                             << "ApplyProperty rejected '" << propertyName << "': " << clearErr;
                                     });
    EXPECT_TRUE(visited) << "EnumerateAssetReferences didn't visit the seeded slot";

    auto* after = w.GetComponent<MatUserV2>(e);
    ASSERT_NE(after, nullptr);
    EXPECT_EQ(after->guid[0], '\0')
        << "Slot still populated after ApplyProperty(prop, '0') — case-mismatch?";
}

// MeshRenderer has no lodGroupId field: the line is a load-report row and the renderer loads.
TEST(SceneIO, Load_MeshRendererLodGroupIdIsAnUnknownFieldRow)
{
    const auto scenePath = MakeTempPath("meshrenderer_lodgroupid.scene");
    const std::string src =
        "[scene name=\"LodGroupId\" version=1]\n"
        "\n"
        "[entity id=\"lod\"]\n"
        "MeshRenderer.shadowCasting = Off\n"
        "MeshRenderer.lodGroupId = 7\n";

    ECS::World w;
    const Scene::SceneDegradation report = LoadSceneTextWithReport(w, scenePath, src);
    ExpectOnlyUnknownFieldRows(report, scenePath, "lod", "MeshRenderer", {{"lodGroupId", 5}});
    const auto* mr = w.GetComponent<Components::MeshRenderer>(FindByTag(w, "lod"));
    ASSERT_NE(mr, nullptr);
    EXPECT_EQ(mr->shadowCasting, Components::ShadowCasting::Off);
}

// MeshRenderer has no castShadows field: the line is an unknown-field row, the renderer keeps the
// default On, and the block's other lines apply.
TEST(SceneIO, Load_MeshRendererCastShadowsIsAnUnknownFieldRow)
{
    const auto scenePath = MakeTempPath("meshrenderer_castshadows.scene");
    const std::string src =
        "[scene name=\"CastShadows\" version=1]\n"
        "\n"
        "[entity id=\"old\"]\n"
        "MeshRenderer.castShadows = false\n"
        "MeshRenderer.receiveShadows = false\n";

    ECS::World w;
    const Scene::SceneDegradation report = LoadSceneTextWithReport(w, scenePath, src);
    ExpectOnlyUnknownFieldRows(report, scenePath, "old", "MeshRenderer", {{"castShadows", 4}});
    const auto* mr = w.GetComponent<Components::MeshRenderer>(FindByTag(w, "old"));
    ASSERT_NE(mr, nullptr);
    EXPECT_EQ(mr->shadowCasting, Components::ShadowCasting::On);
    EXPECT_FALSE(mr->receiveShadows);
}

// The Scene View eye is editor view state: an entity hidden by it, itself or through a parent,
// saves without any trace of the eye, and the reloaded scene shows it again.
TEST(SceneIO, TheSceneViewEyeIsNeverSaved)
{
    const auto scenePath = MakeTempPath("sceneview_eye.scene");
    ECS::World w1;
    const ECS::EntityHandle e = w1.CreateEntity();
    w1.AddComponentImmediate(e, Components::MakeSceneEntityTag("e"));
    w1.AddComponentImmediate(e, Components::MeshRenderer{});
    w1.AddComponentImmediate(e, Components::SceneViewHidden{});
    w1.AddComponentImmediate(e, Components::SceneViewHiddenInHierarchy{});
    const auto writeResult = Scene::WriteSceneFile(w1, scenePath, Scene::SceneWriteOptions{});
    ASSERT_TRUE(writeResult) << writeResult.Error->message;

    std::string saved;
    ASSERT_TRUE(ReadFile(scenePath, saved));
    EXPECT_NE(saved.find("[entity id=\"e\"]"), std::string::npos) << saved;
    EXPECT_EQ(saved.find("SceneViewHidden"), std::string::npos) << saved;

    ECS::World w2;
    const auto readResult = Scene::ReadSceneInto(w2, scenePath, Scene::SceneReadOptions{});
    ASSERT_TRUE(readResult)
        << readResult.Error->message;
    const ECS::EntityHandle loaded = FindByTag(w2, "e");
    ASSERT_TRUE(w2.IsValid(loaded));
    EXPECT_FALSE(w2.HasComponent<Components::SceneViewHidden>(loaded));
    EXPECT_FALSE(w2.HasComponent<Components::SceneViewHiddenInHierarchy>(loaded));
}

// Each Shadow Casting mode saves as its name and loads back.
TEST(SceneIO, MeshRendererShadowCastingRoundTripsByName)
{
    const auto scenePath = MakeTempPath("meshrenderer_shadowcasting.scene");
    const Components::ShadowCasting modes[] = {Components::ShadowCasting::Off, Components::ShadowCasting::On,
                                               Components::ShadowCasting::ShadowsOnly};
    ECS::World w1;
    for (const Components::ShadowCasting mode : modes)
    {
        const ECS::EntityHandle e = w1.CreateEntity();
        w1.AddComponentImmediate(e, Components::MakeSceneEntityTag(std::format("m{}", static_cast<int>(mode))));
        Components::MeshRenderer mr{};
        mr.shadowCasting = mode;
        w1.AddComponentImmediate(e, mr);
    }
    const auto writeResult = Scene::WriteSceneFile(w1, scenePath, Scene::SceneWriteOptions{});
    ASSERT_TRUE(writeResult) << writeResult.Error->message;

    std::string saved;
    ASSERT_TRUE(ReadFile(scenePath, saved));
    EXPECT_NE(saved.find("MeshRenderer.shadowCasting = ShadowsOnly\n"), std::string::npos) << saved;
    EXPECT_EQ(saved.find("castShadows"), std::string::npos) << saved;

    ECS::World w2;
    const auto readResult = Scene::ReadSceneInto(w2, scenePath, Scene::SceneReadOptions{});
    ASSERT_TRUE(readResult)
        << readResult.Error->message;
    for (const Components::ShadowCasting mode : modes)
    {
        const std::string tag{'m', static_cast<char>('0' + static_cast<int>(mode))};
        const auto* mr = w2.GetComponent<Components::MeshRenderer>(FindByTag(w2, tag));
        ASSERT_NE(mr, nullptr) << tag;
        EXPECT_EQ(mr->shadowCasting, mode) << tag;
    }
}

// LODGroup has no lodCount or threshold fields: each line is a load-report row, and bias applies.
TEST(SceneIO, Load_LODGroupLodCountAndThresholdsAreUnknownFieldRows)
{
    const auto scenePath = MakeTempPath("lodgroup_thresholds.scene");
    const std::string src =
        "[scene name=\"LodThresholds\" version=1]\n"
        "\n"
        "[entity id=\"lod\"]\n"
        "LODGroup.bias = 0.5\n"
        "LODGroup.lodCount = 3\n"
        "LODGroup.threshold0 = 0.6\n"
        "LODGroup.threshold1 = 0.3\n";

    ECS::World w;
    const Scene::SceneDegradation report = LoadSceneTextWithReport(w, scenePath, src);
    ExpectOnlyUnknownFieldRows(report, scenePath, "lod", "LODGroup",
                               {{"lodCount", 5}, {"threshold0", 6}, {"threshold1", 7}});
    const auto* lg = w.GetComponent<Components::LODGroup>(FindByTag(w, "lod"));
    ASSERT_NE(lg, nullptr);
    EXPECT_FLOAT_EQ(lg->Bias, 0.5f);
}

// PhysicsColliderOwner saves no field, so every key in its block is a load-report row.
TEST(SceneIO, Load_PhysicsColliderOwnerKeyIsAnUnknownFieldRow)
{
    const auto scenePath = MakeTempPath("collider_owner_key.scene");
    const std::string src =
        "[scene name=\"ColliderOwner\" version=1]\n"
        "\n"
        "[entity id=\"owner\"]\n"
        "PhysicsColliderOwner.owner = 3\n";

    ECS::World w;
    const Scene::SceneDegradation report = LoadSceneTextWithReport(w, scenePath, src);
    ExpectOnlyUnknownFieldRows(report, scenePath, "owner", "PhysicsColliderOwner", {{"owner", 4}});
}

// The load report's message for a body line that is not an assignment, quoting `quoted`.
static std::string NotAnAssignmentMessage(const std::string& quoted)
{
    return "'" + quoted + "' is not an assignment: write it as Component.field = value, or delete the line";
}

// A body line that is neither "Component.field = value" nor a bare identifier is a load-report row
// with its file, its line and the form a line takes, in an entity and in a prefab instance, and the
// rest loads. A long line is quoted up to 80 bytes and "...". The rows come in line order.
TEST(SceneIO, Load_ALineThatIsNotAnAssignmentIsALoadReportRow)
{
    ASSERT_TRUE(WriteFile(MakeTempPath("not_an_assignment.prefab"),
                          "[prefab name=\"BP\" version=1]\n"
                          "\n"
                          "[entity id=\"root\"]\n"
                          "Name.value = \"BP\"\n"));
    const auto scenePath = MakeTempPath("not_an_assignment.scene");
    const std::string longLine = std::string(100, 'x') + ' ' + std::string(99, 'x');
    const std::string src =
        "[scene name=\"NotAnAssignment\" version=1]\n"
        "[resource id=\"bp\" path=\"not_an_assignment.prefab\"]\n"
        "\n"
        "[entity id=\"lines\"]\n"
        "SkyEnvironment = 1\n"
        "SkyEnvironment. = 1\n"
        ".Latitude = 1\n"
        "SkyEnvironment.Latitude\n" +
        longLine + "\n"
        "SkyEnvironment.Latitud = 1\n"
        "SkyEnvironment.Latitude = -45\n"
        "\n"
        "[prefab id=\"inst\" source=\"bp\"]\n"
        "Transform.position\n";

    ECS::World w;
    const Scene::SceneDegradation report = LoadSceneTextWithReport(w, scenePath, src);
    struct Row
    {
        const char* EntityId;
        int Line;
        std::string Message;
    };
    const Row expected[] = {{"lines", 5, NotAnAssignmentMessage("SkyEnvironment = 1")},
                            {"lines", 6, NotAnAssignmentMessage("SkyEnvironment. = 1")},
                            {"lines", 7, NotAnAssignmentMessage(".Latitude = 1")},
                            {"lines", 8, NotAnAssignmentMessage("SkyEnvironment.Latitude")},
                            {"lines", 9, NotAnAssignmentMessage(std::string(80, 'x') + "...")},
                            {"lines", 10, Scene::UnknownFieldMessage("SkyEnvironment", "Latitud")},
                            {"inst", 14, NotAnAssignmentMessage("Transform.position")}};
    ASSERT_EQ(report.skips.size(), std::size(expected));
    for (std::size_t i = 0; i < std::size(expected); ++i)
    {
        const Scene::SceneDegradation::Skip& skip = report.skips[i];
        EXPECT_EQ(skip.entityId, expected[i].EntityId) << i;
        EXPECT_EQ(skip.file, scenePath) << i;
        EXPECT_EQ(skip.line, expected[i].Line) << i;
        EXPECT_FALSE(skip.preserved) << i;
        EXPECT_EQ(skip.message, expected[i].Message) << i;
    }
    const auto* sky = w.GetComponent<Components::SkyEnvironment>(FindByTag(w, "lines"));
    ASSERT_NE(sky, nullptr);
    EXPECT_FLOAT_EQ(sky->Latitude, -45.0f);
    EXPECT_TRUE(FindByTag(w, "inst").IsValid());
}

// The lines below a header belong to its object. A header that lost its ']', as after a conflict that a person joined by
// hand, must not give them to the object before it. Scenes, prefabs and saved games have one reader.
TEST(SceneIO, Load_AHeaderWithoutItsEndStopsTheLoad)
{
    const std::string objects = "\n"
                                "[entity id=\"door\"]\n"
                                "Name.value = \"Door\"\n"
                                "\n"
                                "[entity id=\"stove\"\n"
                                "Name.value = \"Stove\"\n";
    for (const char* type : {"scene", "prefab"})
    {
        SCOPED_TRACE(type);
        const auto path = MakeTempPath(std::format("header_without_its_end.{}", type).c_str());
        ASSERT_TRUE(WriteFile(path, std::format("[{} name=\"House\" version=1]\n", type) + objects));
        ECS::World w;
        const auto result = Scene::ReadSceneInto(w, path, Scene::SceneReadOptions{});
        ASSERT_FALSE(result) << "the door has the name of the stove";
        EXPECT_EQ(result.Error->file, path);
        EXPECT_EQ(result.Error->line, 6);
        EXPECT_EQ(result.Error->message,
                  "The section header at line 6 does not end with ']'. Correct the line, then load again");
        EXPECT_EQ(w.GetEntityCount(), 0u);
    }
}

// The save of a text with a line break puts the rest of the text on lines of their own. Such a line can begin with '[',
// also with the name of a section, and is no header: a player cannot repair a saved game that does not load.
TEST(SceneIO, Load_TheRestOfATextAfterABracketStopsNoLoad)
{
    ECS::World w;
    const Scene::SceneDegradation report = LoadSceneTextWithReport(w, MakeTempPath("text_after_a_bracket.scene"),
                                                                   "[scene name=\"House\" version=1]\n"
                                                                   "\n"
                                                                   "[entity id=\"door\"]\n"
                                                                   "Name.value = \"Door\n"
                                                                   "[E] to open\"\n"
                                                                   "[Scene 2] The door\"\n"
                                                                   "\n"
                                                                   "[entity id=\"stove\"]\n"
                                                                   "Name.value = \"Stove\"\n");
    ASSERT_EQ(report.skips.size(), 3u);
    EXPECT_EQ(report.skips[1].line, 5);
    EXPECT_EQ(report.skips[1].message, NotAnAssignmentMessage("[E] to open\""));
    EXPECT_EQ(report.skips[2].line, 6);
    EXPECT_EQ(report.skips[2].message, NotAnAssignmentMessage("[Scene 2] The door\""));
    EXPECT_TRUE(FindByTag(w, "door").IsValid());
    EXPECT_TRUE(FindByTag(w, "stove").IsValid());
}

// Every hand-written schema reports a field name its component does not have through
// ReportUnknownField: in a scene load the name goes to the load report and the apply succeeds;
// outside a load the apply is refused with the one message.
TEST(SceneIO, EverySchemaReportsAnUnknownFieldWithTheOneMessage)
{
    Scene::EnsureBuiltInSchemasRegistered();
    Scene::EnsureTerrainSceneSchemasRegistered();
    Scene::EnsureTerrainGrassSceneSchemasRegistered();
    // The Markup schema refuses every line until a MarkupService runs; the editor starts one before it
    // loads a scene.
    const bool startedMarkup = !MarkupECS::MarkupService::IsInitialized();
    if (startedMarkup)
        MarkupECS::MarkupService::Initialize();
    constexpr std::string_view kKey = "nosuchfield";
    const std::vector<const Scene::ISceneComponentSchema*> schemas = Scene::SceneSchemaRegistry::GetAllSorted();
    ASSERT_GT(schemas.size(), 50u);
    for (const Scene::ISceneComponentSchema* schema : schemas)
    {
        const std::string name(schema->GetComponentName());
        ECS::World w;
        const ECS::EntityHandle e = w.CreateEntity();

        std::vector<std::string> unknownFields;
        Scene::SceneReadContext inLoad{};
        inLoad.UnknownFields = &unknownFields;
        std::string error;
        EXPECT_TRUE(schema->ApplyProperty(w, e, inLoad, kKey, "1", &error)) << name << ": " << error;
        EXPECT_EQ(unknownFields, std::vector<std::string>{std::string(kKey)}) << name;

        error.clear();
        EXPECT_FALSE(schema->ApplyProperty(w, e, Scene::SceneReadContext{}, kKey, "1", &error)) << name;
        EXPECT_EQ(error, Scene::UnknownFieldMessage(name, kKey)) << name;
    }
    if (startedMarkup)
        MarkupECS::MarkupService::Shutdown();
}

// The submesh-by-name selector saves as the NAME, never as its hash: the name is
// what a future build can re-hash, so changing HashMeshName re-keys the binding
// instead of orphaning it.
TEST(SceneIO, MeshRenderer_MeshNameSavesAsStringAndRoundTrips)
{
    const auto scenePath = MakeTempPath("meshname_roundtrip.scene");

    const StringId nameId = Engine::Renderer::InternMeshName("Seat");
    ASSERT_NE(nameId, 0u);

    ECS::World w1;
    const ECS::EntityHandle e = w1.CreateEntity();
    ASSERT_TRUE(e.IsValid());
    w1.AddComponentImmediate(e, Components::MakeSceneEntityTag("mn"));
    Components::MeshRenderer mr{};
    mr.MeshNameId = nameId;
    w1.AddComponentImmediate(e, mr);
    ASSERT_TRUE(Scene::WriteSceneFile(w1, scenePath, Scene::SceneWriteOptions{}));

    std::string body;
    ASSERT_TRUE(ReadFile(scenePath, body));
    EXPECT_NE(body.find("MeshRenderer.meshName = \"Seat\""), std::string::npos);
    EXPECT_EQ(body.find("meshNameHash"), std::string::npos) << "the raw hash form must not be written";

    ECS::World w2;
    ASSERT_TRUE(Scene::ReadSceneInto(w2, scenePath, Scene::SceneReadOptions{}));
    auto e2 = FindByTag(w2, "mn");
    ASSERT_TRUE(e2.IsValid());
    auto* mr2 = w2.GetComponent<Components::MeshRenderer>(e2);
    ASSERT_NE(mr2, nullptr);
    EXPECT_EQ(mr2->MeshNameId, nameId);
}

// Scenes saved before the selector became a name carry `meshNameHash`. Loading
// one must still set the selector, so such a scene keeps binding for as long as
// HashMeshName still produces that number.
TEST(SceneIO, MeshRenderer_LegacyMeshNameHashStillLoads)
{
    const auto scenePath = MakeTempPath("meshname_legacy_hash.scene");

    // A pre-existing hash-form file, verbatim. The literal hash is what the
    // engine of the day wrote for "Seat"; the loader must take the number as
    // given and must not require it to match anything it can recompute.
    const StringId legacyId = Components::HashMeshName("Seat");
    ASSERT_NE(legacyId, 0u);
    const std::string body =
        "[scene name=\"legacy\" version=1]\n"
        "\n"
        "[entity id=\"mnlegacy\"]\n"
        "MeshRenderer.meshId = 0\n"
        "MeshRenderer.meshNameHash = " + std::to_string(legacyId) + "\n"
        "MeshRenderer.enabled = true\n";
    ASSERT_TRUE(WriteFile(scenePath, body));

    ECS::World w;
    ASSERT_TRUE(Scene::ReadSceneInto(w, scenePath, Scene::SceneReadOptions{}));
    auto e = FindByTag(w, "mnlegacy");
    ASSERT_TRUE(e.IsValid());
    auto* mr = w.GetComponent<Components::MeshRenderer>(e);
    ASSERT_NE(mr, nullptr);
    EXPECT_EQ(mr->MeshNameId, legacyId);
}

// A scene's `meshNameHash` binds only while HashMeshName gives the number it holds, so
// these values stay: FNV-1a 64 of the name with A to Z folded and an interior "_LOD<N>" removed.
TEST(SceneIO, MeshRenderer_MeshNameHashKeepsItsValues)
{
    EXPECT_EQ(Components::HashMeshName("SEAT"), 3245108620458275816ull);
    EXPECT_EQ(Components::HashMeshName(""), 14695981039346656037ull);
    EXPECT_EQ(Components::HashMeshName("Caf\xC3\x89_Table"), 18096791024904672182ull);
    EXPECT_EQ(Components::HashMeshName("Tree_LOD1_1"), 15340881559090272637ull) << "the name without its token";
    EXPECT_EQ(Components::HashMeshName("Tree_LoD12_3"), 15340879360067016215ull) << "the token in any case";
    EXPECT_EQ(Components::HashMeshName("Tree_LOD_1"), 15208501131942802309ull) << "no digits, no token";
    EXPECT_EQ(Components::HashMeshName("Torso_LOD1"), 14541742397925672207ull) << "a trailing token stays";
}

// A hash-form selector that is valid but has not bound yet (a save before
// SceneBuildPump reaches the entity, or with the model missing) has no name to
// write. The save must keep the selector in the form the loader reads rather
// than drop it: dropping it binds submesh 0 forever with only a log line.
TEST(SceneIO, MeshRenderer_ValidHashSelectorSurvivesSaveBeforeBinding)
{
    const auto scenePath = MakeTempPath("meshname_hash_unbound.scene");

    // Never interned in this process: the id only ever arrives as a number.
    constexpr const char* kNeverBoundName = "SM_NeverBound_Unique_7731";
    const StringId id = Components::HashMeshName(kNeverBoundName);
    ASSERT_TRUE(Engine::Renderer::FindMeshName(id).empty()) << "precondition: no name known";
    const std::string body =
        "[scene name=\"unbound\" version=1]\n"
        "\n"
        "[entity id=\"mnunbound\"]\n"
        "MeshRenderer.meshId = 0\n"
        "MeshRenderer.meshNameHash = " + std::to_string(id) + "\n"
        "MeshRenderer.enabled = true\n";
    ASSERT_TRUE(WriteFile(scenePath, body));

    ECS::World w;
    ASSERT_TRUE(Scene::ReadSceneInto(w, scenePath, Scene::SceneReadOptions{}));
    auto e = FindByTag(w, "mnunbound");
    ASSERT_TRUE(e.IsValid());
    ASSERT_EQ(w.GetComponent<Components::MeshRenderer>(e)->MeshNameId, id);

    const auto resavedPath = MakeTempPath("meshname_hash_unbound_resaved.scene");
    ASSERT_TRUE(Scene::WriteSceneFile(w, resavedPath, Scene::SceneWriteOptions{}));
    std::string resaved;
    ASSERT_TRUE(ReadFile(resavedPath, resaved));
    EXPECT_NE(resaved.find("MeshRenderer.meshNameHash = " + std::to_string(id)), std::string::npos)
        << "an unbound selector is written back as the hash it arrived as:\n" << resaved;

    ECS::World w2;
    ASSERT_TRUE(Scene::ReadSceneInto(w2, resavedPath, Scene::SceneReadOptions{}));
    auto e2 = FindByTag(w2, "mnunbound");
    ASSERT_TRUE(e2.IsValid());
    EXPECT_EQ(w2.GetComponent<Components::MeshRenderer>(e2)->MeshNameId, id)
        << "the selector survives load/save/load with no bind in between";
}

// The #1671 case. A scene authored before HashMeshName folded an interior
// "_LOD<N>" token stored the name `..._LOD1_0`. Because the name — not a hash —
// is what the file carries, the load re-derives the id with today's function and
// it equals the id of every other level's spelling of the same part. A file that
// had stored the PRE-FOLD hash instead would carry a number today's function
// never produces, which is the orphaning this form removes.
TEST(SceneIO, MeshRenderer_PreFoldMeshNameRehashesToTodaysId)
{
    const auto scenePath = MakeTempPath("meshname_prefold.scene");

    constexpr const char* kAuthoredBeforeFold = "SM_Farm_GenTree_A_FullTree_01_LOD1_0";
    const std::string body =
        "[scene name=\"prefold\" version=1]\n"
        "\n"
        "[entity id=\"mnfold\"]\n"
        "MeshRenderer.meshId = 0\n"
        "MeshRenderer.meshName = \"" + std::string(kAuthoredBeforeFold) + "\"\n"
        "MeshRenderer.enabled = true\n";
    ASSERT_TRUE(WriteFile(scenePath, body));

    ECS::World w;
    ASSERT_TRUE(Scene::ReadSceneInto(w, scenePath, Scene::SceneReadOptions{}));
    auto e = FindByTag(w, "mnfold");
    ASSERT_TRUE(e.IsValid());
    auto* mr = w.GetComponent<Components::MeshRenderer>(e);
    ASSERT_NE(mr, nullptr);

    // Derived at load with the current function...
    EXPECT_EQ(mr->MeshNameId, Components::HashMeshName(kAuthoredBeforeFold));
    // ...which, post-fold, is the same id the LOD0 spelling of that part yields.
    EXPECT_EQ(mr->MeshNameId, Components::HashMeshName("SM_Farm_GenTree_A_FullTree_01_LOD0_0"));

    // Saving writes the name back, so the next hash change re-keys it again.
    const auto resavedPath = MakeTempPath("meshname_prefold_resaved.scene");
    ASSERT_TRUE(Scene::WriteSceneFile(w, resavedPath, Scene::SceneWriteOptions{}));
    std::string resaved;
    ASSERT_TRUE(ReadFile(resavedPath, resaved));
    EXPECT_NE(resaved.find("MeshRenderer.meshName = \""), std::string::npos);
    EXPECT_EQ(resaved.find("meshNameHash"), std::string::npos);
}

// `MeshRenderer.meshName = "..."` (the importer-authored form) hashes into
// MeshNameId with ASCII case folded, so importer/DCC casing never blocks a
// submesh match.
TEST(SceneIO, MeshRenderer_MeshNameAuthoredCaseFolded)
{
    const auto scenePath = MakeTempPath("meshname_authored.scene");

    ECS::World w1;
    const ECS::EntityHandle e = w1.CreateEntity();
    ASSERT_TRUE(e.IsValid());
    w1.AddComponentImmediate(e, Components::MakeSceneEntityTag("mn2"));
    Components::MeshRenderer mr{}; // MeshNameId left 0 so no selector line is written.
    w1.AddComponentImmediate(e, mr);
    ASSERT_TRUE(Scene::WriteSceneFile(w1, scenePath, Scene::SceneWriteOptions{}));

    // Inject the human-authored string form an importer emits.
    std::string body;
    ASSERT_TRUE(ReadFile(scenePath, body));
    std::istringstream iss(body);
    std::ostringstream oss;
    for (std::string line; std::getline(iss, line);)
    {
        oss << line << "\n";
        if (line.find("MeshRenderer.shadowCasting") != std::string::npos)
            oss << "MeshRenderer.meshName = \"SEAT\"\n";
    }
    ASSERT_TRUE(WriteFile(scenePath, oss.str()));

    ECS::World w2;
    ASSERT_TRUE(Scene::ReadSceneInto(w2, scenePath, Scene::SceneReadOptions{}));
    auto e2 = FindByTag(w2, "mn2");
    ASSERT_TRUE(e2.IsValid());
    auto* mr2 = w2.GetComponent<Components::MeshRenderer>(e2);
    ASSERT_NE(mr2, nullptr);
    EXPECT_EQ(mr2->MeshNameId, Components::HashMeshName("seat"));
    EXPECT_EQ(Components::HashMeshName("SEAT"), Components::HashMeshName("seat"));
}

TEST(ProjectPackagesManifest, DisableCreatesMissingManifest)
{
    const std::filesystem::path projectRoot =
        MakeTempPath("missing_package_manifest_project");
    std::error_code ec;
    std::filesystem::remove_all(projectRoot, ec);
    const std::filesystem::path manifestFile =
        projectRoot / "Packages" / "manifest.json";

    std::string error;
    ASSERT_TRUE(SetPackageDisabledInProjectManifest(
        manifestFile, "film-simulation", true, error)) << error;
    EXPECT_TRUE(std::filesystem::is_regular_file(manifestFile));

    ProjectPackagesManifest manifest;
    ASSERT_TRUE(TryLoadProjectPackagesManifest(manifestFile, manifest, error)) << error;
    EXPECT_EQ(manifest.Disabled.count("film-simulation"), 1u);

    ASSERT_TRUE(SetPackageDisabledInProjectManifest(
        manifestFile, "film-simulation", false, error)) << error;
    ASSERT_TRUE(TryLoadProjectPackagesManifest(manifestFile, manifest, error)) << error;
    EXPECT_TRUE(manifest.Disabled.empty());
}

// Phase split of the main-thread load. The single "parse+instantiate" number a
// caller can measure from outside cannot say which phase dominates, and a
// delta-based reload can only ever skip the instantiate half — so the split is
// what makes that trade-off falsifiable rather than a matter of opinion.
TEST(SceneIO, LoadTimings_ReportEveryPhaseAndSumToTheWhole)
{
    const auto scenePath = MakeTempPath("timings.scene");
    std::string src = "[scene name=\"Timings\" version=1]\n";
    for (int i = 0; i < 200; ++i)
    {
        src += "\n[entity id=\"e_" + std::to_string(i) + "\"]\n";
        src += "Transform.position = (0, 0, 0)\n";
        src += "Transform.rotation = (0, 0, 0, 1)\n";
        src += "Transform.scale = (1, 1, 1)\n";
    }
    ASSERT_TRUE(WriteFile(scenePath, src));

    ECS::World world;
    Scene::SceneInstantiateOptions opts{};
    opts.ClearWorldFirst = true;

    const auto t0 = std::chrono::steady_clock::now();
    const Scene::SceneInstantiateResult readResult = Scene::ReadSceneInto(world, scenePath, {}, opts);
    const double wholeMs =
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    ASSERT_TRUE(readResult);
    const Scene::SceneReadTimings& timings = readResult.Timings;

    // Every phase ran, so none may be left at its zero initializer, and none is
    // negative (which is what a mis-ordered mark would produce).
    EXPECT_GT(timings.ParseMs, 0.0);
    EXPECT_GT(timings.InstantiateMs, 0.0);
    EXPECT_GE(timings.ReadMs, 0.0);
    EXPECT_GE(timings.ValidateMs, 0.0);
    EXPECT_GE(timings.ClearMs, 0.0);

    // The phases partition the call: their sum cannot exceed what the caller
    // measured around it. This is the assertion that catches a phase double
    // counted or a mark left in the wrong place.
    const double sum = timings.ReadMs + timings.ParseMs + timings.ValidateMs + timings.SourcesMs +
                       timings.ClearMs + timings.InstantiateMs;
    EXPECT_LE(sum, wholeMs + 1.0) << "phases overlap or are double counted";
}

// An additive load never clears, so that phase must stay at zero rather than
// absorbing a neighbouring phase's time.
TEST(SceneIO, LoadTimings_AdditiveLoadReportsNoClearPhase)
{
    const auto scenePath = MakeTempPath("timings_additive.scene");
    ASSERT_TRUE(WriteFile(scenePath,
                          "[scene name=\"Add\" version=1]\n"
                          "\n[entity id=\"a\"]\n"
                          "Transform.position = (0, 0, 0)\n"));

    ECS::World world;
    Scene::SceneInstantiateOptions opts{};
    opts.ClearWorldFirst = false;

    const Scene::SceneInstantiateResult readResult = Scene::ReadSceneInto(world, scenePath, {}, opts);
    ASSERT_TRUE(readResult);
    const Scene::SceneReadTimings& timings = readResult.Timings;
    EXPECT_EQ(timings.ClearMs, 0.0);
    EXPECT_GT(timings.InstantiateMs, 0.0);
}

// The sun-colour day keys are retired: the sun's colour is the atmosphere's transmittance now, and
// an authored ramp on top of it reddened the sky's own scattering a second time. The defect was
// WHERE the ramp landed, not that an artistic tint exists, so the values are not dropped — they
// convert onto SunTintKeys, which is applied once, at the source, ahead of the atmosphere.
//
// Only the DAY keys convert. Midnight/Dawn encoded absolute LEVELS (the old midnight default 0.0048
// WAS the night's brightness, which the moon's colour carries now), so reading them as multipliers
// would invert intent — and the tint no longer touches the moon at all. They are dropped, with the
// authored value named in the notice. For Midday/Sunset:
//   * a key holding the old default was never art direction, and becomes white (no tint);
//   * an authored key carries its value across.
// A scene written before the retirement must still load, with the keys named and shed on the next
// save, because the alternative is a tolerant loader carrying dead text forward forever.
//
// This test owns the SkyEnvironment.SunColor* keys within this binary. The warn-once set is a
// process static, so a second test loading these keys would silently turn the count assertions
// below into zero-vs-one noise; put new coverage for them here rather than in a sibling — which is
// why the authored-ramp half lives in this test body rather than in one of its own.
TEST(SceneIO, Load_RetiredSkySunColorKeysConvertToSunTintAndResaveClean)
{
    const auto scenePath = MakeTempPath("sky_sun_color_keys.scene");

    const std::string src =
        "[scene name=\"SunKeys\" version=1]\n"
        "\n"
        "[entity id=\"sky\"]\n"
        "SkyEnvironment.Enabled = true\n"
        "SkyEnvironment.TimeOfDayHours = 17\n"
        "SkyEnvironment.SunColorMidnight = (0.004776953, 0.005181517, 0.006048833)\n"
        "SkyEnvironment.SunColorDawn = (0.2746773, 0.14412847, 0.099898726)\n"
        "SkyEnvironment.SunColorMidday = (1, 1, 1)\n"
        "SkyEnvironment.SunColorSunset = (1, 0.1651322, 0.49102086)\n"
        "SkyEnvironment.IblIntensity = 0.75\n";
    ASSERT_TRUE(WriteFile(scenePath, src));

    std::vector<std::string> logLines;
    ScopedEngineLogCapture capture(&logLines);

    // Positive control on the instrument. A capture that sees nothing is indistinguishable from a
    // notice that was never emitted, and the second reading is the one that would quietly pass a
    // broken retirement. Prove the sink is live BEFORE reading a zero out of it.
    Logger::Log::Warning("SceneIO sky log-capture self test");
    Logger::Log::Flush();
    ASSERT_EQ(CountLinesContaining(logLines, "SceneIO sky log-capture self test"), 1u)
        << "the log capture is not receiving engine warnings — every count below would be a "
           "false zero";
    capture.Clear();

    ECS::World w;
    const auto readResult = Scene::ReadSceneInto(w, scenePath, Scene::SceneReadOptions{});
    ASSERT_TRUE(readResult)
        << readResult.Error->message;
    Logger::Log::Flush();

    // One notice per retired key, each naming the key as the FILE spells it and saying what to do.
    std::string dump;
    for (const auto& l : logLines) dump += "\n  | " + l;
    EXPECT_EQ(CountLinesContaining(logLines, "SkyEnvironment.SunColorSunset is retired"), 1u)
        << "captured " << logLines.size() << " line(s):" << dump;
    EXPECT_EQ(CountLinesContaining(logLines, "SkyEnvironment.SunColorMidnight is retired"), 1u);
    EXPECT_EQ(CountLinesContaining(logLines, "SkyEnvironment.SunColorDawn is retired"), 1u);
    EXPECT_EQ(CountLinesContaining(logLines, "SkyEnvironment.SunColorMidday is retired"), 1u);
    const std::string notice = FirstLineContaining(logLines, "SkyEnvironment.SunColorSunset is retired");
    EXPECT_NE(notice.find("converts to white"), std::string::npos) << notice;
    EXPECT_NE(notice.find("never art direction"), std::string::npos) << notice;
    EXPECT_NE(notice.find("Re-save"), std::string::npos) << notice;
    EXPECT_NE(notice.find("transmittance"), std::string::npos) << notice;
    EXPECT_NE(notice.find("SunTint"), std::string::npos) << notice;

    // The properties that still exist survived the load.
    const auto loadedEntity = FindByTag(w, "sky");
    ASSERT_TRUE(loadedEntity.IsValid());
    const auto* sky = w.GetComponent<Components::SkyEnvironment>(loadedEntity);
    ASSERT_NE(sky, nullptr);
    EXPECT_TRUE(ECS::Entity(&w, loadedEntity).IsEnabled<Components::SkyEnvironment>());
    EXPECT_FLOAT_EQ(sky->TimeOfDayHours, 17.0f);
    EXPECT_FLOAT_EQ(sky->IblIntensity, 0.75f);

    // THE DEFAULT RAMP WAS NEVER ART DIRECTION. Every key held the retired default, so every key
    // converts to white and the scene renders the physical sky. This is the case the twelve scenes
    // migrated in this branch were all in.
    const float* defaultRampKeys[4] = {sky->SunTintKeys.Midnight, sky->SunTintKeys.Dawn,
                                       sky->SunTintKeys.Midday, sky->SunTintKeys.Sunset};
    for (const float* key : defaultRampKeys)
        for (int c = 0; c < 3; ++c)
            EXPECT_FLOAT_EQ(key[c], 1.0f) << "default ramp key must convert to white";

    // AN AUTHORED RAMP KEEPS ITS INTENT. Only Sunset was moved off the default here, so only Sunset
    // carries across; the three untouched keys become white rather than dragging the default's
    // near-black midnight onto a tint that would multiply an already-dark moon.
    //
    // No log assertions on this load: the warn-once set is a process static and the keys above
    // already consumed it. The values are the contract; the notice is covered above.
    const auto authoredPath = MakeTempPath("sky_sun_color_keys_authored.scene");
    const std::string authoredSrc =
        "[scene name=\"SunKeysAuthored\" version=1]\n"
        "\n"
        "[entity id=\"sky\"]\n"
        "SkyEnvironment.Enabled = true\n"
        "SkyEnvironment.SunColorMidnight = (0.004776953, 0.005181517, 0.006048833)\n"
        "SkyEnvironment.SunColorDawn = (0.2746773, 0.14412847, 0.099898726)\n"
        "SkyEnvironment.SunColorMidday = (1, 1, 1)\n"
        "SkyEnvironment.SunColorSunset = (1, 0.62, 0.35)\n";
    ASSERT_TRUE(WriteFile(authoredPath, authoredSrc));

    ECS::World authoredWorld;
    const auto readResult2 = Scene::ReadSceneInto(authoredWorld, authoredPath,
                                     Scene::SceneReadOptions{});
    ASSERT_TRUE(readResult2)
        << readResult2.Error->message;
    const auto authoredEntity = FindByTag(authoredWorld, "sky");
    ASSERT_TRUE(authoredEntity.IsValid());
    const auto* authoredSky =
        authoredWorld.GetComponent<Components::SkyEnvironment>(authoredEntity);
    ASSERT_NE(authoredSky, nullptr);
    EXPECT_FLOAT_EQ(authoredSky->SunTintKeys.Sunset[0], 1.0f);
    EXPECT_FLOAT_EQ(authoredSky->SunTintKeys.Sunset[1], 0.62f);
    EXPECT_FLOAT_EQ(authoredSky->SunTintKeys.Sunset[2], 0.35f);
    const float* untouched[3] = {authoredSky->SunTintKeys.Midnight, authoredSky->SunTintKeys.Dawn,
                                 authoredSky->SunTintKeys.Midday};
    for (const float* key : untouched)
        for (int c = 0; c < 3; ++c)
            EXPECT_FLOAT_EQ(key[c], 1.0f) << "an untouched key must not carry the old default";

    // A night key that WAS authored is still dropped, not converted: its value was a level, and the
    // tint is a multiplier that no longer reaches the moon. Loading it must leave the tint white and
    // must not turn 42x brighter than the old default into a 5x darker night.
    const auto nightPath = MakeTempPath("sky_sun_color_keys_night.scene");
    const std::string nightSrc =
        "[scene name=\"SunKeysNight\" version=1]\n"
        "\n"
        "[entity id=\"sky\"]\n"
        "SkyEnvironment.Enabled = true\n"
        "SkyEnvironment.SunColorMidnight = (0.2, 0.2, 0.4)\n";
    ASSERT_TRUE(WriteFile(nightPath, nightSrc));
    ECS::World nightWorld;
    const auto readResult3 = Scene::ReadSceneInto(nightWorld, nightPath,
                                     Scene::SceneReadOptions{});
    ASSERT_TRUE(readResult3)
        << readResult3.Error->message;
    const auto nightEntity = FindByTag(nightWorld, "sky");
    ASSERT_TRUE(nightEntity.IsValid());
    const auto* nightSky = nightWorld.GetComponent<Components::SkyEnvironment>(nightEntity);
    ASSERT_NE(nightSky, nullptr);
    for (int c = 0; c < 3; ++c)
        EXPECT_FLOAT_EQ(nightSky->SunTintKeys.Midnight[c], 1.0f)
            << "an authored night LEVEL must be dropped, never reinterpreted as a multiplier";

    // Warn ONCE per process: a second load of the same scene is silent.
    capture.Clear();
    ECS::World w2;
    const auto readResult4 = Scene::ReadSceneInto(w2, scenePath, Scene::SceneReadOptions{});
    ASSERT_TRUE(readResult4)
        << readResult4.Error->message;
    Logger::Log::Flush();
    EXPECT_EQ(CountLinesContaining(logLines, "is retired"), 0u);

    // And the round trip is clean: re-saving sheds the retired name and stores the converted value
    // under the new one, so the file stops carrying dead text.
    const auto resavedPath = MakeTempPath("sky_sun_color_keys_resaved.scene");
    ASSERT_TRUE(Scene::WriteSceneFile(authoredWorld, resavedPath, Scene::SceneWriteOptions{}));
    std::string resaved;
    ASSERT_TRUE(ReadFile(resavedPath, resaved));
    EXPECT_EQ(resaved.find("SkyEnvironment.SunColor"), std::string::npos);
    EXPECT_NE(resaved.find("SkyEnvironment.SunTintSunset = (1, 0.62, 0.35)"), std::string::npos)
        << resaved.substr(0, 2000);
    EXPECT_NE(resaved.find("SkyEnvironment.SunTintMidday = (1, 1, 1)"), std::string::npos);
}

TEST(SceneIO, ParticleRendererAndBudgetRoundTrip)
{
    const auto scenePath = MakeTempPath("particle_rendering.scene");
    ECS::World source;
    const auto entity = source.CreateEntity();
    source.AddComponentImmediate(entity, Components::MakeSceneEntityTag("fx"));
    source.AddComponentImmediate(entity, Components::ParticleEmitter3D{});
    Components::ParticleRenderer renderer;
    renderer.Lighting = Components::ParticleLightingMode::Lit;
    renderer.Columns = 8;
    renderer.Rows = 4;
    renderer.FrameCount = 30;
    renderer.FrameRate = 12.5f;
    renderer.StartFrame = 3.25f;
    renderer.Loop = false;
    renderer.BlendFrames = false;
    renderer.VelocityStretch = 0.75f;
    renderer.TrailFadeOverLength = true;
    renderer.ThinningStart = 20;
    renderer.ThinningEnd = 40;
    renderer.RenderLayers = GameEngine::Rendering::RenderLayerMask::FromLayer(2);
    renderer.Billboard = Components::ParticleBillboard::FaceCameraYAlongVelocity;
    renderer.DrawOrder = Components::ParticleDrawOrder::ViewDepth;
    renderer.EmissionIntensity = 12.0f;
    renderer.EmissionColor = {0.8f, 0.4f, 0.1f, 0.75f};
    const GUID emission = GUID::Derive(GUID::Null(), "emission-particle-test");
    const GUID sheet = GUID::Derive(GUID::Null(), "sheet-particle-test");
    const GUID mesh = GUID::Derive(GUID::Null(), "particle/mesh1");
    renderer.EmissionTexture.Set(emission);
    renderer.Sheet.Set(sheet);
    renderer.Meshes[1].Set(mesh);
    source.AddComponentImmediate(entity, renderer);
    source.AddComponentImmediate(entity, Components::ParticleWorldSettings{1200});
    source.AddComponentImmediate(entity, Components::ParticlePlayback{});
    ASSERT_TRUE(Scene::WriteSceneFile(source, scenePath, Scene::SceneWriteOptions{}));
    std::string saved;
    ASSERT_TRUE(ReadFile(scenePath, saved));
    EXPECT_NE(saved.find("ParticleRenderer.Lighting = Lit"), std::string::npos) << saved;
    EXPECT_NE(saved.find("ParticleRenderer.Sheet = "), std::string::npos) << saved;
    EXPECT_NE(saved.find("ParticleRenderer.RenderLayers = [2]"), std::string::npos) << saved;
    EXPECT_NE(saved.find("ParticleRenderer.Meshes1 = "), std::string::npos) << saved;
    EXPECT_EQ(saved.find("ParticleRenderer.Meshes0 = "), std::string::npos) << saved;
    EXPECT_EQ(saved.find("ParticlePlayback"), std::string::npos) << saved;

    ECS::World result;
    ASSERT_TRUE(Scene::ReadSceneInto(result, scenePath, Scene::SceneReadOptions{}));
    const auto restored = FindByTag(result, "fx");
    ASSERT_TRUE(restored.IsValid());
    const auto* loaded = result.GetComponent<Components::ParticleRenderer>(restored);
    ASSERT_NE(loaded, nullptr);
    EXPECT_TRUE(*loaded == renderer);
    ASSERT_NE(result.GetComponent<Components::ParticleWorldSettings>(restored), nullptr);
    EXPECT_EQ(result.GetComponent<Components::ParticleWorldSettings>(restored)->MaxParticles, 1200u);
    EXPECT_FALSE(result.HasComponent<Components::ParticlePlayback>(restored));
}

// A scene written before the Particle Sheet: the six-way lighting mode and its four fields are refused by name,
// and the rest of the renderer loads.
TEST(SceneIO, AParticleRendererSixWayLineIsRefusedByName)
{
    const auto scenePath = MakeTempPath("particle_six_way.scene");
    ASSERT_TRUE(WriteFile(scenePath, "[scene name=\"SixWay\" version=1]\n\n"
                                     "[entity id=\"fx\"]\n"
                                     "ParticleRenderer.Columns = 4\n"
                                     "ParticleRenderer.Lighting = SixWay\n"
                                     "ParticleRenderer.SixWayMapA = [guid=\"aaaaaaaa-bbbb-cccc-dddd-eeeeeeeeeeee\"]\n"
                                     "ParticleRenderer.SixWayMapB = [guid=\"aaaaaaaa-bbbb-cccc-dddd-ffffffffffff\"]\n"
                                     "ParticleRenderer.SixWayLayout = RightTopBackRgba\n"
                                     "ParticleRenderer.SixWayContrast = 1.5\n"));
    ECS::World world;
    const Scene::SceneInstantiateResult readResult = Scene::ReadSceneInto(world, scenePath, Scene::SceneReadOptions{});
    ASSERT_TRUE(readResult) << readResult.Error->message;
    const auto* renderer = world.GetComponent<Components::ParticleRenderer>(FindByTag(world, "fx"));
    ASSERT_NE(renderer, nullptr);
    EXPECT_EQ(renderer->Columns, 4u);
    EXPECT_EQ(renderer->Lighting, Components::ParticleLightingMode::Unlit);
    std::vector<std::string> refused;
    for (const auto& skip : readResult.Degradation.skips)
        refused.push_back(skip.field + ": " + skip.message);
    for (const char* field : {"Lighting", "SixWayMapA", "SixWayMapB", "SixWayLayout", "SixWayContrast"})
        EXPECT_EQ(std::count_if(refused.begin(), refused.end(),
                                [field](const std::string& row) { return row.starts_with(std::string(field) + ": "); }),
                  1)
            << field << "\n" << ::testing::PrintToString(refused);
    EXPECT_NE(std::find(refused.begin(), refused.end(),
                        "SixWayMapA: ParticleRenderer has no field named 'SixWayMapA': delete the line or correct the "
                        "spelling"),
              refused.end())
        << ::testing::PrintToString(refused);
    EXPECT_NE(std::find(refused.begin(), refused.end(),
                        "Lighting: ParticleRenderer.lighting: unknown enum value 'SixWay'"),
              refused.end())
        << ::testing::PrintToString(refused);
}

// A reflected component's asset references are listed by the keys its scene lines use, which is
// what lets the editor find a missing one and clear it.
TEST(SceneIO, ReflectedComponentsListTheirAssetReferencesByTheirSceneKeys)
{
    Scene::EnsureBuiltInSchemasRegistered();
    ECS::World world;
    const auto entity = world.CreateEntity();
    Components::ParticleRenderer renderer;
    const GUID texture = GUID::Derive(GUID::Null(), "references/texture");
    const GUID mesh = GUID::Derive(GUID::Null(), "references/mesh");
    renderer.Texture.Set(texture);
    renderer.Meshes[2].Set(mesh);
    world.AddComponentImmediate(entity, renderer);
    const auto* schema = Scene::SceneSchemaRegistry::ReflectionSchemaForUnhandledType(
        ECS::GetComponentTypeId<Components::ParticleRenderer>());
    ASSERT_NE(schema, nullptr);

    struct Reference
    {
        GUID Guid;
        AssetType Type;
        std::string Key;
    };
    std::vector<Reference> references;
    schema->EnumerateAssetReferences(world, entity,
                                     [&references](const GUID& guid, AssetType type, std::string_view, std::string_view key)
                                     { references.push_back({guid, type, std::string(key)}); });
    ASSERT_EQ(references.size(), 2u);
    EXPECT_EQ(references[0].Guid, texture);
    EXPECT_EQ(references[0].Type, AssetType::Texture);
    EXPECT_EQ(references[0].Key, "Texture");
    EXPECT_EQ(references[1].Guid, mesh);
    EXPECT_EQ(references[1].Type, AssetType::Model);
    EXPECT_EQ(references[1].Key, "Meshes2");

    Scene::SceneReadContext context{};
    std::string error;
    ASSERT_TRUE(schema->ApplyProperty(world, entity, context, references[1].Key, "0", &error)) << error;
    const auto* cleared = world.GetComponent<Components::ParticleRenderer>(entity);
    EXPECT_TRUE(cleared->Meshes[2].IsNull());
    EXPECT_EQ(cleared->Texture.ToGuid(), texture);
}

// The web seed project's smoke emitter references a stack asset of the project by path; a path
// that names no stack leaves the emitter on the default stack, which shows a different effect
// without an error.
TEST(SceneIO, TheWebSeedScenesReferenceTheirSmokeStack)
{
    const auto project = ResolveStagedFixturePath("Tools/Web/smoke-project/Assets");
    const std::string reference = "ParticleEmitter3D.Stack = [path=\"Particles/Smoke.particlestack\"]";
    std::string text;
    ASSERT_TRUE(ReadFile(project / "Particles" / "Smoke.particlestack", text));
    Particles::StackDocument document;
    std::vector<Particles::StackDiagnostic> diagnostics;
    ASSERT_TRUE(Particles::ParseParticleStack(text, document, diagnostics))
        << (diagnostics.empty() ? "" : diagnostics.front().Message);
    ASSERT_EQ(document.Phases.size(), 1u);
    EXPECT_EQ(document.Phases.front().Label, "Smoke");
    EXPECT_EQ(document.Phases.front().Processors.size(), 9u);
    for (const char* sceneName : {"WebSmoke.scene", "PostFxAll.scene"})
    {
        std::string scene;
        ASSERT_TRUE(ReadFile(project / "Scenes" / sceneName, scene)) << sceneName;
        EXPECT_NE(scene.find(reference), std::string::npos) << sceneName;
    }
}

// The sky's drive set and its curve survive save and load: the colour toggle, the illuminance source,
// and a curve whose keys are Smooth with tangents, every field of every key. A file without these
// lines loads as the shipped sky; hand-edited values are brought into range: an unknown source is the
// light, an empty curve the default, a non-finite or negative illuminance 0 and a non-finite time
// dropped, and the two-field "time,value" form reads as Linear keys.
TEST(SceneIO, SkySunDriveRoundTripsAndSanitizes)
{
    const auto scenePath = MakeTempPath("sky_sun_drive.scene");
    ECS::World w1;
    const ECS::EntityHandle e = w1.CreateEntity();
    w1.AddComponentImmediate(e, Components::MakeSceneEntityTag("sky"));
    Components::SkyEnvironment s{};
    s.DriveSunColor = false;
    s.SunIlluminanceSource = Components::SkySunIlluminanceSource::Curve;
    s.SunIlluminanceCurve = Math::Curve{};
    Math::CurveKey dawn{};
    dawn.Time = 6.25f;
    dawn.Value = 1234.5f;
    dawn.InTangent = 0.5f;
    dawn.OutTangent = -2.25f;
    dawn.Interp = Math::CurveInterp::Smooth;
    dawn.TangentMode = Math::CurveTangentMode::Broken;
    s.SunIlluminanceCurve.TryInsert(dawn);
    s.SunIlluminanceCurve.TryInsert(Math::CurveKey{12.0f, 61000.0f});
    w1.AddComponentImmediate(e, s);
    ASSERT_TRUE(Scene::WriteSceneFile(w1, scenePath, Scene::SceneWriteOptions{}));

    ECS::World w2;
    ASSERT_TRUE(Scene::ReadSceneInto(w2, scenePath, Scene::SceneReadOptions{}));
    const auto* s2 = w2.GetComponent<Components::SkyEnvironment>(FindByTag(w2, "sky"));
    ASSERT_NE(s2, nullptr);
    EXPECT_FALSE(s2->DriveSunColor);
    EXPECT_EQ(s2->SunIlluminanceSource, Components::SkySunIlluminanceSource::Curve);
    EXPECT_EQ(std::memcmp(&s2->SunIlluminanceCurve, &s.SunIlluminanceCurve, sizeof(Math::Curve)), 0)
        << "the curve lost a field of a key on the way through the file";

    struct Case
    {
        const char* Lines;
        Components::SkySunIlluminanceSource Source;
        std::vector<Math::CurveKey> Keys; // empty: the component's default curve
    };
    const Case cases[] = {
        {"", Components::SkySunIlluminanceSource::Light, {}},
        {"SkyEnvironment.SunIlluminanceSource = Moon\n", Components::SkySunIlluminanceSource::Light, {}},
        {"SkyEnvironment.SunIlluminanceSource = \"curve\"\nSkyEnvironment.SunIlluminanceCurve = \n",
         Components::SkySunIlluminanceSource::Curve, {}},
        {"SkyEnvironment.SunIlluminanceCurve = 1,1e39;2,-5;1e39,3;30,7\n", Components::SkySunIlluminanceSource::Light,
         {Math::CurveKey{1.0f, 0.0f}, Math::CurveKey{2.0f, 0.0f}, Math::CurveKey{std::nextafter(24.0f, 0.0f), 7.0f}}},
        {"SkyEnvironment.SunIlluminanceCurve = 6,100;12,1000\n", Components::SkySunIlluminanceSource::Light,
         {Math::CurveKey{6.0f, 100.0f}, Math::CurveKey{12.0f, 1000.0f}}},
    };
    for (const Case& c : cases)
    {
        const auto path = MakeTempPath("sky_sun_drive_sanitised.scene");
        ASSERT_TRUE(WriteFile(path, std::string("[scene name=\"Drive\" version=1]\n\n[entity id=\"sky\"]\n"
                                                "SkyEnvironment.Enabled = true\n") +
                                        c.Lines));
        ECS::World w;
        ASSERT_TRUE(Scene::ReadSceneInto(w, path, Scene::SceneReadOptions{})) << c.Lines;
        const auto* sky = w.GetComponent<Components::SkyEnvironment>(FindByTag(w, "sky"));
        ASSERT_NE(sky, nullptr) << c.Lines;
        EXPECT_EQ(sky->SunIlluminanceSource, c.Source) << c.Lines;
        EXPECT_TRUE(sky->DriveSunColor) << c.Lines;
        if (c.Keys.empty())
        {
            EXPECT_TRUE(Components::SkySunDrive::IsDefaultSunIlluminanceCurve(sky->SunIlluminanceCurve)) << c.Lines;
            continue;
        }
        ASSERT_EQ(sky->SunIlluminanceCurve.KeyCount, c.Keys.size()) << c.Lines;
        for (size_t k = 0; k < c.Keys.size(); ++k)
        {
            EXPECT_EQ(sky->SunIlluminanceCurve.Keys[k].Time, c.Keys[k].Time) << c.Lines << " key " << k;
            EXPECT_EQ(sky->SunIlluminanceCurve.Keys[k].Value, c.Keys[k].Value) << c.Lines << " key " << k;
            EXPECT_EQ(sky->SunIlluminanceCurve.Keys[k].Interp, Math::CurveInterp::Linear) << c.Lines << " key " << k;
        }
    }
}

// Moonlight survives save and load; a file without it has the default, and a hand-edited value is
// brought into range: not finite reads the default, negative 0, above the ceiling the ceiling.
TEST(SceneIO, SkyMoonlightRoundTripsAndSanitizes)
{
    const auto scenePath = MakeTempPath("sky_moonlight.scene");
    ECS::World w1;
    const ECS::EntityHandle e = w1.CreateEntity();
    w1.AddComponentImmediate(e, Components::MakeSceneEntityTag("sky"));
    Components::SkyEnvironment s{};
    s.MoonlightIlluminance = 0.25f;
    w1.AddComponentImmediate(e, s);
    ASSERT_TRUE(Scene::WriteSceneFile(w1, scenePath, Scene::SceneWriteOptions{}));
    ECS::World w2;
    ASSERT_TRUE(Scene::ReadSceneInto(w2, scenePath, Scene::SceneReadOptions{}));
    EXPECT_EQ(w2.GetComponent<Components::SkyEnvironment>(FindByTag(w2, "sky"))->MoonlightIlluminance, 0.25f);

    struct Case
    {
        const char* Lines;
        float Moonlight;
    };
    for (const Case c : {Case{"", Components::kDefaultMoonlightIlluminanceLux},
                         Case{"SkyEnvironment.MoonlightIlluminance = 1e39\n", Components::kDefaultMoonlightIlluminanceLux},
                         Case{"SkyEnvironment.MoonlightIlluminance = -1e39\n", Components::kDefaultMoonlightIlluminanceLux},
                         Case{"SkyEnvironment.MoonlightIlluminance = -3\n", 0.0f},
                         Case{"SkyEnvironment.MoonlightIlluminance = 25000\n", Components::kMoonlightIlluminanceMaxLux}})
    {
        const auto path = MakeTempPath("sky_moonlight_sanitised.scene");
        ASSERT_TRUE(WriteFile(path, std::string("[scene name=\"Moon\" version=1]\n\n[entity id=\"sky\"]\n"
                                                "SkyEnvironment.Enabled = true\n") +
                                        c.Lines));
        ECS::World w;
        ASSERT_TRUE(Scene::ReadSceneInto(w, path, Scene::SceneReadOptions{})) << c.Lines;
        const auto* sky = w.GetComponent<Components::SkyEnvironment>(FindByTag(w, "sky"));
        ASSERT_NE(sky, nullptr) << c.Lines;
        EXPECT_EQ(sky->MoonlightIlluminance, c.Moonlight) << c.Lines;
    }
}

// A sun size that is not finite in the file is the physical sun, as the sky system reads it, not the
// range's limit an overflow would clamp to.
TEST(SceneIO, SkySunSizeRejectsNonFinite)
{
    for (const char* line : {"SkyEnvironment.SunSize = 1e39\n", "SkyEnvironment.SunSize = -1e39\n"})
    {
        const auto path = MakeTempPath("sky_sun_size.scene");
        ASSERT_TRUE(WriteFile(path, std::string("[scene name=\"Sun\" version=1]\n\n[entity id=\"sky\"]\n"
                                                "SkyEnvironment.Enabled = true\n") +
                                        line));
        ECS::World w;
        ASSERT_TRUE(Scene::ReadSceneInto(w, path, Scene::SceneReadOptions{})) << line;
        const auto* sky = w.GetComponent<Components::SkyEnvironment>(FindByTag(w, "sky"));
        ASSERT_NE(sky, nullptr) << line;
        EXPECT_EQ(sky->SunSize, Components::SkyEnvironment{}.SunSize) << line;
    }
}

// An untouched sky saved and loaded still holds the default curve bit for bit, Smooth keys and all, so
// the first switch to the curve after a reopen seeds it from the scene's own path.
TEST(SceneIO, TheDefaultSunIlluminanceCurveSurvivesSaveAndLoad)
{
    const auto scenePath = MakeTempPath("sky_default_curve.scene");
    ECS::World w1;
    const ECS::EntityHandle e = w1.CreateEntity();
    w1.AddComponentImmediate(e, Components::MakeSceneEntityTag("sky"));
    w1.AddComponentImmediate(e, Components::SkyEnvironment{});
    ASSERT_TRUE(Scene::WriteSceneFile(w1, scenePath, Scene::SceneWriteOptions{}));
    ECS::World w2;
    ASSERT_TRUE(Scene::ReadSceneInto(w2, scenePath, Scene::SceneReadOptions{}));
    const auto* s2 = w2.GetComponent<Components::SkyEnvironment>(FindByTag(w2, "sky"));
    ASSERT_NE(s2, nullptr);
    EXPECT_TRUE(Components::SkySunDrive::IsDefaultSunIlluminanceCurve(s2->SunIlluminanceCurve));
}

// A camera's exposure compensation curve round-trips through a scene with every key's EV100, stops,
// tangents, interpolation and tangent mode; a camera that does not author it loads the default curve.
TEST(SceneIO, CameraExposureCompensationCurveRoundTrips)
{
    Components::Camera authored{};
    authored.AutoExposureCompensationCurve = Math::Curve{};
    authored.AutoExposureCompensationCurve.TryInsert(
        Math::CurveKey{-9.5f, -3.25f, 0.0f, 0.0f, Math::CurveInterp::Smooth, Math::CurveTangentMode::Flat});
    authored.AutoExposureCompensationCurve.TryInsert(
        Math::CurveKey{-1.0f, -2.0f, 0.125f, 0.375f, Math::CurveInterp::Smooth, Math::CurveTangentMode::Broken});
    authored.AutoExposureCompensationCurve.TryInsert(
        Math::CurveKey{5.0f, 0.0f, 0.0f, 0.0f, Math::CurveInterp::Linear, Math::CurveTangentMode::Auto});

    const auto path = MakeTempPath("camera_compensation_curve.scene");
    ECS::World w1;
    const ECS::EntityHandle e = w1.CreateEntity();
    ASSERT_TRUE(e.IsValid());
    w1.AddComponentImmediate(e, Components::MakeSceneEntityTag("cam"));
    w1.AddComponentImmediate(e, authored);
    ASSERT_TRUE(Scene::WriteSceneFile(w1, path, Scene::SceneWriteOptions{}));
    std::string saved;
    ASSERT_TRUE(ReadFile(path, saved));
    EXPECT_NE(saved.find("Camera.autoExposureCompensationCurve = "), std::string::npos) << saved;

    ECS::World w2;
    ASSERT_TRUE(Scene::ReadSceneInto(w2, path, Scene::SceneReadOptions{}));
    const auto* loaded = w2.GetComponent<Components::Camera>(FindByTag(w2, "cam"));
    ASSERT_NE(loaded, nullptr);
    const Math::Curve& curve = loaded->AutoExposureCompensationCurve;
    ASSERT_EQ(curve.KeyCount, 3u);
    for (uint8 i = 0; i < curve.KeyCount; ++i)
    {
        const Math::CurveKey& want = authored.AutoExposureCompensationCurve.Keys[i];
        const Math::CurveKey& got = curve.Keys[i];
        EXPECT_FLOAT_EQ(got.Time, want.Time) << i;
        EXPECT_FLOAT_EQ(got.Value, want.Value) << i;
        EXPECT_FLOAT_EQ(got.InTangent, want.InTangent) << i;
        EXPECT_FLOAT_EQ(got.OutTangent, want.OutTangent) << i;
        EXPECT_EQ(got.Interp, want.Interp) << i;
        EXPECT_EQ(got.TangentMode, want.TangentMode) << i;
    }

    const auto plainPath = MakeTempPath("camera_compensation_curve_default.scene");
    ASSERT_TRUE(WriteFile(plainPath,
                          "[scene name=\"CameraCurve\" version=1]\n\n"
                          "[entity id=\"cam\"]\n"
                          "Camera.autoExposureMinEv = -7\n"));
    ECS::World w3;
    ASSERT_TRUE(Scene::ReadSceneInto(w3, plainPath, Scene::SceneReadOptions{}));
    const auto* plain = w3.GetComponent<Components::Camera>(FindByTag(w3, "cam"));
    ASSERT_NE(plain, nullptr);
    const Math::Curve defaults = Components::DefaultExposureCompensationCurve();
    ASSERT_EQ(plain->AutoExposureCompensationCurve.KeyCount, defaults.KeyCount);
    for (uint8 i = 0; i < defaults.KeyCount; ++i)
        EXPECT_FLOAT_EQ(plain->AutoExposureCompensationCurve.Keys[i].Value, defaults.Keys[i].Value) << i;
}

// A key whose EV100 or compensation does not fit a float is dropped on load, and a line with no keys is a
// curve with no compensation.
TEST(SceneIO, CameraExposureCompensationCurveDropsNonFiniteKeys)
{
    const auto path = MakeTempPath("camera_compensation_curve_nan.scene");
    ASSERT_TRUE(WriteFile(path,
                          "[scene name=\"CameraCurve\" version=1]\n\n"
                          "[entity id=\"cam\"]\n"
                          "Camera.autoExposureCompensationCurve = -8,-3;1e39,-1;0,-1e39;4,0\n\n"
                          "[entity id=\"flat\"]\n"
                          "Camera.autoExposureCompensationCurve = \n"));
    ECS::World world;
    ASSERT_TRUE(Scene::ReadSceneInto(world, path, Scene::SceneReadOptions{}));
    const auto* cam = world.GetComponent<Components::Camera>(FindByTag(world, "cam"));
    ASSERT_NE(cam, nullptr);
    ASSERT_EQ(cam->AutoExposureCompensationCurve.KeyCount, 2u);
    EXPECT_FLOAT_EQ(cam->AutoExposureCompensationCurve.Keys[0].Time, -8.0f);
    EXPECT_FLOAT_EQ(cam->AutoExposureCompensationCurve.Keys[1].Time, 4.0f);
    const auto* flat = world.GetComponent<Components::Camera>(FindByTag(world, "flat"));
    ASSERT_NE(flat, nullptr);
    EXPECT_EQ(flat->AutoExposureCompensationCurve.KeyCount, 0u);
}


// ---------------------------------------------------------------------------
// The split reader: ReadSceneDocument uses no world, and InstantiateSceneDocument reads no file.

namespace
{
// Runs ReadSceneDocument in a job of a one-worker pool. The main thread calls Wait only after the job
// ends, so the worker runs the read, not the main thread.
Scene::SceneReadResult ReadDocumentOnAWorker(const std::filesystem::path& scenePath)
{
    JobSystem::WorkStealingThreadPool pool(1);
    std::atomic<bool> done{false};
    std::thread::id reader;
    Scene::SceneReadResult result;
    JobSystem::JobCounter job;
    pool.Run(
        [&] {
            result = Scene::ReadSceneDocument(scenePath);
            reader = std::this_thread::get_id();
            done = true;
        },
        job);
    while (!done)
        std::this_thread::yield();
    pool.Wait(job);
    EXPECT_NE(reader, std::this_thread::get_id());
    return result;
}

// A scene with an include that declares a prefab, three instances of that prefab and a subscene. Returns the scene's path;
// `sources` gets the other files.
std::filesystem::path WriteSplitReaderScene(std::vector<std::filesystem::path>& sources)
{
    const auto scenePath = MakeTempPath("split_reader.scene");
    const auto dir = scenePath.parent_path();
    sources = {dir / "split_reader_include.scene", dir / "split_reader_crate.prefab",
               dir / "split_reader_area.scene"};
    EXPECT_TRUE(WriteFile(sources[0], "[scene name=\"Included\" version=1]\n"
                                      "[resource id=\"crate\" path=\"split_reader_crate.prefab\"]\n"));
    EXPECT_TRUE(WriteFile(sources[1], "[prefab version=1]\n"
                                      "[entity id=\"root\"]\n"
                                      "Name.value = \"Crate\"\n"
                                      "[entity id=\"lid\" parent=\"root\"]\n"
                                      "Name.value = \"Lid\"\n"));
    EXPECT_TRUE(WriteFile(sources[2], "[scene name=\"Area\" version=1]\n"
                                      "[entity id=\"in_area\"]\n"
                                      "Transform.position = (2, 0, 0)\n"));
    EXPECT_TRUE(WriteFile(scenePath, "[scene name=\"Split\" version=1]\n"
                                     "[include path=\"split_reader_include.scene\"]\n"
                                     "[resource id=\"area\" path=\"split_reader_area.scene\"]\n"
                                     "[entity id=\"own\"]\n"
                                     "Transform.position = (0, 0, 0)\n"
                                     "[prefab id=\"crate_a\" source=\"crate\"]\n"
                                     "[prefab id=\"crate_b\" source=\"crate\"]\n"
                                     "[prefab id=\"crate_c\" source=\"crate\"]\n"
                                     "[subscene id=\"part\" source=\"area\"]\n"));
    return scenePath;
}
} // namespace

// A read on a worker and an instantiate on the main thread place what one ReadSceneInto places. The
// files are deleted between the two, so the instantiate places the include, the three instances of
// the one prefab and the subscene from the document alone.
TEST(SceneIO, ReadOnAWorkerThenInstantiateEqualsOneCall)
{
    std::vector<std::filesystem::path> sources;
    const auto scenePath = WriteSplitReaderScene(sources);
    ECS::World oneCall;
    const auto readResult = Scene::ReadSceneInto(oneCall, scenePath);
    ASSERT_TRUE(readResult) << readResult.Error->message;

    const Scene::SceneReadResult read = ReadDocumentOnAWorker(scenePath);
    ASSERT_FALSE(read.Error.has_value()) << read.Error->message;
    for (const auto& source : sources)
        ASSERT_TRUE(std::filesystem::remove(source)) << source;

    ECS::World split;
    const Scene::SceneInstantiateResult placed = Scene::InstantiateSceneDocument(split, read.Document);
    ASSERT_FALSE(placed.Error.has_value()) << placed.Error->message;
    EXPECT_EQ(split.GetEntityCount(), oneCall.GetEntityCount());
    for (const char* tag : {"own", "crate_a", "crate_a.lid", "crate_b.lid", "crate_c.lid", "part",
                            "part.in_area"})
    {
        EXPECT_TRUE(FindByTag(oneCall, tag).IsValid()) << tag;
        EXPECT_TRUE(FindByTag(split, tag).IsValid()) << tag;
    }
}

// A source that does not parse fails the read on the worker, and the result carries the source's file
// and line to the main thread.
TEST(SceneIO, AReadErrorCarriesFileAndLineAcrossThreads)
{
    const auto scenePath = MakeTempPath("split_reader_bad.scene");
    const auto badSource = scenePath.parent_path() / "split_reader_bad_parts.scene";
    ASSERT_TRUE(WriteFile(badSource, "[scene name=\"BadParts\" version=1]\n"
                                     "[resource id=\"s\" path=\"chunk.scene\"]\n"
                                     "[subscene id=\"area\" source=\"s\"]\n"
                                     "enabled = \"yes\"\n"));
    ASSERT_TRUE(WriteFile(scenePath, "[scene name=\"Split\" version=1]\n"
                                     "[include path=\"split_reader_bad_parts.scene\"]\n"));

    const Scene::SceneReadResult read = ReadDocumentOnAWorker(scenePath);
    ASSERT_TRUE(read.Error.has_value());
    EXPECT_EQ(read.Error->file.lexically_normal(), badSource.lexically_normal());
    EXPECT_EQ(read.Error->line, 4);
    EXPECT_FALSE(read.Error->message.empty());
    EXPECT_FALSE(read.Document.Files);
}

namespace
{
std::string BuildValidationBenchmarkScene(int entityCount, int extraScalarPropertiesPerEntity)
{
    std::string sceneText =
        "[scene name=\"ValidationCounts\" version=1]\n"
        "[resource id=\"resource_material_long_identifier_exceeding_small_string_buffer\" path=\"Materials/bark.mat\"]\n"
        "[resource id=\"resource_prefab_long_identifier_exceeding_small_string_buffer\" path=\"Prefabs/crate.prefab\"]\n"
        "[embed id=\"embed_material_long_identifier_exceeding_small_string_buffer\" type=\"material\"]\n"
        "albedoMap = #resource_material_long_identifier_exceeding_small_string_buffer\n"
        "roughness = 0.45\n"
        "label = \"Embedded Material #1 costs $10\"\n";

    for (int entityIndex = 0; entityIndex < entityCount; ++entityIndex)
    {
        const std::string entityId =
            "entity_long_identifier_exceeding_small_string_buffer_" + std::to_string(entityIndex);
        sceneText += "[entity id=\"" + entityId + "\"";
        if (entityIndex > 0)
        {
            const std::string parentId =
                "entity_long_identifier_exceeding_small_string_buffer_" + std::to_string(entityIndex - 1);
            sceneText += " parent=\"" + parentId + "\"";
        }
        sceneText += "]\n";
        sceneText += "Transform.position = (1.5, 2.5, 3.5)\n";
        sceneText += "Transform.rotation = (0, 0, 0, 1)\n";
        sceneText += "Name.value = \"Prop #" + std::to_string(entityIndex) +
                     " with a long display name costing $25\"\n";
        sceneText += "MeshRenderer.material = #resource_material_long_identifier_exceeding_small_string_buffer\n";
        sceneText += "MeshRenderer.fallback = #embed_material_long_identifier_exceeding_small_string_buffer\n";
        sceneText += "Link.target = $entity_long_identifier_exceeding_small_string_buffer_0\n";
        for (int propertyIndex = 0; propertyIndex < extraScalarPropertiesPerEntity; ++propertyIndex)
        {
            sceneText += "CustomData.field_" + std::to_string(propertyIndex) + " = " +
                         std::to_string(propertyIndex) + "\n";
        }
    }

    sceneText +=
        "[prefab id=\"prefab_instance_long_identifier_exceeding_small_string_buffer\" "
        "source=\"resource_prefab_long_identifier_exceeding_small_string_buffer\" "
        "parent=\"entity_long_identifier_exceeding_small_string_buffer_0\"]\n"
        "Transform.position = (4, 5, 6)\n"
        "MeshRenderer.material = #resource_material_long_identifier_exceeding_small_string_buffer\n"
        "Link.target = $entity_long_identifier_exceeding_small_string_buffer_0\n";
    return sceneText;
}

std::uint64_t MeasureValidateDocumentAllocations(const Scene::SceneDoc& document)
{
    std::string errorText;
    int errorLine = 0;
    EXPECT_TRUE(Scene::ValidateDocument(document, &errorText, &errorLine)) << errorText;

    Memory::AllocationCountScope scope(Memory::CountWindow::ThisThread);
    const bool valid = Scene::ValidateDocument(document, &errorText, &errorLine);
    const std::uint64_t allocations = scope.Count();
    EXPECT_TRUE(valid) << errorText;
    return allocations;
}

void ExpectValidateDocumentFailure(const std::string& sceneText, const std::string& expectedMessage, int expectedLine)
{
    Scene::SceneDoc document;
    std::string parseError;
    ASSERT_TRUE(Scene::ParseDocument("invalid.scene", sceneText, document, &parseError)) << parseError;

    std::string errorText;
    int errorLine = 0;
    EXPECT_FALSE(Scene::ValidateDocument(document, &errorText, &errorLine));
    EXPECT_EQ(errorText, expectedMessage);
    EXPECT_EQ(errorLine, expectedLine);
}
} // namespace

TEST(SceneIO, ApplyingAWarmComponentBlockRequestsNoMemory)
{
    if (!Memory::Testing::kEngineAllocationsCounted)
        GTEST_SKIP() << Memory::Testing::kEngineAllocationsNotCounted;

    ECS::World world;
    const ECS::EntityHandle entity = world.CreateEntity();
    ASSERT_TRUE(entity.IsValid());
    const Scene::SceneReadContext ctx{};
    const HealthSchema schema;
    Scene::SceneDoc::ComponentProps block{"health", "Health", {{"value", {"10", 2, "value"}}}};
    Scene::ApplyComponentBlock(world, ctx, schema, entity, block, "unit", {}, 1, nullptr);
    ASSERT_NE(world.GetComponent<Health>(entity), nullptr);

    block.props.front().second.value = "25";
    Memory::AllocationCountScope scope(Memory::CountWindow::ThisThread);
    Scene::ApplyComponentBlock(world, ctx, schema, entity, block, "unit", {}, 1, nullptr);
#if !defined(_ITERATOR_DEBUG_LEVEL) || _ITERATOR_DEBUG_LEVEL == 0
    // The debug standard library can allocate an iterator proxy for each empty vector.
    EXPECT_EQ(scope.Count(), 0u);
#endif
    EXPECT_EQ(world.GetComponent<Health>(entity)->value, 25.0f);
}

// Validating a scene formats no reference context on valid properties and allocates at most
// constant hash-table storage independent of entity and property counts.
TEST(SceneIO, ValidateDocumentDoesNotAllocatePerPropertyOrEntity)
{
    if (!Memory::Testing::kEngineAllocationsCounted)
        GTEST_SKIP() << Memory::Testing::kEngineAllocationsNotCounted;

    constexpr int kBaseEntityCount = 20;
    constexpr int kDoubledEntityCount = 40;
    constexpr int kExtraPropertiesPerEntity = 18;
    constexpr std::uint64_t kMaxReservedTableAllocations = 4u;

    Scene::SceneDoc baseDoc;
    Scene::SceneDoc morePropsDoc;
    Scene::SceneDoc moreEntitiesDoc;
    std::string errorText;
    ASSERT_TRUE(Scene::ParseDocument("base.scene", BuildValidationBenchmarkScene(kBaseEntityCount, 0), baseDoc, &errorText))
        << errorText;
    ASSERT_TRUE(Scene::ParseDocument("more_props.scene",
                                     BuildValidationBenchmarkScene(kBaseEntityCount, kExtraPropertiesPerEntity),
                                     morePropsDoc, &errorText))
        << errorText;
    ASSERT_TRUE(Scene::ParseDocument("more_entities.scene", BuildValidationBenchmarkScene(kDoubledEntityCount, 0),
                                     moreEntitiesDoc, &errorText))
        << errorText;

    const std::uint64_t baseAllocations = MeasureValidateDocumentAllocations(baseDoc);
    const std::uint64_t morePropsAllocations = MeasureValidateDocumentAllocations(morePropsDoc);
    const std::uint64_t moreEntitiesAllocations = MeasureValidateDocumentAllocations(moreEntitiesDoc);

    RecordProperty("BaseAllocations", std::to_string(baseAllocations));
    RecordProperty("MorePropsAllocations", std::to_string(morePropsAllocations));
    RecordProperty("MoreEntitiesAllocations", std::to_string(moreEntitiesAllocations));

    EXPECT_EQ(morePropsAllocations, baseAllocations)
        << "adding 360 valid properties must not add allocations inside ValidateDocument";
    EXPECT_EQ(moreEntitiesAllocations, baseAllocations)
        << "doubling entities must keep ValidateDocument at constant map-reserve allocations";
    EXPECT_LE(baseAllocations, kMaxReservedTableAllocations)
        << "validating a 20-entity scene must only allocate the reserved entity lookup table";
}

// A read checks no block of a component that only reflection saves, so the first read of such a block makes no
// reflection schema and allocates no more than the same document without the block.
TEST(SceneIO, ValidateDocumentMakesNoReflectionSchemaForABlock)
{
    if (!Memory::Testing::kEngineAllocationsCounted)
        GTEST_SKIP() << Memory::Testing::kEngineAllocationsNotCounted;
    const ECS::ComponentTypeId probeType = ECS::GetComponentTypeId<BlockScanProbe>();
    ECS::ComponentFieldRegistry::Register(probeType, ECS::Reflection<BlockScanProbe>::Fields,
                                          ECS::ComponentTypeName<BlockScanProbe>());

    const std::string sceneText = "[scene name=\"BlockScan\" version=1]\n"
                                  "[entity id=\"probe\"]\n"
                                  "Transform.position = (1, 2, 3)\n";
    Scene::SceneDoc documentWithoutBlock;
    Scene::SceneDoc documentWithBlock;
    std::string errorText;
    ASSERT_TRUE(Scene::ParseDocument("without_block.scene", sceneText, documentWithoutBlock, &errorText)) << errorText;
    ASSERT_TRUE(Scene::ParseDocument("with_block.scene", sceneText + "BlockScanProbe.Value = 7\n", documentWithBlock,
                                     &errorText))
        << errorText;
    const std::uint64_t allocationsWithoutBlock = MeasureValidateDocumentAllocations(documentWithoutBlock);

    int errorLine = 0;
    Memory::AllocationCountScope scope(Memory::CountWindow::ThisThread);
    const bool valid = Scene::ValidateDocument(documentWithBlock, &errorText, &errorLine);
    const std::uint64_t allocationsWithBlock = scope.Count();

    EXPECT_TRUE(valid) << "line " << errorLine << ": " << errorText;
    EXPECT_EQ(allocationsWithBlock, allocationsWithoutBlock) << "the first read of the block made a reflection schema";
}

// Validation errors report the exact owner context, reference name, and source line across
// entities, nested arrays, prefab instances, and embeds.
TEST(SceneIO, ValidateDocumentFormatsExactContextOnInvalidReferencesAndSyntax)
{
    ExpectValidateDocumentFailure(
        "[scene name=\"Invalid\" version=1]\n"
        "[entity id=\"hero\"]\n"
        "MeshRenderer.target = $missing_ent\n",
        "Dangling entity reference '$missing_ent' in entity 'hero' meshrenderer.target at line 3", 3);

    ExpectValidateDocumentFailure(
        "[scene name=\"Invalid\" version=1]\n"
        "[entity id=\"hero\"]\n"
        "MeshRenderer.material = #missing_res\n",
        "Dangling resource reference '#missing_res' in entity 'hero' meshrenderer.material at line 3", 3);

    ExpectValidateDocumentFailure(
        "[scene name=\"Invalid\" version=1]\n"
        "[entity id=\"hero\"]\n"
        "MeshRenderer.targets = [$hero, $missing_nested]\n",
        "Dangling entity reference '$missing_nested' in entity 'hero' meshrenderer.targets at line 3", 3);

    ExpectValidateDocumentFailure(
        "[scene name=\"Invalid\" version=1]\n"
        "[resource id=\"crate\" path=\"crate.prefab\"]\n"
        "[prefab id=\"crate_inst\" source=\"crate\"]\n"
        "MeshRenderer.material = #missing_prefab_res\n",
        "Dangling resource reference '#missing_prefab_res' in prefab instance 'crate_inst' meshrenderer.material at line 4",
        4);

    ExpectValidateDocumentFailure(
        "[scene name=\"Invalid\" version=1]\n"
        "[embed id=\"emb_mat\" type=\"material\"]\n"
        "albedoMap = #missing_embed_res\n",
        "Dangling resource reference '#missing_embed_res' in embed 'emb_mat' albedoMap at line 3", 3);

    ExpectValidateDocumentFailure(
        "[scene name=\"Invalid\" version=1]\n"
        "[embed id=\"emb_mat\" type=\"material\"]\n"
        "broken = @not_quoted\n",
        "Invalid value syntax for embed 'emb_mat' broken at line 3: File ref must be @\"path\"", 3);

    ExpectValidateDocumentFailure(
        "[scene name=\"Invalid\" version=1]\n"
        "[entity id=\"alpha\" parent=\"beta\"]\n"
        "[entity id=\"beta\" parent=\"alpha\"]\n",
        "Cycle detected in parent chain", 0);
}

// A display name gives an id of its ASCII letters, lowered, and digits. A run of spaces, '-', '.' and
// '/' between two kept characters gives one '_'; every other byte, '_', a tab and a byte over 127 too,
// is dropped.
TEST(SceneIO, ASlugKeepsAsciiLettersAndDigitsLoweredAndJoinsRunsWithOneUnderscore)
{
    EXPECT_EQ(Scene::SlugifyDisplayNameForSceneEntityId("Big Rock-02.LOD/A"), "big_rock_02_lod_a");
    EXPECT_EQ(Scene::SlugifyDisplayNameForSceneEntityId("  Tree -- 7 "), "tree_7");
    EXPECT_EQ(Scene::SlugifyDisplayNameForSceneEntityId("Caf\xC3\xA9 Bar"), "caf_bar");
    EXPECT_EQ(Scene::SlugifyDisplayNameForSceneEntityId("a_b!c\td"), "abcd");
    EXPECT_EQ(Scene::SlugifyDisplayNameForSceneEntityId(""), "");
}

// SkyEnvironment aerosol preset serializes by name (with Custom carrying AerosolOpticalDepth),
// clamps out-of-range AOD, records a preserved skip for unknown preset tokens, and defaults legacy
// scenes without the key to CrispDay.
TEST(SceneIO, SkyEnvironmentAerosolPresetAndCustomOpticalDepthRoundTrip)
{
    for (const Rendering::SkyAerosolPreset preset :
         {Rendering::SkyAerosolPreset::Pristine, Rendering::SkyAerosolPreset::CrispDay,
          Rendering::SkyAerosolPreset::TypicalDay, Rendering::SkyAerosolPreset::Hazy})
    {
        const std::string name(Rendering::SkyAerosolPresetName(preset));
        const auto scenePath = MakeTempPath(("sky_aerosol_" + name + ".scene").c_str());
        ECS::World w1;
        const ECS::EntityHandle e = w1.CreateEntity();
        w1.AddComponentImmediate(e, Components::MakeSceneEntityTag("sky"));
        Components::SkyEnvironment sky{};
        sky.AerosolPreset = preset;
        sky.AerosolOpticalDepth = Rendering::SkyAerosolOpticalDepthForPreset(preset);
        w1.AddComponentImmediate(e, sky);
        ASSERT_TRUE(Scene::WriteSceneFile(w1, scenePath, Scene::SceneWriteOptions{}));

        std::string saved;
        ASSERT_TRUE(ReadFile(scenePath, saved));
        EXPECT_NE(saved.find("SkyEnvironment.AerosolPreset = " + name + "\n"), std::string::npos) << saved;
        EXPECT_EQ(saved.find("SkyEnvironment.AerosolOpticalDepth = "), std::string::npos) << saved;

        ECS::World w2;
        const Scene::SceneInstantiateResult readResult = Scene::ReadSceneInto(w2, scenePath, Scene::SceneReadOptions{});
        ASSERT_TRUE(readResult);
        EXPECT_TRUE(readResult.Degradation.skips.empty()) << name;
        const auto* loaded = w2.GetComponent<Components::SkyEnvironment>(FindByTag(w2, "sky"));
        ASSERT_NE(loaded, nullptr);
        EXPECT_EQ(loaded->AerosolPreset, preset) << name;
        EXPECT_FLOAT_EQ(loaded->AerosolOpticalDepth, Rendering::SkyAerosolOpticalDepthForPreset(preset)) << name;
        if (preset == Rendering::SkyAerosolPreset::Hazy)
            EXPECT_FLOAT_EQ(loaded->AerosolOpticalDepth, 0.30f);
    }

    // Custom preset saves and reloads both AerosolPreset and AerosolOpticalDepth.
    {
        const auto scenePath = MakeTempPath("sky_aerosol_custom.scene");
        ECS::World w1;
        const ECS::EntityHandle e = w1.CreateEntity();
        w1.AddComponentImmediate(e, Components::MakeSceneEntityTag("sky"));
        Components::SkyEnvironment sky{};
        sky.AerosolPreset = Rendering::SkyAerosolPreset::Custom;
        sky.AerosolOpticalDepth = 0.42f;
        w1.AddComponentImmediate(e, sky);
        ASSERT_TRUE(Scene::WriteSceneFile(w1, scenePath, Scene::SceneWriteOptions{}));

        std::string saved;
        ASSERT_TRUE(ReadFile(scenePath, saved));
        EXPECT_NE(saved.find("SkyEnvironment.AerosolPreset = Custom\n"), std::string::npos) << saved;
        EXPECT_NE(saved.find("SkyEnvironment.AerosolOpticalDepth = 0.42\n"), std::string::npos) << saved;

        ECS::World w2;
        ASSERT_TRUE(Scene::ReadSceneInto(w2, scenePath, Scene::SceneReadOptions{}));
        const auto* loaded = w2.GetComponent<Components::SkyEnvironment>(FindByTag(w2, "sky"));
        ASSERT_NE(loaded, nullptr);
        EXPECT_EQ(loaded->AerosolPreset, Rendering::SkyAerosolPreset::Custom);
        EXPECT_FLOAT_EQ(loaded->AerosolOpticalDepth, 0.42f);
    }

    // Reverse key order (AerosolOpticalDepth before AerosolPreset = Custom) preserves the authored AOD,
    // and out-of-range AOD clamps to [0.005, 1.0].
    {
        const auto path = MakeTempPath("sky_aerosol_reverse_and_clamp.scene");
        ASSERT_TRUE(WriteFile(path,
                              "[scene name=\"AerosolOrder\" version=1]\n\n"
                              "[entity id=\"sky\"]\n"
                              "SkyEnvironment.AerosolOpticalDepth = 0.35\n"
                              "SkyEnvironment.AerosolPreset = custom\n"
                              "[entity id=\"clamped_hi\"]\n"
                              "SkyEnvironment.AerosolPreset = Custom\n"
                              "SkyEnvironment.AerosolOpticalDepth = 4.5\n"
                              "[entity id=\"clamped_lo\"]\n"
                              "SkyEnvironment.AerosolPreset = Custom\n"
                              "SkyEnvironment.AerosolOpticalDepth = 0.0001\n"));
        ECS::World w;
        ASSERT_TRUE(Scene::ReadSceneInto(w, path, Scene::SceneReadOptions{}));
        const auto* sky = w.GetComponent<Components::SkyEnvironment>(FindByTag(w, "sky"));
        ASSERT_NE(sky, nullptr);
        EXPECT_EQ(sky->AerosolPreset, Rendering::SkyAerosolPreset::Custom);
        EXPECT_FLOAT_EQ(sky->AerosolOpticalDepth, 0.35f);
        EXPECT_FLOAT_EQ(w.GetComponent<Components::SkyEnvironment>(FindByTag(w, "clamped_hi"))->AerosolOpticalDepth,
                        Rendering::SkyAerosol::kMaxOpticalDepth);
        EXPECT_FLOAT_EQ(w.GetComponent<Components::SkyEnvironment>(FindByTag(w, "clamped_lo"))->AerosolOpticalDepth,
                        Rendering::SkyAerosol::kMinOpticalDepth);
    }

    // Unknown preset token keeps CrispDay default, records one preserved skip naming valid presets,
    // and continues loading sibling properties.
    {
        const auto path = MakeTempPath("sky_aerosol_unknown.scene");
        ASSERT_TRUE(WriteFile(path,
                              "[scene name=\"UnknownAerosol\" version=1]\n\n"
                              "[entity id=\"sky\"]\n"
                              "SkyEnvironment.TimeOfDayHours = 15\n"
                              "SkyEnvironment.AerosolPreset = Smoggy\n"));
        ECS::World w;
        const Scene::SceneInstantiateResult result = Scene::ReadSceneInto(w, path, Scene::SceneReadOptions{});
        ASSERT_TRUE(result);
        ASSERT_EQ(result.Degradation.skips.size(), 1u);
        const Scene::SceneDegradation::Skip& skip = result.Degradation.skips.front();
        EXPECT_EQ(skip.component, "SkyEnvironment");
        EXPECT_EQ(skip.field, "AerosolPreset");
        EXPECT_TRUE(skip.preserved);
        EXPECT_NE(skip.message.find("CrispDay"), std::string::npos) << skip.message;
        const auto* sky = w.GetComponent<Components::SkyEnvironment>(FindByTag(w, "sky"));
        ASSERT_NE(sky, nullptr);
        EXPECT_EQ(sky->AerosolPreset, Rendering::SkyAerosolPreset::CrispDay);
        EXPECT_FLOAT_EQ(sky->TimeOfDayHours, 15.0f);
    }

    // Legacy scene without aerosol keys loads as CrispDay (0.06).
    {
        const auto path = MakeTempPath("sky_aerosol_legacy.scene");
        ASSERT_TRUE(WriteFile(path,
                              "[scene name=\"LegacySky\" version=1]\n\n"
                              "[entity id=\"sky\"]\n"
                              "SkyEnvironment.TimeOfDayHours = 11\n"));
        ECS::World w;
        ASSERT_TRUE(Scene::ReadSceneInto(w, path, Scene::SceneReadOptions{}));
        const auto* sky = w.GetComponent<Components::SkyEnvironment>(FindByTag(w, "sky"));
        ASSERT_NE(sky, nullptr);
        EXPECT_EQ(sky->AerosolPreset, Rendering::SkyAerosolPreset::CrispDay);
        EXPECT_FLOAT_EQ(sky->AerosolOpticalDepth, Rendering::SkyAerosol::kCrispDayOpticalDepth);
    }
}

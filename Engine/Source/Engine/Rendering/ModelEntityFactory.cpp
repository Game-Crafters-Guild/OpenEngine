// ModelEntityFactory implementation: creates ECS entities from ModelAsset
// with full rendering component wiring and GPU resource registration.

#include "Engine/Rendering/ModelEntityFactory.h"

#include "Assets/ModelAsset.h"
#include "Components/Animation/Animator.h"
#include "Components/Animation/AnimatorRef.h"
#include "Components/Animation/BoneSocket.h"
#include "Components/Animation/SkeletonRef.h"
#include "Components/Hierarchy.h"
#include "Components/Name.h"
#include "Components/Rendering/Camera.h"
#include "Components/Rendering/FarRepresentation.h"
#include "Components/Rendering/Light.h"
#include "Components/Rendering/LocalBounds.h"
#include "Components/Rendering/MeshRenderer.h"
#include "Components/Rendering/MorphTargetWeights.h"
#include "Components/Rendering/SkinnedMeshRenderer.h"
#include "Components/Transform.h"
#include "ECS/ECSTemplates.h" // ensure AddComponentImmediate<T> template instantiations
#include "ECS/Entity.h"       // ComponentBundle
#include "ECS/World.h"
#include "Engine/Rendering/MeshGPURegistry.h"
#include "Engine/Rendering/ModelMaterialBridge.h"
#include "Engine/Rendering/ModelMaterialState/ModelMaterialStateSetup.h"
#include "Engine/Rendering/ModelNodeCarriers.h"
#include "Engine/Rendering/ModelRenderSetup.h"
#include "Engine/Rendering/RenderServices.h"
#include "ECSModules/Rendering/SkeletonStore.h"
#include "Types/FlatMap.h"
#include "Types/FlatSet.h"
#include "Types/StringId.h"

#include "Logger/Logger.h"

#include <algorithm>
#include <chrono>
#include <cstring>
#include <format>
#include <memory>
#include <string>

namespace GameEngine
{
namespace Engine::Renderer
{

namespace
{

// True when the file owns the transform of the model's one mesh: its node transform is not
// identity (the Damaged Helmet's +X-up correction), or its node is animated, so a clip writes
// the node's pose over its entity's Transform. That entity then sits below the model root, so
// the root's Transform, the one a game sets to place the model, starts at identity and stays
// the game's.
bool SoleMeshIsPlacedByItsNode(const ModelAsset& modelAsset)
{
    constexpr float kIdentity[16] = {1.0f, 0.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f,
                                     0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 0.0f, 0.0f, 1.0f};
    if (modelAsset.GetMeshCount() != 1)
        return false;
    const Mesh& mesh = modelAsset.GetMesh(0);
    if (mesh.IsSkinned() || mesh.SourceNodeIndex < 0)
        return false;
    const bool nodeIsAnimated = modelAsset.GetSkeletonId() != 0;
    return nodeIsAnimated || std::memcmp(mesh.SourceNodeTransform, kIdentity, sizeof(kIdentity)) != 0;
}

} // namespace

ModelEntityResult ModelEntityFactory::CreateFromModel(
    RenderServices& rs,
    ECS::World& world,
    const ModelAsset& modelAsset,
    const GUID& modelGuid,
    const std::string& rootName,
    const ModelEntityFactoryOptions& options)
{
    ModelEntityResult result{};

    if (!modelAsset.IsLoaded())
        return result;

    const uint32 meshCount = modelAsset.GetMeshCount();
    const bool spawnImportedCameras = options.SpawnImportedCameras && !modelAsset.GetImportedCameras().empty();
    const bool spawnImportedLights = options.SpawnImportedLights && !modelAsset.GetImportedLights().empty();
    const bool spawnImportedHelperNodes = options.SpawnImportedHelperNodes && !modelAsset.GetImportedSceneNodes().empty();
    const bool hasSceneExtras = spawnImportedCameras || spawnImportedLights || spawnImportedHelperNodes;
    if (meshCount == 0 && !hasSceneExtras)
        return result;

    using Clock = std::chrono::high_resolution_clock;
    const auto tTotal = Clock::now();
    auto msElapsed = [](Clock::time_point t) {
        return std::chrono::duration<double, std::milli>(Clock::now() - t).count();
    };

    // --- Register GPU meshes and materials ---
    auto& meshReg = rs.GetMeshGPURegistry();

    ModelRenderResources renderRes{};
    renderRes.modelGuid = modelGuid;
    renderRes.modelAsset = &modelAsset;

    const auto tMesh = Clock::now();
    renderRes.meshHandles = meshReg.RegisterModelMeshes(modelGuid, modelAsset);
    const double meshMs = msElapsed(tMesh);

    // A resident model's material state is built and its materials registered by its
    // first spawn only; a later spawn takes the state from the mesh registry.
    const auto tConvert = Clock::now();
    std::shared_ptr<const Rendering::ModelMaterialState> materialState = meshReg.FindModelMaterials(modelGuid);
    const bool firstSpawn = materialState == nullptr;
    if (firstSpawn)
        materialState = KeepModelMaterialState(rs, modelGuid, modelAsset);
    renderRes.materialState = materialState;
    const double convertMs = msElapsed(tConvert);

    const auto& embeddedImages = modelAsset.GetEmbeddedImages();

    double materialRegMs = 0.0;
    double embeddedTexMs = 0.0;
    if (firstSpawn)
    {
        for (const auto& cm : *materialState->Converted)
        {
            const auto tMatReg = Clock::now();
            Material* mat = rs.RegisterAndPrewarmMaterial(cm.derivedGuid, cm.document);
            materialRegMs += msElapsed(tMatReg);

            const auto tEmb = Clock::now();
            rs.Textures().ResolveEmbeddedTextures(mat, cm.document, modelGuid, embeddedImages);
            embeddedTexMs += msElapsed(tEmb);
        }
        const auto tMatReg = Clock::now();
        RegisterResidentSlotMaterials(rs, *materialState);
        materialRegMs += msElapsed(tMatReg);
    }

    // --- Determine if skinned ---
    bool hasSkinning = false;
    for (uint32 i = 0; i < meshCount; ++i)
    {
        if (modelAsset.GetMesh(i).IsSkinned())
        {
            hasSkinning = true;
            break;
        }
    }
    result.skinned = hasSkinning;

    // Each instance has its own runtime: Skin when the model draws a skinned mesh; Pose only when it has clips, because a
    // still model gets one only on demand (ModelRenderSetup). Each SkeletonRef below takes its own reference; this scope
    // holds the construction reference, so a failure path that writes none still releases the runtime.
    const uint32 skeletonId = modelAsset.GetSkeletonId();
    const SkeletonData* skeleton = Engine::Renderer::SkeletonStore::Instance().Get(skeletonId);
    uint32 instanceRuntimeId = 0;
    if (skeletonId != 0 && (hasSkinning || modelAsset.HasAnimations()))
    {
        const SkeletonRuntimeKind kind = hasSkinning ? SkeletonRuntimeKind::Skin : SkeletonRuntimeKind::Pose;
        instanceRuntimeId = Engine::Renderer::SkeletonStore::Instance().CreateRuntime(skeletonId, kind);
    }
    struct ConstructionRef
    {
        uint32 RuntimeId;
        ~ConstructionRef()
        {
            if (RuntimeId != 0)
                Engine::Renderer::SkeletonStore::Instance().ReleaseRuntime(RuntimeId);
        }
    } constructionRef{instanceRuntimeId};

    // Runtime identity is assigned before any model entities can be consumed.
    // The owner is filled after creating the container (or the sole submesh).
    if (auto* runtime = Engine::Renderer::SkeletonStore::Instance().GetRuntime(instanceRuntimeId))
    {
        runtime->Source.ModelGuid = modelGuid;
        runtime->Source.WorldId = world.GetWorldId();
        runtime->Source.WorldGeneration = world.GetLifecycleResetGeneration();
    }

    // Every SkeletonRef this factory writes holds one reference.
    const auto retainForSkeletonRef = [&]()
    {
        if (instanceRuntimeId != 0)
            Engine::Renderer::SkeletonStore::Instance().RetainRuntime(instanceRuntimeId);
    };

    const auto makeSkeletonRef = [&]()
    {
        Components::SkeletonRef ref{};
        ref.skeletonId = modelAsset.GetSkeletonId();
        ref.runtimeId = instanceRuntimeId;
        ref.runtimeGeneration = Engine::Renderer::SkeletonStore::Instance().GetRuntimeGeneration(instanceRuntimeId);
        ref.sourceModelGuid.Set(modelGuid);
        ref.instanceOwner = result.rootEntity;
        if (ref.instanceOwner.IsValid())
            ref.ownerMode = Components::SkeletonInstanceOwner::Entity;
        return ref;
    };

    // Build a ComponentBundle per entity so each entity lands in its target
    // archetype with a single migration, rather than N sequential ones.
    bool hasExtraPlacements = false;
    for (uint32 i = 0; i < meshCount && !hasExtraPlacements; ++i)
        hasExtraPlacements = !modelAsset.GetMesh(i).ExtraPlacements.empty();
    const bool multiSubmesh = meshCount > 1 || hasExtraPlacements;
    const bool soleMeshPlacedByNode = SoleMeshIsPlacedByItsNode(modelAsset);
    const bool needsContainerRoot = multiSubmesh || hasSceneExtras || soleMeshPlacedByNode;
    const std::string baseName = rootName.empty() ? "Model" : rootName;

    // `rootEntity` receives the Animator: the container root when there is
    // one, or else the sole submesh. Bake it in up-front so it's part of the
    // entity's initial archetype.
    const bool needsRootAnimator = modelAsset.HasAnimations() && modelAsset.GetSkeletonId() != 0;

    // The far mark goes on the root of every placement, whatever the model's Impostor switch is: the switch
    // decides later whether the placement asks for its impostor.
    Components::FarRepresentation farMark{};
    farMark.Model.Set(modelGuid);

    const auto tEntityCreate = Clock::now();

    if (needsContainerRoot)
    {
        ECS::ComponentBundle rootBundle;
        rootBundle.Add(Components::Transform{});

        rootBundle.Add(Components::MakeName(baseName));

        rootBundle.Add(ComputeModelBounds(modelAsset));
        rootBundle.Add(farMark);

        if (needsRootAnimator)
        {
            Components::Animator animator{};
            animator.autoPlayOnEnterPlayMode = true;
            if (!modelAsset.GetEmbeddedClipGuids().empty())
                animator.SelectEmbeddedClip(modelAsset.GetGUID(), 0);
            rootBundle.Add(animator);
        }

        // The root of a model with a skeleton names its model and owns the instance, so a socket under it finds the
        // animated model. The root of a skinned model carries no AnimatorRef: the skinned meshes stay the producers of
        // the pose. The root of a model that draws no skinned mesh is its one producer, so the clip writers find it.
        const bool rootHasSkeletonRef = skeletonId != 0;
        if (rootHasSkeletonRef)
            rootBundle.Add(makeSkeletonRef());
        if (rootHasSkeletonRef && !hasSkinning)
        {
            Components::AnimatorRef animator{};
            animator.Flags = Components::AnimatorRef::kFlag_Loop;
            rootBundle.Add(animator);
        }

        result.rootEntity = world.CreateFromBundleHandle(rootBundle);
        if (!result.rootEntity.IsValid())
            return result;
        if (rootHasSkeletonRef)
            retainForSkeletonRef();
        if (auto* runtime = Engine::Renderer::SkeletonStore::Instance().GetRuntime(instanceRuntimeId))
            runtime->Source.InstanceOwner = result.rootEntity;
    }

    FlatMap<int32, ECS::EntityHandle> sceneNodeEntities;
    if (spawnImportedHelperNodes)
    {
        const auto& importedNodes = modelAsset.GetImportedSceneNodes();
        const FlatSet<int32> nodesAboveSkinnedMeshes = NodesAboveSkinnedMeshes(modelAsset);
        sceneNodeEntities.Reserve(importedNodes.size());

        // Bone-ness is membership, not creation order: a parent index absent
        // from importedNodes is a skeleton bone (bones are never imported as
        // helper nodes), while a parent that is present but not yet created
        // this pass must defer, not fall back to the root with its world
        // transform.
        FlatSet<int32> importedNodeIndices;
        for (const auto& imported : importedNodes)
        {
            if (imported.SourceNodeIndex >= 0)
                importedNodeIndices.Insert(imported.SourceNodeIndex);
        }

        bool madeProgress = true;
        while (sceneNodeEntities.Size() < importedNodes.size() && madeProgress)
        {
            madeProgress = false;
            for (const auto& imported : importedNodes)
            {
                if (imported.SourceNodeIndex < 0 || sceneNodeEntities.Contains(imported.SourceNodeIndex))
                    continue;
                ECS::EntityHandle parentEntity = result.rootEntity;
                const bool parentIsImportedBone =
                    imported.ParentSourceNodeIndex >= 0
                    && !importedNodeIndices.Contains(imported.ParentSourceNodeIndex)
                    && modelAsset.GetSkeletonId() != 0;
                if (imported.ParentSourceNodeIndex >= 0)
                {
                    const ECS::EntityHandle* importedParent = sceneNodeEntities.Find(imported.ParentSourceNodeIndex);
                    if (!importedParent && !parentIsImportedBone)
                        continue;
                    if (importedParent)
                        parentEntity = *importedParent;
                }

                ECS::ComponentBundle bundle;
                const Components::Transform xf =
                    Components::Transform::FromMatrix4x4(Mathematics::Matrix4x4::FromColumnMajor(
                        (imported.ParentSourceNodeIndex >= 0 && !parentIsImportedBone) ? imported.LocalTransform
                                                                                        : imported.Transform));
                bundle.Add(xf);

                // An unnamed helper takes its node key, the name that its socket selects.
                const std::string_view key = NodeKeyOf(skeleton, imported.SourceNodeIndex);
                const std::string nameStr = !imported.Name.empty() ? imported.Name
                                            : !key.empty()          ? std::string(key)
                                                                    : baseName + "_node";
                bundle.Add(Components::MakeName(nameStr));

                if (parentEntity.IsValid())
                {
                    Components::Parent parent{};
                    parent.Entity = parentEntity;
                    bundle.Add(parent);
                }

                // A helper follows its node's pose through a factory socket. A helper above a skinned mesh stays plain:
                // it is in the skinned model's pose subtree, which a socket would cut.
                if (!key.empty() && !nodesAboveSkinnedMeshes.Contains(imported.SourceNodeIndex))
                    bundle.Add(NodeSocket(key));

                ECS::EntityHandle entity = world.CreateFromBundleHandle(bundle);
                if (entity.IsValid())
                {
                    sceneNodeEntities.InsertOrAssign(imported.SourceNodeIndex, entity);
                    madeProgress = true;
                }
            }
        }
    }

    NodeCarriers nodeCarriers(world, needsContainerRoot ? result.rootEntity : ECS::EntityHandle{}, skeleton);
    for (uint32 i = 0; i < meshCount; ++i)
    {
        const auto& mesh = modelAsset.GetMesh(i);
        const auto* gpuEntry = (i < renderRes.meshHandles.size()) ? meshReg.Find(renderRes.meshHandles[i]) : nullptr;

        // One entity per node that draws the mesh: placement 0 is the mesh's own
        // node, the rest its ExtraPlacements, all sharing the GPU mesh.
        const size_t placementCount = 1u + mesh.ExtraPlacements.size();
        for (size_t placementIndex = 0; placementIndex < placementCount; ++placementIndex)
        {
            const MeshPlacement* extraPlacement =
                placementIndex == 0 ? nullptr : &mesh.ExtraPlacements[placementIndex - 1u];
            const int32 sourceNodeIndex = extraPlacement ? extraPlacement->SourceNodeIndex : mesh.SourceNodeIndex;

            ECS::ComponentBundle bundle;
            bool bundleHasSkeletonRef = false;

            // Transform. A rigid part of a node with no helper is an identity child of its node's carrier, so a user's
            // edit of the part survives a load; with no carrier it takes the node's placement under the root.
            const ECS::EntityHandle* helper = sourceNodeIndex >= 0 ? sceneNodeEntities.Find(sourceNodeIndex) : nullptr;
            const bool hasHelper = helper && helper->IsValid();
            const float* nodePlacement = extraPlacement ? extraPlacement->SourceNodeTransform : mesh.SourceNodeTransform;
            const ECS::EntityHandle carrier = !mesh.IsSkinned() && sourceNodeIndex >= 0 && !hasHelper
                                                  ? nodeCarriers.Of(sourceNodeIndex, nodePlacement)
                                                  : ECS::EntityHandle{};
            Components::Transform xf{};
            if (!mesh.IsSkinned() && sourceNodeIndex >= 0 && !carrier.IsValid())
            {
                if (hasHelper)
                    xf = Components::Transform::FromMatrix4x4(Mathematics::Matrix4x4::FromColumnMajor(
                        extraPlacement ? extraPlacement->SourceNodeLocalTransform : mesh.SourceNodeLocalTransform));
                else
                    xf = Components::Transform::FromMatrix4x4(Mathematics::Matrix4x4::FromColumnMajor(nodePlacement));
            }
            bundle.Add(xf);

            // Name.
            {
                std::string nameStr = multiSubmesh
                                          ? (baseName + "_submesh" + std::to_string(i))
                                          : baseName;
                if (extraPlacement)
                    nameStr += "_" + std::to_string(placementIndex);
                bundle.Add(Components::MakeName(nameStr));
            }

            // Parent: the node's helper or carrier, else the container root.
            if (hasHelper || carrier.IsValid())
            {
                Components::Parent parent{};
                parent.Entity = hasHelper ? *helper : carrier;
                bundle.Add(parent);
            }
            else if (needsContainerRoot && result.rootEntity.IsValid())
            {
                Components::Parent parent{};
                parent.Entity = result.rootEntity;
                bundle.Add(parent);
            }

            // Rendering component(s).
            auto addMorphTargetWeights = [&](const Components::MeshRenderer& mr)
            {
                if (!mesh.HasMorphTargets())
                    return;

                Components::MorphTargetWeights morph{};
                morph.weightCount = std::min<uint32>(
                    static_cast<uint32>(mesh.MorphTargets.size()),
                    Components::MorphTargetWeights::kMaxWeights);
                for (uint32 wi = 0; wi < morph.weightCount && wi < mesh.MorphTargetDefaultWeights.size(); ++wi)
                    morph.weights[wi] = mesh.MorphTargetDefaultWeights[wi];
                morph.sourceMeshId = i;
                morph.sourceMeshGpuHandleId = mr.meshGpuHandleId;
                modelGuid.WriteBytes(morph.sourceModelGuid);
                bundle.Add(morph);
            };

            if (mesh.IsSkinned())
            {
                Components::SkinnedMeshRenderer smr{};
                smr.meshId = 0;
                smr.skeletonId = modelAsset.GetSkeletonId();
                bundle.Add(smr);

                // Skinned meshes also get a MeshRenderer for GPU submission via the
                // MeshGPU/Material path (bind-pose fallback when animation is inactive).
                Components::MeshRenderer mr{};
                mr.meshId = i;
                PopulateMeshRenderer(mr, renderRes, i);
                bundle.Add(mr);
                addMorphTargetWeights(mr);

                // Skeleton ref.
                if (smr.skeletonId != 0)
                {
                    const auto sref = makeSkeletonRef();
                    bundle.Add(sref);
                    bundleHasSkeletonRef = true;
                }

                // Animator ref (default: no clip assigned yet).
                Components::AnimatorRef anim{};
                anim.Flags = Components::AnimatorRef::kFlag_Loop;
                bundle.Add(anim);
            }
            else
            {
                Components::MeshRenderer mr{};
                mr.meshId = i;
                PopulateMeshRenderer(mr, renderRes, i);
                bundle.Add(mr);
                addMorphTargetWeights(mr);
            }

            // Bounds.
            if (gpuEntry)
            {
                Components::LocalBounds lb{};
                lb.Box = gpuEntry->bounds;
                bundle.Add(lb);
            }

            // With no container root the sole submesh entity is the root, so its
            // bundle holds the far mark and the root Animator.
            if (!needsContainerRoot)
                bundle.Add(farMark);
            if (!needsContainerRoot && needsRootAnimator)
            {
                Components::Animator animator{};
                animator.autoPlayOnEnterPlayMode = true;
                if (!modelAsset.GetEmbeddedClipGuids().empty())
                    animator.SelectEmbeddedClip(modelAsset.GetGUID(), 0);
                bundle.Add(animator);
            }

            ECS::EntityHandle entity = world.CreateFromBundleHandle(bundle);
            if (!entity.IsValid())
                continue;

            if (bundleHasSkeletonRef)
                retainForSkeletonRef();

            if (!needsContainerRoot)
            {
                if (auto* runtime = Engine::Renderer::SkeletonStore::Instance().GetRuntime(instanceRuntimeId))
                    runtime->Source.InstanceOwner = entity;
            }

            result.submeshEntities.push_back(entity);
        }
    }

    auto addParent = [&](ECS::ComponentBundle& bundle)
    {
        if (!needsContainerRoot || !result.rootEntity.IsValid())
            return;
        Components::Parent parent{};
        parent.Entity = result.rootEntity;
        bundle.Add(parent);
    };

    if (spawnImportedCameras)
    {
        for (const auto& imported : modelAsset.GetImportedCameras())
        {
            if (const ECS::EntityHandle node =
                    NodeEntityOf(sceneNodeEntities, nodeCarriers, imported.SourceNodeIndex, imported.Transform);
                node.IsValid())
            {
                Components::Camera camera{};
                camera.Perspective = imported.Perspective;
                camera.FovY = imported.FovY;
                camera.OrthographicSize = imported.OrthographicSize;
                camera.NearZ = imported.NearZ;
                camera.FarZ = imported.FarZ;
                world.AddComponentImmediate(node, camera);
                continue;
            }

            ECS::ComponentBundle bundle;
            bundle.Add(Components::Transform::FromMatrix4x4(Mathematics::Matrix4x4::FromColumnMajor(imported.Transform)));
            bundle.Add(Components::MakeName(imported.Name.empty() ? baseName + "_camera" : imported.Name));
            addParent(bundle);

            Components::Camera camera{};
            camera.Perspective = imported.Perspective;
            camera.FovY = imported.FovY;
            camera.OrthographicSize = imported.OrthographicSize;
            camera.NearZ = imported.NearZ;
            camera.FarZ = imported.FarZ;
            bundle.Add(camera);

            world.CreateFromBundleHandle(bundle);
        }
    }

    if (spawnImportedLights)
    {
        for (const auto& imported : modelAsset.GetImportedLights())
        {
            ECS::ComponentBundle bundle;
            bundle.Add(Components::Transform::FromMatrix4x4(Mathematics::Matrix4x4::FromColumnMajor(imported.Transform)));
            bundle.Add(Components::MakeName(imported.Name.empty() ? baseName + "_light" : imported.Name));
            addParent(bundle);

            Components::Light light{};
            switch (imported.Type)
            {
            case ImportedLightType::Directional: light.Type = Components::LightType::Directional; break;
            case ImportedLightType::Spot:        light.Type = Components::LightType::Spot;        break;
            case ImportedLightType::Area:        light.Type = Components::LightType::Area;        break;
            case ImportedLightType::Volume:      light.Type = Components::LightType::Volume;      break;
            case ImportedLightType::Point:
            default:                             light.Type = Components::LightType::Point;       break;
            }
            switch (imported.AreaShape)
            {
            case ImportedAreaLightShape::Sphere:   light.AreaShape = Components::AreaLightShape::Sphere;   break;
            case ImportedAreaLightShape::Disc:     light.AreaShape = Components::AreaLightShape::Disc;     break;
            case ImportedAreaLightShape::Cylinder: light.AreaShape = Components::AreaLightShape::Cylinder; break;
            case ImportedAreaLightShape::Rectangle:
            default:                               light.AreaShape = Components::AreaLightShape::Rectangle; break;
            }
            light.Color[0] = imported.Color[0];
            light.Color[1] = imported.Color[1];
            light.Color[2] = imported.Color[2];
            light.Intensity = imported.Intensity;
            light.Range = imported.Range;
            light.InnerAngle = imported.InnerAngle;
            light.OuterAngle = imported.OuterAngle;
            light.AreaWidth = imported.AreaWidth;
            light.AreaHeight = imported.AreaHeight;
            light.AreaRadius = imported.AreaRadius;
            light.Falloff = Components::LightFalloff::Custom;
            light.Decay = imported.Decay;
            light.CastsLight = imported.CastsLight;
            light.CastsShadows = imported.CastsShadows;
            if (const ECS::EntityHandle node =
                    NodeEntityOf(sceneNodeEntities, nodeCarriers, imported.SourceNodeIndex, imported.Transform);
                node.IsValid())
            {
                world.AddComponentImmediate(node, light);
                continue;
            }

            bundle.Add(light);
            world.CreateFromBundleHandle(bundle);
        }
    }

    // Without a container root (one rigid submesh drawn once, at an unanimated
    // identity node, no imported scene extras), root = the renderable entity.
    if (!needsContainerRoot && !result.submeshEntities.empty())
    {
        result.rootEntity = result.submeshEntities[0];
    }

    const double entityCreateMs = msElapsed(tEntityCreate);
    const double totalMs = msElapsed(tTotal);
    // Info for the first spawn of a model; a later spawn writes the same fields at Debug.
    const Logger::LogLevel logLevel = firstSpawn ? Logger::LogLevel::Info : Logger::LogLevel::Debug;
    if (Logger::Log::ShouldLog(logLevel))
    {
        const std::string line = std::format(
            "[ModelLoad] '{}' ({} meshes, {} mats, {} embedded imgs, {} cameras, {} lights, {} helpers): "
            "TOTAL {:.3f}ms | mesh {:.3f}ms | matConvert {:.3f}ms | matRegister {:.3f}ms | embeddedTex {:.3f}ms | "
            "entityCreate {:.3f}ms",
            rootName, meshCount, materialState->Converted->size(), embeddedImages.size(),
            modelAsset.GetImportedCameras().size(), modelAsset.GetImportedLights().size(),
            modelAsset.GetImportedSceneNodes().size(),
            totalMs, meshMs, convertMs, materialRegMs, embeddedTexMs, entityCreateMs);
        if (firstSpawn)
            Logger::Log::Info(line);
        else
            Logger::Log::Debug(line);
    }

    return result;
}

} // namespace Engine::Renderer
} // namespace GameEngine

#include "ECSModules/Rendering/Systems/BoneSocketResolveSystem.h"
#include "BoneSocketCharacters.h"
#include "BoneSocketResolutions.h"

#include "Animation/Humanoid/HumanoidRig.h"
#include "Assets/AssetManager.h"
#include "Assets/ModelAsset.h"
#include "Components/Animation/Animator.h"
#include "Components/Animation/BoneSocket.h"
#include "Components/Animation/SkeletonRef.h"
#include "Components/Hierarchy.h"
#include "Components/Name.h"
#include "Components/Rendering/Camera.h"
#include "Components/Rendering/Light.h"
#include "Components/Rendering/MeshRenderer.h"
#include "Components/Rendering/SkinnedMeshRenderer.h"
#include "Core/Engine.h"
#include "ECS/ECSTemplates.h"
#include "ECS/Entity.h"
#include "ECS/World.h"
#include "ECSModules/Rendering/SkeletonStore.h"
#include "ECSModules/Rendering/Systems/BoneSocketOperations.h"
#include "Engine/Rendering/PrimitiveGenerator.h"
#include "Engine/Rendering/TimelinePlayback.h"
#include "Logger/Logger.h"
#include "Mathematics/Matrix4x4.h"
#include "Types/PathUtils.h"
#include "Types/StringUtils.h"

#include <algorithm>
#include <filesystem>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace GameEngine { namespace Engine::Renderer {

namespace
{

using Components::Animator;
using Components::BoneSocket;
using Components::BoneSocketState;
using Components::BoneSocketStatus;
using Components::MeshRenderer;
using Components::Name;
using Components::Parent;
using Components::SkeletonRef;
using Mathematics::Matrix4x4;

using BoneSocketCharacters::CharacterOf;
using BoneSocketCharacters::FindPosedSkeleton;
using BoneSocketCharacters::kNoBone;
using BoneSocketCharacters::NamedModel;
using BoneSocketCharacters::NameOf;
using BoneSocketCharacters::PosedSkeleton;
using BoneSocketCharacters::ResolveNamedBone;
using BoneSocketCharacters::SlotModelGuid;
using BoneSocketCharacters::SpaceOfCharacter;

static_assert(BoneSocket::kBoneNameCapacity == SkeletonData::kMaxBoneKeyBytes + 1, "a socket holds every bone key");

// Whether an Attached socket on `runtimeId` adds its bone to the runtime's watch. A watched bone puts a skinned body on
// the CPU pose path, so a socket that the model factory made on a skinned model watches only while it carries a child,
// a mesh, a camera or a light. A user's socket always watches: a script may read it.
bool WatchesItsBone(ECS::World& world,
                    ECS::EntityHandle socketEntity,
                    const BoneSocket& socket,
                    uint32 runtimeId,
                    Components::ParentRelationIndex& index)
{
    if (!socket.MadeByModelFactory || runtimeId == 0 ||
        SkeletonStore::Instance().GetRuntimeKind(runtimeId) != SkeletonRuntimeKind::Skin)
        return true;
    if (world.GetComponent<MeshRenderer>(socketEntity) || world.GetComponent<Components::Camera>(socketEntity) ||
        world.GetComponent<Components::Light>(socketEntity))
        return true;
    const auto* children = index.GetSources(world, socketEntity);
    return children && !children->empty();
}

// The first entity of the pose subtree of `animated`, other than `animated`, that has a SkeletonRef.
ECS::EntityHandle FirstSkeletonRefHolder(ECS::World& world,
                                         ECS::EntityHandle animated,
                                         Components::ParentRelationIndex& index,
                                         std::vector<ECS::EntityHandle>& subtree)
{
    CollectPoseSubtree(world, animated, index, subtree);
    for (size_t i = 1; i < subtree.size(); ++i)
    {
        if (world.GetComponent<SkeletonRef>(subtree[i]))
            return subtree[i];
    }
    return {};
}

// The walk up from the parent of `socket` stops at the first entity that has a SkeletonRef or an Animator. A
// SkeletonRef names the character's runtime. An Animator with no SkeletonRef wraps a model: the first SkeletonRef
// holder of its pose subtree is the character. No such holder gives no character.
CharacterOf FindCharacterOf(ECS::World& world,
                            ECS::EntityHandle socket,
                            Components::ParentRelationIndex& index,
                            std::vector<ECS::EntityHandle>& subtree)
{
    const Parent* parent = world.GetComponent<Parent>(socket);
    ECS::EntityHandle current = parent ? parent->Entity : ECS::EntityHandle{};
    for (size_t depth = 0; depth < Components::kMaxHierarchyDepth && current.IsValid() && world.IsValid(current);
         ++depth)
    {
        if (world.GetComponent<SkeletonRef>(current))
            return {current, current};
        if (world.GetComponent<Animator>(current))
        {
            const ECS::EntityHandle holder = FirstSkeletonRefHolder(world, current, index, subtree);
            return holder.IsValid() ? CharacterOf{holder, current} : CharacterOf{};
        }
        parent = world.GetComponent<Parent>(current);
        current = parent ? parent->Entity : ECS::EntityHandle{};
    }
    return {};
}

// The load of a model, as a socket that waits for its character reads it.
enum class ModelLoad : uint8
{
    InFlight,   // The load request of the model runs.
    Loaded,     // The model loaded with a skeleton; the entity that holds it comes with the model's entities.
    CannotLoad, // The model failed to load, the asset is not a model, or the project has no such model.
    NoSkeleton, // The model loaded and has no skeleton.
};

// A model named by an entity above a socket, its load, and its name when it is resident.
struct ModelAbove
{
    ECS::EntityHandle Entity;
    GUID Model;
    ModelLoad Load = ModelLoad::NoSkeleton;
    std::string Name;
};

ModelAbove LoadOfModel(AssetManager& assets, ECS::EntityHandle entity, const GUID& model)
{
    // A frame system may ask each frame: the manager starts the load once and answers from its records after that.
    // Only a request in flight waits: every other answer is final until an edit or a SkeletonRef marks the socket.
    const AssetRequestResult request = assets.GetAssetOrRequestLoad(model);
    ModelAbove found{entity, model, ModelLoad::CannotLoad, {}};
    if (request.State == AssetRequestState::Loading)
    {
        found.Load = ModelLoad::InFlight;
        return found;
    }
    if (!request.Instance)
        return found;
    found.Name = request.Instance->GetName();
    const auto* loaded = dynamic_cast<const ModelAsset*>(request.Instance.get());
    if (request.Instance->IsLoading())
        found.Load = ModelLoad::InFlight;
    else if (loaded && loaded->IsLoaded())
        found.Load = loaded->GetSkeletonId() == 0 ? ModelLoad::NoSkeleton : ModelLoad::Loaded;
    return found;
}

// For a socket with no character: the nearest model above it that can still give it a skeleton, else the nearest
// model above it that has no skeleton. A built-in shape is no model. The walk stops where FindCharacterOf stops with no
// holder, at an Animator.
ModelAbove FindModelAbove(ECS::World& world, ECS::EntityHandle socket)
{
    ModelAbove noSkeleton;
    AssetManager* assets = EngineCore::GetInstance().TryGetAssetManager();
    if (!assets)
        return noSkeleton;
    const Parent* parent = world.GetComponent<Parent>(socket);
    ECS::EntityHandle current = parent ? parent->Entity : ECS::EntityHandle{};
    for (size_t depth = 0; depth < Components::kMaxHierarchyDepth && current.IsValid() && world.IsValid(current);
         ++depth)
    {
        const auto* mesh = world.GetComponent<MeshRenderer>(current);
        const GUID modelGuid = mesh ? mesh->modelAssetGuid.ToGuid() : GUID::Null();
        if (!modelGuid.IsNull() && !PrimitiveGenerator::IsPrimitive(modelGuid))
        {
            ModelAbove model = LoadOfModel(*assets, current, modelGuid);
            if (model.Load != ModelLoad::NoSkeleton)
                return model;
            if (!noSkeleton.Entity.IsValid())
                noSkeleton = std::move(model);
        }
        if (world.GetComponent<Animator>(current))
            break;
        parent = world.GetComponent<Parent>(current);
        current = parent ? parent->Entity : ECS::EntityHandle{};
    }
    return noSkeleton;
}

// Appends to `out` every entity above `entity` that holds a SkeletonRef or an Animator: the pose walk goes through a
// nested Animator, so the character search of a socket below any of them can find `entity`. Nothing for an entity that
// is not alive.
void AppendCharacterAncestors(ECS::World& world, ECS::EntityHandle entity, std::vector<ECS::EntityHandle>& out)
{
    const Parent* parent = world.IsValid(entity) ? world.GetComponent<Parent>(entity) : nullptr;
    ECS::EntityHandle current = parent ? parent->Entity : ECS::EntityHandle{};
    for (size_t depth = 0; depth < Components::kMaxHierarchyDepth && current.IsValid() && world.IsValid(current);
         ++depth)
    {
        if (world.GetComponent<SkeletonRef>(current) || world.GetComponent<Animator>(current))
            out.push_back(current);
        parent = world.GetComponent<Parent>(current);
        current = parent ? parent->Entity : ECS::EntityHandle{};
    }
}

// The humanoid rig that the model of a character publishes; null while the model loads and for a model with no rig.
std::shared_ptr<const Animation::HumanoidRig> PublishedRigOf(const SkeletonRef& skeletonRef,
                                                             const SkeletonRuntimeState* runtime)
{
    AssetManager* assets = EngineCore::GetInstance().TryGetAssetManager();
    const GUID modelGuid = SlotModelGuid(skeletonRef, runtime);
    return assets && !modelGuid.IsNull() ? ModelAsset::FindPublishedHumanoidRig(*assets, modelGuid) : nullptr;
}

// The bone that the humanoid `slot` maps to. Else kNoBone, and `missing` says why: NoBone when the slot is
// None or the rig maps no such slot, Pending while the model loads, NoPose when the model failed to load.
uint32 ResolveSlotBone(Animation::HumanBone slot, const SkeletonRef& skeletonRef, const SkeletonRuntimeState* runtime,
                       const SkeletonData& skeleton, BoneSocketState& missing)
{
    missing = BoneSocketState::NoBone;
    if (slot == Animation::HumanBone::None)
        return kNoBone;
    const GUID modelGuid = SlotModelGuid(skeletonRef, runtime);
    AssetManager* assets = EngineCore::GetInstance().TryGetAssetManager();
    if (modelGuid.IsNull() || !assets)
        return kNoBone;
    const std::shared_ptr<const Animation::HumanoidRig> rig = ModelAsset::FindPublishedHumanoidRig(*assets, modelGuid);
    if (!rig)
    {
        // A model publishes its rig when it loads. A model that failed to load publishes none.
        const SharedPtr<Asset> model = assets->GetAsset(modelGuid);
        if (model && model->HasFailed())
            missing = BoneSocketState::NoPose;
        else if (!model || !model->IsLoaded())
            missing = BoneSocketState::Pending;
        return kNoBone;
    }
    for (const Animation::HumanoidBoneMapping& mapping : rig->BoneMap())
    {
        if (mapping.Canonical != slot)
            continue;
        const uint32 bone = rig->ResolveSourceBone(mapping, skeleton);
        return bone < skeleton.BoneCount ? bone : kNoBone;
    }
    return kNoBone;
}

// Clears the watch that this pass wrote on a runtime, unless the runtime's slot now holds another runtime.
void ReleaseWatch(SkeletonStore& store, uint32 runtimeId, uint64 generation)
{
    SkeletonRuntimeState* runtime = store.GetRuntime(runtimeId);
    if (!runtime || store.GetRuntimeGeneration(runtimeId) != generation)
        return;
    runtime->WatchedBones.clear();
    runtime->WatchedBoneInMesh.clear();
    runtime->WatchedFrame = 0;
    runtime->WatchedSkeletonId = 0;
    runtime->WatchedSpace = {};
}

// Pending and NoBone retry each frame: they are few, and a rig or a bone name can arrive in any frame. NoPose retries
// each frame while the model loads with no holder of its skeleton, else only when a load writes its skeleton again: a
// model that failed to load stays failed until then.
bool NeedsRetry(const BoneSocketResolution& resolution, const SkeletonStore& store)
{
    if (resolution.State == BoneSocketState::NoPose)
        return resolution.WaitsForModel ||
               store.GetSkeletonWriteStamp(resolution.SkeletonId) != resolution.SkeletonWriteStamp;
    return resolution.State == BoneSocketState::Pending || resolution.State == BoneSocketState::NoBone;
}

bool NeedsFix(BoneSocketState state)
{
    return state == BoneSocketState::NoCharacter || state == BoneSocketState::NoBone || state == BoneSocketState::NoPose;
}

// What the character lacks for `socket`, as the end of a sentence that starts with the character's name. `hasRig`
// tells a rig that does not map the slot from no rig at all.
std::string DescribeMissingBone(const BoneSocket& socket, bool hasRig)
{
    const std::string_view boneName = socket.BoneNameView();
    const bool bySlot = socket.HumanBone != Animation::HumanBone::None;
    const std::string slot = bySlot ? IdentifierToWords(Animation::HumanBoneToString(socket.HumanBone)) : "";
    const std::string bone = "no bone '" + std::string(boneName) + "'";
    if (!boneName.empty() && bySlot)
        return hasRig ? "has " + bone + ", and its humanoid rig does not map " + slot
                      : "has " + bone + " and no humanoid rig to map " + slot;
    if (!boneName.empty())
        return "has " + bone;
    if (bySlot)
        return hasRig ? "has a humanoid rig that does not map " + slot : "has no humanoid rig to map " + slot;
    return "gets no bone, because the socket names none";
}

// The model of a slot socket's character when that model failed to load, else null.
SharedPtr<Asset> FailedSlotModel(const BoneSocket& socket, const SkeletonRef* skeletonRef)
{
    const SkeletonRuntimeState* runtime =
        skeletonRef ? SkeletonStore::Instance().GetRuntime(skeletonRef->runtimeId) : nullptr;
    AssetManager* assets = EngineCore::GetInstance().TryGetAssetManager();
    if (socket.HumanBone == Animation::HumanBone::None || !skeletonRef || !assets)
        return nullptr;
    SharedPtr<Asset> model = assets->GetAsset(SlotModelGuid(*skeletonRef, runtime));
    return model && model->HasFailed() ? model : nullptr;
}

// The model of a character whose SkeletonRef holds no skeleton: its source model, else the model of its runtime.
ModelAbove ModelOfHolder(const CharacterOf& character, const SkeletonRef& skeletonRef)
{
    AssetManager* assets = EngineCore::GetInstance().TryGetAssetManager();
    const SkeletonRuntimeState* runtime = SkeletonStore::Instance().GetRuntime(skeletonRef.runtimeId);
    const GUID model = SlotModelGuid(skeletonRef, runtime);
    if (!assets || model.IsNull())
        return {};
    return LoadOfModel(*assets, character.Root, model);
}

// The texts of a state that needs no more than `statement`: the log line names the socket before it, and the notice in
// the socket's own inspector is the statement alone.
void SetSocketText(const std::string& socketName, const std::string& statement,
                   BoneSocketResolveSystem::StateText& described)
{
    described.Text = "Bone socket '" + socketName + "': " + statement;
    described.Notice = CapitalizeFirstAscii(statement);
}

// The texts of a model that failed to load. The log line keeps its form; the notice names the file and sends the user
// to the Console, which holds the reason of the failure. `pickBone` adds the fix that the Bone field gives.
void SetFailedModelText(const std::string& socketName, const std::string& namedModel, const std::string& owner,
                        bool pickBone, BoneSocketResolveSystem::StateText& described)
{
    const std::string failed = namedModel + " of '" + owner + "' failed to load.";
    described.Problem = BoneSocketResolveSystem::ModelProblem::FailedToLoad;
    described.Text = "Bone socket '" + socketName + "': " + failed + " Fix the model so that it loads" +
                     (pickBone ? ", or pick a bone of the skeleton in the Bone field." : ".");
    described.Notice = CapitalizeFirstAscii(failed) + " The Console has the reason." +
                       (pickBone ? " To use the skeleton now, pick a bone of it in the Bone field." : "");
}

// The text of a socket whose character's model cannot load: the model failed to load, or the project has no such model.
void DescribeModelThatCannotLoad(const ECS::World& world, const std::string& socketName, const ModelAbove& model,
                                 BoneSocketResolveSystem::StateText& described)
{
    const std::string owner = NameOf(world, model.Entity);
    AssetManager* assets = EngineCore::GetInstance().TryGetAssetManager();
    if (model.Name.empty() && assets && !assets->GetRegistry().HasAssetMetadata(model.Model))
    {
        described.Problem = BoneSocketResolveSystem::ModelProblem::NotInProject;
        SetSocketText(socketName,
                      "the model of '" + owner + "' is not in the project. Pick a model for '" + owner +
                          "' that is in the project.",
                      described);
        return;
    }
    SetFailedModelText(socketName, NamedModel(assets, model.Model), owner, false, described);
}

// The text of an Attached socket: the bone it follows, and the slot that names the bone.
std::string DescribeAttached(ECS::World& world, const std::string& socketName, const BoneSocket& socket,
                             const CharacterOf& character)
{
    auto& store = SkeletonStore::Instance();
    const auto* skeletonRef = world.GetComponent<SkeletonRef>(character.Holder);
    const SkeletonData* skeleton = skeletonRef ? store.Get(skeletonRef->skeletonId) : nullptr;
    const SkeletonRuntimeState* runtime = skeletonRef ? store.GetRuntime(skeletonRef->runtimeId) : nullptr;
    BoneSocketState missing = BoneSocketState::NoBone;
    const uint32 bone = skeleton ? ResolveNamedBone(socket.HumanBone, socket.BoneNameView(), *skeletonRef, runtime,
                                                    *skeleton, missing)
                                 : kNoBone;
    if (!skeleton || bone >= skeleton->BoneKeys.size())
        return "Bone socket '" + socketName + "' follows a bone of '" + NameOf(world, character.Root) + "'.";
    std::string text = "Bone socket '" + socketName + "' follows the bone '" + skeleton->BoneKeys[bone] + "' of '" +
                       NameOf(world, character.Root) + "'";
    BoneSocketState slotMissing = BoneSocketState::NoBone;
    if (ResolveSlotBone(socket.HumanBone, *skeletonRef, runtime, *skeleton, slotMissing) == bone)
        text += ", the bone of its humanoid slot " + IdentifierToWords(Animation::HumanBoneToString(socket.HumanBone));
    return text + ".";
}

// Adds to `seeds` each entity that T joined or left in the current lifecycle window. False when the windows cannot
// name them: a window was missed, or the world records no T windows and the count of T rows changed or `writeGate`
// shows a write of the T column. `count` keeps the count of T rows; a null `writeGate` skips the column test.
template<typename T>
bool CollectWindowSeeds(ECS::World& world,
                        bool missedWindow,
                        const ECS::ChangeGate* writeGate,
                        size_t& count,
                        std::vector<ECS::EntityHandle>& seeds)
{
    if (!world.IsLifecycleEventsEnabledFor(ECS::GetComponentTypeId<T>()))
    {
        const size_t rows = world.Query<ECS::Read<T>>().IncludeDisabled().Count();
        const bool countChanged = rows != count;
        count = rows;
        return !countChanged &&
               !(writeGate && world.Query<ECS::Read<T>>().IncludeDisabled().template ColumnChangedSince<T>(*writeGate));
    }
    if (missedWindow)
        return false;
    const std::span<const ECS::EntityHandle> added = world.GetAdded<T>();
    const std::span<const ECS::EntityHandle> removed = world.GetRemoved<T>();
    seeds.insert(seeds.end(), added.begin(), added.end());
    seeds.insert(seeds.end(), removed.begin(), removed.end());
    return true;
}

} // namespace

namespace BoneSocketCharacters
{

ECS::EntityHandle SpaceOfCharacter(ECS::World& world,
                                   ECS::EntityHandle holder,
                                   Components::ParentRelationIndex& index,
                                   std::vector<ECS::EntityHandle>& subtree)
{
    const auto& holderRef = *world.GetComponent<SkeletonRef>(holder);
    const bool ownedByRoot =
        holderRef.ownerMode == Components::SkeletonInstanceOwner::Entity && world.IsValid(holderRef.instanceOwner);
    const ECS::EntityHandle root = ownedByRoot ? holderRef.instanceOwner : holder;
    CollectPoseSubtree(world, root, index, subtree);
    for (const ECS::EntityHandle entity : subtree)
    {
        const auto* skeletonRef = world.GetComponent<SkeletonRef>(entity);
        if (skeletonRef && skeletonRef->runtimeId == holderRef.runtimeId &&
            world.GetComponent<Components::SkinnedMeshRenderer>(entity))
            return entity;
    }
    return root;
}

std::string NameOf(const ECS::World& world, ECS::EntityHandle entity)
{
    const auto* name = world.GetComponent<Name>(entity);
    return name ? std::string(name->View()) : "entity " + entity.ToString();
}

GUID SlotModelGuid(const SkeletonRef& skeletonRef, const SkeletonRuntimeState* runtime)
{
    const GUID modelGuid = skeletonRef.sourceModelGuid.ToGuid();
    return modelGuid.IsNull() && runtime ? runtime->Source.ModelGuid : modelGuid;
}

uint32 ResolveNamedBone(Animation::HumanBone slot, std::string_view boneKey, const SkeletonRef& skeletonRef,
                        const SkeletonRuntimeState* runtime, const SkeletonData& skeleton, BoneSocketState& missing)
{
    const uint32 slotBone = ResolveSlotBone(slot, skeletonRef, runtime, skeleton, missing);
    if (slotBone != kNoBone || missing != BoneSocketState::NoBone)
        return slotBone;
    if (boneKey.empty())
        return kNoBone;
    const uint32 bone = skeleton.FindBoneByKey(boneKey);
    return bone < skeleton.BoneCount ? bone : kNoBone;
}

PosedSkeleton FindPosedSkeleton(ECS::World& world,
                                ECS::EntityHandle entity,
                                Components::ParentRelationIndex& index,
                                std::vector<ECS::EntityHandle>& subtree)
{
    PosedSkeleton found;
    found.Character = FindCharacterOf(world, entity, index, subtree);
    if (!found.Character.Holder.IsValid())
    {
        // A model above the entity that still loads, or that cannot load, is the character's: it has no pose yet.
        const ModelAbove model = FindModelAbove(world, entity);
        found.State = model.Entity.IsValid() && model.Load != ModelLoad::NoSkeleton ? BoneSocketState::NoPose
                                                                                     : BoneSocketState::NoCharacter;
        found.WaitsForModel = model.Entity.IsValid() && model.Load == ModelLoad::InFlight;
        return found;
    }
    auto& store = SkeletonStore::Instance();
    found.Ref = world.GetComponent<SkeletonRef>(found.Character.Holder);
    const SkeletonData* skeleton = store.Get(found.Ref->skeletonId);
    found.Runtime = store.GetRuntime(found.Ref->runtimeId);
    // A runtime id that names no live runtime has no pose yet. Runtime 0 with a skeleton is a still model that draws no
    // skinned mesh.
    const bool staleRuntime = found.Ref->runtimeId != 0 && !found.Runtime;
    found.State = BoneSocketState::NoPose;
    if (!skeleton || skeleton->BoneCount == 0 || staleRuntime || skeleton->InverseBind.size() < skeleton->BoneCount * 16u)
        return found;
    found.Skeleton = skeleton;
    found.State = BoneSocketState::Attached;
    return found;
}

std::string NamedModel(AssetManager* assets, const GUID& model)
{
    const SharedPtr<Asset> instance = assets ? assets->GetAsset(model) : nullptr;
    std::filesystem::path file = instance ? instance->GetPath().OnDisk() : std::filesystem::path();
    AssetMetadata metadata;
    if (file.empty() && assets && assets->GetRegistry().TryGetAssetMetadata(model, metadata))
        file = metadata.Path;
    return file.empty() ? "the model" : "the model '" + PathToUtf8(file.filename()) + "'";
}

} // namespace BoneSocketCharacters

void EnableBoneSocketLifecycleEvents(ECS::World& world)
{
    // The id form records the adds and the removes only: the pass reads no disabled window.
    world.EnableLifecycleEvents(ECS::GetComponentTypeId<Parent>());
    world.EnableLifecycleEvents(ECS::GetComponentTypeId<Animator>());
    world.EnableLifecycleEvents(ECS::GetComponentTypeId<SkeletonRef>());
}

BoneSocketResolveSystem::Character BoneSocketResolveSystem::FindCharacter(ECS::World& world, ECS::EntityHandle socket)
{
    Components::ParentRelationIndex index;
    std::vector<ECS::EntityHandle> subtree;
    const CharacterOf character = FindCharacterOf(world, socket, index, subtree);
    return {character.Holder, character.Root};
}

std::vector<BoneSocketResolveSystem::SlotBone> BoneSocketResolveSystem::MappedSlots(ECS::World& world,
                                                                                    ECS::EntityHandle skinned)
{
    std::vector<SlotBone> slots;
    auto& store = SkeletonStore::Instance();
    const auto* skeletonRef = world.GetComponent<SkeletonRef>(skinned);
    const SkeletonData* skeleton = skeletonRef ? store.Get(skeletonRef->skeletonId) : nullptr;
    const SkeletonRuntimeState* runtime = skeletonRef ? store.GetRuntime(skeletonRef->runtimeId) : nullptr;
    if (!skeleton)
        return slots;
    const std::shared_ptr<const Animation::HumanoidRig> rig = PublishedRigOf(*skeletonRef, runtime);
    if (!rig)
        return slots;
    for (const Animation::HumanoidBoneMapping& mapping : rig->BoneMap())
    {
        const uint32 bone = rig->ResolveSourceBone(mapping, *skeleton);
        if (mapping.Canonical != Animation::HumanBone::None && bone < skeleton->BoneCount)
            slots.push_back({mapping.Canonical, bone});
    }
    std::sort(slots.begin(), slots.end(), [](const SlotBone& left, const SlotBone& right) { return left.Slot < right.Slot; });
    return slots;
}

BoneSocketResolveSystem::StateText BoneSocketResolveSystem::DescribeState(ECS::World& world,
                                                                          ECS::EntityHandle socketEntity,
                                                                          BoneSocketState state)
{
    StateText described;
    const std::string socketName = NameOf(world, socketEntity);
    if (state == BoneSocketState::NoCharacter)
    {
        const ModelAbove model = FindModelAbove(world, socketEntity);
        const bool modelHasNoSkeleton = model.Entity.IsValid() && model.Load == ModelLoad::NoSkeleton;
        const std::string modelReason =
            "the model '" + model.Name + "' of '" + NameOf(world, model.Entity) + "' has no skeleton";
        const std::string reason = modelHasNoSkeleton ? modelReason : "no parent of '" + socketName + "' has a skeleton";
        described.Text = "Bone socket '" + socketName + "' finds no animated character: " + reason + ". Drag '" +
                         socketName + "' onto the character in the Hierarchy.";
        // The notice sits in the socket's own inspector, so it calls the socket "this entity".
        const std::string noticeReason = modelHasNoSkeleton ? modelReason : "no parent of this entity has a skeleton";
        described.Notice =
            CapitalizeFirstAscii(noticeReason) + ". Drag this entity onto the character in the Hierarchy.";
        return described;
    }
    const auto* socket = world.GetComponent<BoneSocket>(socketEntity);
    if (!socket || state == BoneSocketState::Pending)
        return described;
    Components::ParentRelationIndex index;
    std::vector<ECS::EntityHandle> subtree;
    const CharacterOf character = FindCharacterOf(world, socketEntity, index, subtree);
    if (state == BoneSocketState::Attached)
    {
        described.Text = DescribeAttached(world, socketName, *socket, character);
        described.Notice = described.Text;
        return described;
    }
    const auto* skeletonRef = world.GetComponent<SkeletonRef>(character.Holder);
    if (state == BoneSocketState::NoPose)
    {
        const SharedPtr<Asset> failed = FailedSlotModel(*socket, skeletonRef);
        if (!failed)
        {
            const ModelAbove model =
                skeletonRef ? ModelOfHolder(character, *skeletonRef) : FindModelAbove(world, socketEntity);
            if (model.Load == ModelLoad::CannotLoad)
            {
                DescribeModelThatCannotLoad(world, socketName, model, described);
                return described;
            }
            SetSocketText(socketName, "the model of its character is still loading.", described);
            described.IsWaiting = true;
            return described;
        }
        SetFailedModelText(socketName, NamedModel(EngineCore::GetInstance().TryGetAssetManager(), failed->GetGUID()),
                           NameOf(world, character.Root), true, described);
        return described;
    }
    auto& store = SkeletonStore::Instance();
    const SkeletonData* skeleton = skeletonRef ? store.Get(skeletonRef->skeletonId) : nullptr;
    const SkeletonRuntimeState* runtime = skeletonRef ? store.GetRuntime(skeletonRef->runtimeId) : nullptr;
    BoneSocketState missing = BoneSocketState::NoBone;
    // NoBone is the state of the last resolve pass. A socket that names a bone now has an edit that the pass has not
    // seen yet: its stored state stays NoBone until the pass runs, and it reads as Pending, with no text.
    if (skeleton && ResolveNamedBone(socket->HumanBone, socket->BoneNameView(), *skeletonRef, runtime, *skeleton,
                                     missing) != kNoBone)
        return described;
    std::vector<std::string> closest;
    if (skeleton && !socket->BoneNameView().empty())
        closest = skeleton->FindClosestBoneKeys(socket->BoneNameView());
    if (closest.size() == 1)
        described.ClosestBoneKey = closest.front();
    const bool hasRig = skeletonRef && PublishedRigOf(*skeletonRef, runtime);
    const std::string missingBone = "'" + NameOf(world, character.Root) + "' " + DescribeMissingBone(*socket, hasRig);
    described.Text = "Bone socket '" + socketName + "': " + missingBone +
                     ". Pick a bone in the Bone field of the socket's inspector." +
                     DescribeClosestBoneKeys(closest, ClosestBoneKeysReader::Log);
    described.Notice = missingBone + ". Pick a bone in the Bone field." +
                       DescribeClosestBoneKeys(closest, ClosestBoneKeysReader::Inspector);
    return described;
}

BoneSocketResolveSystem::BoneSocketResolveSystem(std::shared_ptr<BoneSocketResolutions> resolutions)
    : m_Resolutions(std::move(resolutions))
{
}

BoneSocketResolveSystem::~BoneSocketResolveSystem()
{
    // The store outlives the schedule, and a watch left on a runtime keeps its character on the CPU pose path.
    ReleaseWatches();
}

void BoneSocketResolveSystem::ReleaseWatches()
{
    auto& store = SkeletonStore::Instance();
    for (const WatchedRuntime& previous : m_WatchedRuntimes)
        ReleaseWatch(store, previous.RuntimeId, previous.Generation);
    m_WatchedRuntimes.clear();
}

void BoneSocketResolveSystem::Update(ECS::World& world, float32 /*deltaTime*/)
{
    bool changed = false;
    m_EndedWaits.clear();
    const ResolveScope scope = MarkSocketsToResolve(world, changed);
    if (scope == ResolveScope::All)
    {
        // An edit of a socket's offsets resolves again and finds the same: that is no change of the table.
        m_PreviousSockets.swap(m_Resolutions->Sockets);
        ResolveAll(world);
        changed = m_Resolutions->Sockets != m_PreviousSockets;
        for (const BoneSocketResolution& before : m_PreviousSockets)
        {
            const auto found = before.WaitsForModel ? m_SocketIndex.find(before.Socket) : m_SocketIndex.end();
            if (found != m_SocketIndex.end())
                NoteEndedWait(before, m_Resolutions->Sockets[found->second]);
        }
    }
    else if (scope == ResolveScope::Marked)
    {
        changed = ResolveMarked(world) || changed;
        changed = RetryUnresolved(world) || changed;
    }
    const bool swingChanged = ResolveSwing(world);
    // A reparent that leaves every resolution equal raises no version: BoneSocketSystem reads the Parent column. A
    // change of chains and shapes alone raises only SwingVersion.
    if (changed)
        ++m_Resolutions->Version;
    if (changed || swingChanged)
        RebuildWatches();
    if (changed)
        WriteStatuses(world);
    if (swingChanged)
        WriteSwingStatuses(world);
}

void BoneSocketResolveSystem::DropBookkeeping()
{
    m_GatesValid = false;
    if (!m_Resolutions->Sockets.empty())
        ++m_Resolutions->Version;
    m_Resolutions->Sockets.clear();
    m_Marked.clear();
    m_SocketIndex.clear();
    m_SwingGatesValid = false;
    if (!m_Resolutions->Chains.empty() || !m_Resolutions->Shapes.empty())
        ++m_Resolutions->SwingVersion;
    m_Resolutions->Chains.clear();
    m_Resolutions->Shapes.clear();
    m_ChainCount = 0;
    m_ShapeCount = 0;
    ReleaseWatches();
}

BoneSocketResolveSystem::ResolveScope BoneSocketResolveSystem::MarkSocketsToResolve(ECS::World& world,
                                                                                    bool& setChanged)
{
    const uint64 entryVersion = world.GetGlobalSystemVersion();
    // A new world, or a clear or in-place restore of this one, leaves no entry of the table valid.
    if (m_WorldId != world.GetWorldId() || m_ResetGeneration != world.GetLifecycleResetGeneration())
    {
        m_WorldId = world.GetWorldId();
        m_ResetGeneration = world.GetLifecycleResetGeneration();
        DropBookkeeping();
    }

    // Consumed on every update: the guard counts the windows that this pass saw.
    m_Seeds.clear();
    m_SkeletonRefSeeds.clear();
    const bool windowsNamed = CollectSeedsFromWindows(world);
    m_WindowsMovedAnEntity = !windowsNamed || !m_Seeds.empty() || !m_SkeletonRefSeeds.empty();
    // A destroyed or disabled socket stamps no column, so the count of enabled sockets shows it this frame.
    const size_t socketCount = world.Query<ECS::Read<BoneSocket>>().Count();
    const uint64 epoch = SkeletonStore::Instance().GetRuntimeCreateEpoch();
    // A world with no socket now and at the last update reads no other column.
    const bool noSocket = m_GatesValid && socketCount == 0 && m_SocketCount == 0;
    ResolveScope scope = ResolveScope::None;
    if (!noSocket)
        scope = (!m_GatesValid || !windowsNamed) ? ResolveScope::All : ResolveScope::Marked;
    if (scope == ResolveScope::Marked)
    {
        m_Marked.assign(m_Resolutions->Sockets.size(), 0u);
        if (socketCount != m_SocketCount ||
            world.Query<ECS::Read<BoneSocket>>().ColumnChangedSince<BoneSocket>(m_SocketGate))
        {
            setChanged = SyncSocketSet(world);
            MarkEditedSockets(world);
        }
        // A reparent and a change of a character's SkeletonRef reach the sockets below the changed entities. The
        // windows name the entities that a remove or a destroy took out of these columns.
        world.Query<ECS::Read<Parent>>().IncludeDisabled().Changed<Parent>(m_ParentGate).Each(
            [this](ECS::EntityHandle entity, const Parent&) { m_Seeds.push_back(entity); });
        world.Query<ECS::Read<SkeletonRef>>().IncludeDisabled().Changed<SkeletonRef>(m_SkeletonRefGate).Each(
            [this](ECS::EntityHandle entity, const SkeletonRef&) { m_SkeletonRefSeeds.push_back(entity); });
        SeedTheCharactersAboveSkeletonRefSeeds(world);
        if (!m_Seeds.empty())
            MarkSocketsReachedFromSeeds(world);
        // A child that joins or leaves a socket is a Parent change; a mesh, a camera or a light that joins or leaves one
        // moves its row, which stamps its BoneSocket and Parent columns.
        if (!m_Seeds.empty())
            MarkSocketsWhoseWatchChanged(world);
        // A new runtime can be the one that a socket with no pose waits for; an Attached socket keeps its own.
        if (epoch != m_RuntimeCreateEpoch)
            MarkUnattachedSockets();
        // A character destroyed on its own keeps its sockets as children and stamps no column of theirs, and a model
        // that reloads in place keeps its SkeletonRefs and runtimes.
        MarkSocketsWhoseCharacterIsGoneOrReloaded(world);
    }

    m_SocketGate.LastRunVersion = entryVersion;
    m_ParentGate.LastRunVersion = entryVersion;
    m_SkeletonRefGate.LastRunVersion = entryVersion;
    m_GatesValid = true;
    m_SocketCount = socketCount;
    m_RuntimeCreateEpoch = epoch;
    return scope;
}

bool BoneSocketResolveSystem::CollectSeedsFromWindows(ECS::World& world)
{
    const bool missedWindow =
        m_WindowGuard.ConsumeAndCheckMissed(world.GetWorldId(), world.GetLifecycleSwapGeneration());
    // Each call keeps its count current, so every call runs.
    const bool parentsNamed = CollectWindowSeeds<Parent>(world, missedWindow, &m_ParentGate, m_ParentCount, m_Seeds);
    const bool skeletonRefsNamed =
        CollectWindowSeeds<SkeletonRef>(world, missedWindow, &m_SkeletonRefGate, m_SkeletonRefCount,
                                        m_SkeletonRefSeeds);
    // No write of an Animator is read: only its add and remove windows and its row count.
    const bool animatorsNamed = CollectWindowSeeds<Animator>(world, missedWindow, nullptr, m_AnimatorCount, m_Seeds);
    return parentsNamed && skeletonRefsNamed && animatorsNamed;
}

bool BoneSocketResolveSystem::RecordQueriedSocket(ECS::EntityHandle socket)
{
    const auto found = m_SocketIndex.find(socket);
    if (found != m_SocketIndex.end())
    {
        m_Seen[found->second] = 1u;
        return false;
    }
    BoneSocketResolution added;
    added.Socket = socket;
    m_Resolutions->Sockets.push_back(added);
    m_Marked.push_back(1u);
    m_Seen.push_back(1u);
    return true;
}

bool BoneSocketResolveSystem::SyncSocketSet(ECS::World& world)
{
    std::vector<BoneSocketResolution>& sockets = m_Resolutions->Sockets;
    m_Seen.assign(sockets.size(), 0u);
    bool changed = false;
    world.Query<ECS::Read<BoneSocket>>().Each(
        [this, &changed](ECS::EntityHandle socket, const BoneSocket&) {
            changed = RecordQueriedSocket(socket) || changed;
        });
    // A socket that left the query leaves the table, and the entries after it keep their order.
    size_t kept = 0;
    for (size_t i = 0; i < sockets.size(); ++i)
    {
        if (!m_Seen[i])
            continue;
        sockets[kept] = sockets[i];
        m_Marked[kept] = m_Marked[i];
        ++kept;
    }
    changed = changed || kept != sockets.size();
    sockets.resize(kept);
    m_Marked.resize(kept);
    if (changed)
        RebuildSocketIndex();
    return changed;
}

void BoneSocketResolveSystem::SeedTheCharactersAboveSkeletonRefSeeds(ECS::World& world)
{
    // A SkeletonRef that joins, leaves or changes inside a pose subtree can change the character or the skinned entity
    // of each socket below the root of any subtree that holds it, so every such root above it is a seed too.
    for (const ECS::EntityHandle entity : m_SkeletonRefSeeds)
    {
        m_Seeds.push_back(entity);
        AppendCharacterAncestors(world, entity, m_Seeds);
    }
}

void BoneSocketResolveSystem::RebuildSocketIndex()
{
    m_SocketIndex.clear();
    const std::vector<BoneSocketResolution>& sockets = m_Resolutions->Sockets;
    for (size_t i = 0; i < sockets.size(); ++i)
        m_SocketIndex.emplace(sockets[i].Socket, static_cast<uint32>(i));
}

void BoneSocketResolveSystem::MarkEditedSockets(ECS::World& world)
{
    world.Query<ECS::Read<BoneSocket>>().Changed<BoneSocket>(m_SocketGate).Each(
        [this](ECS::EntityHandle socket, const BoneSocket&) {
            const auto found = m_SocketIndex.find(socket);
            if (found != m_SocketIndex.end())
                m_Marked[found->second] = 1u;
        });
}

void BoneSocketResolveSystem::MarkSocketsReachedFromSeeds(ECS::World& world)
{
    m_Reached.clear();
    for (const ECS::EntityHandle seed : m_Seeds)
    {
        // A seed that an earlier seed reached has its subtree in the set already.
        if (!m_Reached.insert(seed).second)
            continue;
        Components::DescendantsOf(world, seed, m_ParentIndex, m_Descendants);
        m_Reached.insert(m_Descendants.begin(), m_Descendants.end());
    }
    // A socket at or below a seed has a new chain, and an Attached socket whose skinned entity is there has a new
    // space. A socket that is not Attached can find a character that moved in beside it.
    const std::vector<BoneSocketResolution>& sockets = m_Resolutions->Sockets;
    for (size_t i = 0; i < sockets.size(); ++i)
    {
        const BoneSocketResolution& resolution = sockets[i];
        if (resolution.State != BoneSocketState::Attached || m_Reached.contains(resolution.Socket) ||
            m_Reached.contains(resolution.Skinned))
            m_Marked[i] = 1u;
    }
}

void BoneSocketResolveSystem::MarkUnattachedSockets()
{
    const std::vector<BoneSocketResolution>& sockets = m_Resolutions->Sockets;
    for (size_t i = 0; i < sockets.size(); ++i)
    {
        if (sockets[i].State != BoneSocketState::Attached)
            m_Marked[i] = 1u;
    }
}

void BoneSocketResolveSystem::MarkSocketsWhoseWatchChanged(ECS::World& world)
{
    const std::vector<BoneSocketResolution>& sockets = m_Resolutions->Sockets;
    for (size_t i = 0; i < sockets.size(); ++i)
    {
        const BoneSocketResolution& resolution = sockets[i];
        if (m_Marked[i] || resolution.State != BoneSocketState::Attached)
            continue;
        const auto* socket = world.GetComponent<BoneSocket>(resolution.Socket);
        if (socket && WatchesItsBone(world, resolution.Socket, *socket, resolution.RuntimeId, m_ParentIndex) !=
                          resolution.Watched)
            m_Marked[i] = 1u;
    }
}

void BoneSocketResolveSystem::MarkSocketsWhoseCharacterIsGoneOrReloaded(const ECS::World& world)
{
    const auto& store = SkeletonStore::Instance();
    const std::vector<BoneSocketResolution>& sockets = m_Resolutions->Sockets;
    for (size_t i = 0; i < sockets.size(); ++i)
    {
        const BoneSocketResolution& resolution = sockets[i];
        const bool gone = !world.IsValid(resolution.Skinned) || !world.IsValid(resolution.Holder) ||
                          store.GetRuntimeGeneration(resolution.RuntimeId) != resolution.RuntimeGeneration;
        const bool reloaded = store.GetSkeletonWriteStamp(resolution.SkeletonId) != resolution.SkeletonWriteStamp;
        if (resolution.State == BoneSocketState::Attached && (gone || reloaded))
            m_Marked[i] = 1u;
    }
}

bool BoneSocketResolveSystem::ResolveMarked(ECS::World& world)
{
    bool changed = false;
    std::vector<BoneSocketResolution>& sockets = m_Resolutions->Sockets;
    for (size_t i = 0; i < sockets.size(); ++i)
    {
        if (!m_Marked[i])
            continue;
        const BoneSocketResolution resolved = ResolveSocket(world, sockets[i].Socket);
        if (resolved == sockets[i])
            continue;
        NoteEndedWait(sockets[i], resolved);
        sockets[i] = resolved;
        changed = true;
    }
    return changed;
}

BoneSocketResolution BoneSocketResolveSystem::ResolveSocket(ECS::World& world,
                                                          ECS::EntityHandle socketEntity)
{
    ++m_ResolveCount;
    BoneSocketResolution resolution;
    resolution.Socket = socketEntity;
    const auto* socket = world.GetComponent<BoneSocket>(socketEntity);
    if (!socket)
    {
        resolution.State = BoneSocketState::NoCharacter;
        return resolution;
    }
    const PosedSkeleton posed = FindPosedSkeleton(world, socketEntity, m_ParentIndex, m_Subtree);
    const CharacterOf& character = posed.Character;
    resolution.WaitsForModel = posed.WaitsForModel;
    auto& store = SkeletonStore::Instance();
    if (character.Holder.IsValid())
    {
        resolution.Holder = character.Holder;
        resolution.SkeletonId = posed.Ref->skeletonId;
        resolution.SkeletonWriteStamp = store.GetSkeletonWriteStamp(posed.Ref->skeletonId);
    }
    const SkeletonRef* skeletonRef = posed.Ref;
    const SkeletonData* skeleton = posed.Skeleton;
    const SkeletonRuntimeState* runtime = posed.Runtime;
    // Runtime 0 with a skeleton is a still model: its sockets sit at the rest frames of their bones.
    if (!skeleton)
    {
        resolution.State = posed.State;
        return resolution;
    }

    BoneSocketState missing = BoneSocketState::NoBone;
    const uint32 bone =
        ResolveNamedBone(socket->HumanBone, socket->BoneNameView(), *skeletonRef, runtime, *skeleton, missing);
    if (bone == kNoBone)
    {
        resolution.State = missing;
        return resolution;
    }
    resolution.State = BoneSocketState::Attached;
    resolution.Skinned = SpaceOfCharacter(world, character.Holder, m_ParentIndex, m_Subtree);
    resolution.RuntimeId = skeletonRef->runtimeId;
    resolution.RuntimeGeneration = store.GetRuntimeGeneration(skeletonRef->runtimeId);
    resolution.Bone = bone;
    resolution.Watched = WatchesItsBone(world, socketEntity, *socket, skeletonRef->runtimeId, m_ParentIndex);
    if (!runtime)
    {
        const uint32 bones[] = {bone};
        Animation::RestFramesOf(*skeleton, bones, m_Workspace, m_RestWorld, m_BindFrames);
        resolution.RestFrame = m_BindFrames.front();
    }
    return resolution;
}

void BoneSocketResolveSystem::ResolveAll(ECS::World& world)
{
    m_Resolutions->Sockets.clear();
    world.Query<ECS::Read<BoneSocket>>().Each([this, &world](ECS::EntityHandle socket, const BoneSocket&) {
        m_Resolutions->Sockets.push_back(ResolveSocket(world, socket));
    });
    m_Marked.assign(m_Resolutions->Sockets.size(), 1u);
    RebuildSocketIndex();
}

bool BoneSocketResolveSystem::RetryUnresolved(ECS::World& world)
{
    bool changed = false;
    const auto& store = SkeletonStore::Instance();
    for (size_t i = 0; i < m_Resolutions->Sockets.size(); ++i)
    {
        BoneSocketResolution& resolution = m_Resolutions->Sockets[i];
        // A socket that this update resolved needs no retry.
        if (m_Marked[i] || !NeedsRetry(resolution, store))
            continue;
        const BoneSocketResolution retried = ResolveSocket(world, resolution.Socket);
        if (retried == resolution)
            continue;
        NoteEndedWait(resolution, retried);
        resolution = retried;
        changed = true;
    }
    return changed;
}

bool BoneSocketResolveSystem::KeepsWatchedFrames(const BoneSocketResolution& group, uint32 watchedSkeletonId) const
{
    if (watchedSkeletonId != group.SkeletonId)
        return false;
    return std::any_of(m_WatchedRuntimes.begin(), m_WatchedRuntimes.end(), [&group](const WatchedRuntime& previous) {
        return previous.RuntimeId == group.RuntimeId && previous.Generation == group.RuntimeGeneration &&
               previous.SkeletonWriteStamp == group.SkeletonWriteStamp;
    });
}

void BoneSocketResolveSystem::RebuildWatches()
{
    // The watched Attached sockets and the joints of the bound swing chains and their shapes, grouped by runtime, each
    // bone once, in ascending bone order.
    std::vector<BoneSocketResolution> attached;
    for (const BoneSocketResolution& resolution : m_Resolutions->Sockets)
    {
        if (resolution.State == BoneSocketState::Attached && resolution.Watched)
            attached.push_back(resolution);
    }
    AppendSwingRequests(attached);
    std::sort(attached.begin(), attached.end(), [](const BoneSocketResolution& left, const BoneSocketResolution& right) {
        return left.RuntimeId != right.RuntimeId ? left.RuntimeId < right.RuntimeId : left.Bone < right.Bone;
    });

    auto& store = SkeletonStore::Instance();
    std::vector<WatchedRuntime> watched;
    for (size_t first = 0; first < attached.size();)
    {
        size_t last = first;
        while (last < attached.size() && attached[last].RuntimeId == attached[first].RuntimeId)
            ++last;
        const BoneSocketResolution& group = attached[first];
        SkeletonRuntimeState* runtime = store.GetRuntime(group.RuntimeId);
        const SkeletonData* skeleton = store.Get(group.SkeletonId);
        if (runtime && skeleton && store.GetRuntimeGeneration(group.RuntimeId) == group.RuntimeGeneration)
        {
            const bool sameSkeleton = KeepsWatchedFrames(group, runtime->WatchedSkeletonId);
            std::vector<WatchedBone> bones;
            std::vector<Matrix4x4> frames;
            // The bones with no kept frame, and their places in `frames`.
            m_BindBones.clear();
            m_BindSlots.clear();
            for (size_t i = first; i < last; ++i)
            {
                const uint32 bone = attached[i].Bone;
                if (!bones.empty() && bones.back().Bone == bone)
                    continue;
                bones.push_back(WatchedBone{bone});
                const auto kept = std::find_if(runtime->WatchedBones.begin(), runtime->WatchedBones.end(),
                                               [bone](const WatchedBone& entry) { return entry.Bone == bone; });
                const size_t keptIndex = static_cast<size_t>(kept - runtime->WatchedBones.begin());
                if (sameSkeleton && kept != runtime->WatchedBones.end() && keptIndex < runtime->WatchedBoneInMesh.size())
                {
                    frames.push_back(runtime->WatchedBoneInMesh[keptIndex]);
                    continue;
                }
                m_BindSlots.push_back(frames.size());
                m_BindBones.push_back(bone);
                frames.push_back(Matrix4x4::Identity());
            }
            // A Pose runtime draws no skin: before its first copy, each bone sits at its rest frame.
            if (store.GetRuntimeKind(group.RuntimeId) == SkeletonRuntimeKind::Pose)
                Animation::RestFramesOf(*skeleton, m_BindBones, m_Workspace, m_RestWorld, m_BindFrames);
            else
                Animation::BindFramesOf(*skeleton, m_BindBones, m_Workspace, m_RestWorld, m_BindFrames);
            for (size_t i = 0; i < m_BindSlots.size(); ++i)
                frames[m_BindSlots[i]] = m_BindFrames[i];
            runtime->WatchedBones = std::move(bones);
            runtime->WatchedBoneInMesh = std::move(frames);
            runtime->WatchedSkeletonId = group.SkeletonId;
            runtime->WatchedSpace = group.Skinned;
            if (!m_BindBones.empty())
                runtime->WatchedFrame = 0;
            watched.push_back(WatchedRuntime{group.RuntimeId, group.RuntimeGeneration, group.SkeletonWriteStamp});
        }
        first = last;
    }

    // A runtime that no socket, chain or shape watches any more releases its watch, unless its slot now holds another
    // runtime.
    for (const WatchedRuntime& previous : m_WatchedRuntimes)
    {
        const bool stillWatched = std::any_of(watched.begin(), watched.end(), [&previous](const WatchedRuntime& entry) {
            return entry.RuntimeId == previous.RuntimeId && entry.Generation == previous.Generation;
        });
        if (!stillWatched)
            ReleaseWatch(store, previous.RuntimeId, previous.Generation);
    }
    m_WatchedRuntimes = std::move(watched);
}

void BoneSocketResolveSystem::NoteEndedWait(const BoneSocketResolution& before, const BoneSocketResolution& after)
{
    if (before.WaitsForModel && !after.WaitsForModel && before.State == after.State)
        m_EndedWaits.push_back(after.Socket);
}

void BoneSocketResolveSystem::WriteStatuses(ECS::World& world)
{
    for (const BoneSocketResolution& resolution : m_Resolutions->Sockets)
    {
        // Every socket holds its status (RequiredComponents), so the write takes no archetype move.
        const auto* status = world.IsValid(resolution.Socket) ? world.GetComponent<BoneSocketStatus>(resolution.Socket)
                                                              : nullptr;
        if (!status)
            continue;
        const bool stateChanged = status->State != resolution.State;
        const bool waitEnded =
            std::find(m_EndedWaits.begin(), m_EndedWaits.end(), resolution.Socket) != m_EndedWaits.end();
        if (!stateChanged && !waitEnded)
            continue;
        if (stateChanged)
            world.GetComponentForWrite<BoneSocketStatus>(resolution.Socket)->State = resolution.State;
        // One line for a state that the user must fix, also when a wait for a model ends in it. Pending, Attached and
        // a wait are silent: they end by themselves.
        if (!NeedsFix(resolution.State))
            continue;
        const StateText text = DescribeState(world, resolution.Socket, resolution.State);
        if (!text.IsWaiting)
            Logger::Log::Warning("{}", text.Text);
    }
}

} } // namespace GameEngine::Engine::Renderer

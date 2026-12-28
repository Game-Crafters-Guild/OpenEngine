#include "ECSModules/Rendering/Systems/SkinningUploadSystem.h"
#include "Engine/Rendering/GPUAnimationDataStore.h"
#include "Engine/Rendering/RenderServices.h"
#include "Engine/Rendering/RetargetGPUDataStore.h"
#include "Engine/Rendering/RetargetRenderFeature.h"
#include "Engine/Rendering/SkinPaletteAtlas.h"
#include "ECSModules/Rendering/SkeletonStore.h"
#include "Rendering/Core/Device.h"

#include "ECS/World.h"
#include "ECS/Query.h"
#include "Components/Animation/SkeletonRef.h"

#include "Engine/Rendering/SkinDiag.h"
#include "Logger/Logger.h"

#include <algorithm>

namespace GameEngine { namespace Engine::Renderer {

void SkinningUploadSystem::Update(ECS::World& world, float32 /*deltaTime*/) {
    RenderServices* rs = m_RenderServices;
    if (!rs)
        return;

    auto* device = rs->GetDevice();
    if (!device) return;

    auto& store = SkeletonStore::Instance();
    const SkeletonStore::SystemTickScope systemTick(store);

    const auto& gpuStore = rs->GetGPUAnimationDataStore();
    const auto& retargetStore = rs->GetRetargetRenderFeature().GetDataStore();

    // Collect each runtime once, compute runtimes too, so a CPU fallback reuses the same storage.
    const size_t slots = store.GetRuntimeHighWaterMark();
    m_SeenRuntimes.Clear();
    m_Uploads.clear();
    world.Query<ECS::Read<GameEngine::Components::SkeletonRef>>()
        .Each([&](ECS::EntityHandle, const GameEngine::Components::SkeletonRef& sref) {
            const uint32 id = sref.runtimeId;
            if (id == 0 || id > slots || m_SeenRuntimes.Contains(id))
                return;
            m_SeenRuntimes.Insert(id);
            m_Uploads.push_back(id);
        });

    // Compute and retargeting own their atlas slots. Pose-only runtimes have no palette.
    std::erase_if(m_Uploads, [&](uint32 id) {
        return gpuStore.IsGPUHandled(id) || retargetStore.IsRetargetGPUHandled(id)
            || store.GetRuntimeKind(id) != SkeletonRuntimeKind::Skin;
    });
    // Preserve slot order, including which runtimes get space when the atlas fills.
    std::sort(m_Uploads.begin(), m_Uploads.end());
    for (uint32 rtId : m_Uploads) {
        auto* runtime = store.GetRuntime(rtId);
        if (!runtime) continue;
        const uint32 skelId = store.GetRuntimeSkeletonId(rtId);
        const SkeletonData* sk = store.Get(skelId);
        if (!sk) continue;

        constexpr size_t kFloatsPerMatrix = 16u;
        const size_t jointCount =
            (sk->SkinJointCount > 0) ? static_cast<size_t>(sk->SkinJointCount) : static_cast<size_t>(sk->BoneCount);
        if (jointCount == 0u) continue;

        if (runtime->CompactSkinMatrices.size() / kFloatsPerMatrix < jointCount)
        {
            // Never read past CompactSkinMatrices; retire to the identity block so the mesh renders bind pose.
            runtime->SetAtlasPaletteOffset(SkinPaletteAtlas::kIdentityPaletteOffsetBones);
            continue;
        }

        // Upload into the shared palette atlas SSBO.
        auto& atlas = rs->GetSkinPaletteAtlas();
        auto alloc = atlas.Upload(rtId, runtime->CompactSkinMatrices, static_cast<uint32>(jointCount));
        if (alloc.valid)
        {
            runtime->SetAtlasPaletteOffset(alloc.OffsetInBones());
            if (SkinDiag::IsEnabled())
            {
                Logger::Log::Debug("[SkinDiag] Upload: rtId={} skelId={} joints={} atlasOffset={}",
                                   rtId, skelId, jointCount, runtime->AtlasPaletteOffsetBones);
            }
        }
        else
        {
            // Retire the offset to the identity block so overflowed meshes render in bind pose;
            // keeping the previous offset would read a slot now owned by another runtime (wrong pose).
            // SkinPaletteAtlas records the drop and logs once per overflow episode.
            runtime->SetAtlasPaletteOffset(SkinPaletteAtlas::kIdentityPaletteOffsetBones);
        }
    }
}

} } // namespace GameEngine::Engine::Renderer


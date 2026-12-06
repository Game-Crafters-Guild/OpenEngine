// The WebLibrary module's exports under node (Tests/Wasm/WebLibraryAbiSmoke.mjs drives them):
// the same ABI objects the page's module links, with this headless boot in place of
// ge_create, whose window and WebGPU device need a browser page. The boot brings up the
// engine and an empty primary world exactly as ge_create does once its device exists.

#include "AbiErrors.h"

#include "Assets/AssetManager.h"
#include "Components/Rendering/LocalBounds.h"
#include "Components/Transform.h"
#include "Core/Application.h"
#include "Core/Engine.h"
#include "ECS/Entity.h"
#include "Logger/Logger.h"
#include "Scripting/ScriptsConfig.h"
#include "WorldTestAccess.h"

#include <emscripten/emscripten.h>
#include <emscripten/threading.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>

namespace
{

std::unique_ptr<GameEngine::Application> g_Application;

// malloc calls on the main thread, where the ABI runs: the driver reads it around ABI calls.
std::atomic<unsigned> g_MainThreadMallocs{0};

// Waits on the promise the driver puts in Module.smokeGate: a suspension the driver ends.
EM_ASYNC_JS(void, WaitForSmokeGate, (), { await Module['smokeGate']; });

} // namespace

extern "C"
{

void* __real_malloc(std::size_t size);

/// Every malloc in this module, operator new's included (the link wraps malloc: Tests/Wasm/CMakeLists.txt).
void* __wrap_malloc(std::size_t size)
{
    if (emscripten_is_main_runtime_thread())
        g_MainThreadMallocs.fetch_add(1, std::memory_order_relaxed);
    return __real_malloc(size);
}

/// Boots the engine headless with an empty primary world; 0 on success.
EMSCRIPTEN_KEEPALIVE int smoke_boot()
{
    using namespace GameEngine;
    if (g_Application)
        return 0;
    Logger::Log::Config logConfig;
    logConfig.GlobalMinLevel = Logger::LogLevel::Warning;
    Logger::Log::Initialize(logConfig);

    ScriptsConfig scriptsConfig;
    scriptsConfig.disableClr = true;
    scriptsConfig.enableHotReload = false;
    EngineCore::GetInstance().SetScriptsConfig(scriptsConfig);

    ApplicationConfig config;
    config.Name = "WebLibraryAbiSmoke";
    config.AssetDirectory = "/Assets";
    config.WorkspaceDirectory = "/.workspace";
    g_Application = std::make_unique<Application>(config);
    if (!g_Application->Initialize())
        return 1;
    EngineCore::GetInstance().GetAssetManager().WaitForStartupScan(kAssetSourceAliasProject);
    return EngineCore::GetInstance().EnsurePrimaryWorld() ? 0 : 2;
}

/// The write-grant version of the entity's `typeId` column (World::GetEntityColumnVersion): it
/// rises when a write to that column is granted, which is what a Changed<T> system filters on.
EMSCRIPTEN_KEEPALIVE double smoke_column_version(uint64_t entityId, uint64_t typeId)
{
    using namespace GameEngine;
    const ECS::World* world = EngineCore::GetInstance().GetPrimaryWorld();
    return world ? static_cast<double>(world->GetEntityColumnVersion(ECS::EntityHandle::FromBits(entityId), typeId)) : -1.0;
}

/// Sets the version of the slot of the destroyed entity `entityId`, so the next create in that slot
/// issues `version` + 1 (WorldTestAccess::SetDeadSlotVersion); 0 when set, -1 when the entity is alive.
EMSCRIPTEN_KEEPALIVE int smoke_set_dead_slot_version(uint64_t entityId, uint32_t version)
{
    using namespace GameEngine;
    ECS::World* world = EngineCore::GetInstance().GetPrimaryWorld();
    const ECS::EntityHandle entity = ECS::EntityHandle::FromBits(entityId);
    if (!world || world->IsValid(entity))
        return -1;
    ECS::WorldTestAccess::SetDeadSlotVersion(*world, entity.Index, version);
    return 0;
}

/// Writes the entity's Transform rotation and scale through the engine's own FromTRS: `degrees`
/// about the unit axis of (ax, ay, az), then the scale. The position stays. 0 when written, -1 when no such entity.
EMSCRIPTEN_KEEPALIVE int smoke_set_rotation_scale(uint64_t entityId, float ax, float ay, float az, float degrees, float sx,
                                                  float sy, float sz)
{
    using namespace GameEngine;
    ECS::World* world = EngineCore::GetInstance().GetPrimaryWorld();
    auto* transform = world ? world->GetComponentForWrite<Components::Transform>(ECS::EntityHandle::FromBits(entityId)) : nullptr;
    if (!transform)
        return -1;
    const Quaternion rotation = Quaternion::FromAxisAngle(Vector3(ax, ay, az).Normalize(), glm::radians(degrees));
    *transform = Components::Transform::FromTRS(transform->Position, rotation, Vector3(sx, sy, sz));
    return 0;
}

/// Maps the local point (x, y, z) through the entity's Transform as the engine reads it (Basis times
/// the point, plus Position, in double) into out[0..2]. 0 when mapped, -1 when no such entity.
EMSCRIPTEN_KEEPALIVE int smoke_transform_point(uint64_t entityId, double x, double y, double z, double* out)
{
    using namespace GameEngine;
    const ECS::World* world = EngineCore::GetInstance().GetPrimaryWorld();
    const auto* transform = world ? world->GetComponent<Components::Transform>(ECS::EntityHandle::FromBits(entityId)) : nullptr;
    if (!transform)
        return -1;
    const Mathematics::WorldPosition point =
        transform->Position + transform->Basis.Transform(Vector3(static_cast<float>(x), static_cast<float>(y), static_cast<float>(z)));
    out[0] = point.X; out[1] = point.Y; out[2] = point.Z;
    return 0;
}

/// Gives the entity a LocalBounds whose box has `center` and `halfExtents` (x, y, z each), as a
/// mesh would. 0 when set, -1 when no such entity.
EMSCRIPTEN_KEEPALIVE int smoke_set_local_bounds(uint64_t entityId, float cx, float cy, float cz, float hx, float hy, float hz)
{
    using namespace GameEngine;
    ECS::World* world = EngineCore::GetInstance().GetPrimaryWorld();
    const ECS::EntityHandle entity = ECS::EntityHandle::FromBits(entityId);
    if (!world || !world->IsValid(entity))
        return -1;
    if (!world->HasComponent<Components::LocalBounds>(entity))
        world->AddComponentImmediate(entity, Components::LocalBounds{});
    auto* bounds = world->GetComponentForWrite<Components::LocalBounds>(entity);
    bounds->Box.center.x = cx;
    bounds->Box.center.y = cy;
    bounds->Box.center.z = cz;
    bounds->Box.halfExtents.x = hx;
    bounds->Box.halfExtents.y = hy;
    bounds->Box.halfExtents.z = hz;
    return 0;
}

/// The malloc calls made on the main thread since the module started.
EMSCRIPTEN_KEEPALIVE unsigned smoke_main_thread_mallocs()
{
    return g_MainThreadMallocs.load(std::memory_order_relaxed);
}

/// Suspends, as ge_shutdown does while the GPU finishes, inside an export's call scope, until the
/// driver resolves Module.smokeGate; 0 when it ran, -1 when the scope refused it.
EMSCRIPTEN_KEEPALIVE int smoke_suspend()
{
    const GameEngine::WebLibrary::AbiCallScope scope("smoke_suspend");
    if (scope.Refused())
        return -1;
    WaitForSmokeGate();
    return 0;
}

} // extern "C"

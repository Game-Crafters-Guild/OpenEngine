#pragma once

// Test-only seam onto GameUIHost's otherwise-private per-frame steps.
//
// Production hosts drive the host exclusively through SyncDocuments/UpdateAndRender (or the
// SyncAndRender composition); the headless suites pump pointer input/Update/SyncFromWorld
// directly (no world tick or RG render), so this one friend grants the seam instead of
// widening the public API. Friended by GameUIHost.

#include "Engine/GameUI/GameUIHost.h"
#include "Input/KeyCodes.h"

#include <cstdint>

namespace GameEngine
{
namespace ECS
{
class World;
}

struct GameUIHostTestAccess
{
    // A pointer at (x, y) with the primary button held or not: the move, then the
    // primary edge when the held state changes.
    static void SetPointer(GameUIHost& host, float x, float y, bool down)
    {
        host.OnMouseMove({x, y});
        if (down != host.m_PrimaryDown)
            host.DispatchMouseButton(Input::kMouseButton_Left, down);
    }
    // The production end of the pointer stream, which CancelPointer runs when the surface
    // stops receiving the pointer. Driven directly here: the input-path tests hold no
    // pointer source to take away.
    static void EndPointerStream(GameUIHost& host) { host.EndPointerStream(); }
    // Whether Update runs its interactive path (hit test, hover, dispatch).
    static bool IsInteractive(const GameUIHost& host) { return host.m_Interactive; }
    static void Update(GameUIHost& host, float dt, uint32_t w, uint32_t h) { host.Update(dt, w, h); }
    static void SyncFromWorld(GameUIHost& host, ECS::World& world) { host.SyncFromWorld(world); }
    static bool AnyReadyFullscreenSubtree(const GameUIHost& host) { return host.AnyReadyFullscreenSubtree(); }
    // CreateForHost is the only production route to this flag and it also reads a font
    // off disk; the headless tests construct the host directly, so they set it here.
    static void SetNeverClearTarget(GameUIHost& host, bool neverClear) { host.SetNeverClearTarget(neverClear); }
};

} // namespace GameEngine

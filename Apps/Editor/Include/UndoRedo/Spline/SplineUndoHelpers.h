#pragma once

#include "EditorChangeNotifications.h"
#include "UndoRedo/UndoRedoService.h"

#include "Components/Spline/SplineComponent.h"
#include "Spline/SplineData.h"
#include "SplineECS/SplineService.h"

#include "ECS/Entity.h"

#include <cstring>
#include <functional>
#include <string>

namespace GameEngine::Editor::SplineUndo
{

constexpr uint32_t kSplineSnapMagic = 0x53504C31u;

inline bool EncodeSplineConfig(const GameEngine::Spline::SplineData* src,
                               UndoRedoService::SnapshotTarget::Snapshot& out)
{
    if (!src)
        return false;
    const uint32_t count = static_cast<uint32_t>(src->Points.size());
    if (count > 500000u)
        return false;

    const size_t pointBytes =
        sizeof(GameEngine::Spline::SplineControlPoint) * static_cast<size_t>(count);
    out.resize(12u + pointBytes);

    uint8_t* p = out.data();
    std::memcpy(p, &kSplineSnapMagic, 4);
    p += 4;
    std::memcpy(p, &count, 4);
    p += 4;
    const uint8_t typeByte = static_cast<uint8_t>(src->Type);
    std::memcpy(p, &typeByte, 1);
    p += 1;
    const uint8_t closedByte = src->Closed ? uint8_t{1} : uint8_t{0};
    std::memcpy(p, &closedByte, 1);
    p += 1;

    uint16_t pad = 0;
    std::memcpy(p, &pad, 2);
    p += 2;

    if (count > 0u && !src->Points.empty())
        std::memcpy(p, src->Points.data(), pointBytes);
    return true;
}

// Gives `out` the type, the loop and the points of a snapshot. False when `in` is no snapshot of EncodeSplineConfig;
// `out` then stays as it is.
inline bool DecodeSplineConfig(const UndoRedoService::SnapshotTarget::Snapshot& in, GameEngine::Spline::SplineData& out)
{
    if (in.size() < 12u)
        return false;
    uint32_t magic = 0;
    std::memcpy(&magic, in.data(), 4);
    if (magic != kSplineSnapMagic)
        return false;
    uint32_t count = 0;
    std::memcpy(&count, in.data() + 4, 4);
    if (count > 500000u)
        return false;

    const size_t expected =
        12u + sizeof(GameEngine::Spline::SplineControlPoint) * static_cast<size_t>(count);
    if (in.size() != expected)
        return false;

    uint8_t typeByte = 0;
    std::memcpy(&typeByte, in.data() + 8, 1);
    if (typeByte > static_cast<uint8_t>(GameEngine::Spline::SplineType::Linear))
        return false;
    uint8_t closedByte = 0;
    std::memcpy(&closedByte, in.data() + 9, 1);

    out.Type = static_cast<GameEngine::Spline::SplineType>(typeByte);
    out.Closed = closedByte != 0;
    out.Points.resize(count);
    if (count > 0u)
    {
        std::memcpy(out.Points.data(), in.data() + 12,
                    sizeof(GameEngine::Spline::SplineControlPoint) * static_cast<size_t>(count));
    }
    return true;
}

// Puts the points of a snapshot back in the live spline. Its version goes on and never starts
// again: every reader compares it with the last version that it read.
inline bool RestoreSplineConfig(SplineECS::SplineService* service, SplineECS::SplineHandle handle,
                                const UndoRedoService::SnapshotTarget::Snapshot& in)
{
    GameEngine::Spline::SplineData* data = service ? service->GetSplineData(handle) : nullptr;
    if (!data || !DecodeSplineConfig(in, *data))
        return false;
    data->MarkDirty();
    service->RebuildCache(handle);
    return true;
}

// Entity identity survives creation redo and scene snapshots; spline pool handles do not.
inline SplineECS::SplineHandle ResolveSplineUndoHandle(ECS::World* world, ECS::EntityHandle entity,
                                                      SplineECS::SplineHandle fallback)
{
    if (!world)
        return fallback;
    const auto* component = world->GetComponent<Components::SplineComponent>(entity);
    return component ? SplineECS::SplineHandle{component->SplineDataIndex, component->SplineDataGeneration}
                     : SplineECS::SplineHandle{};
}

// What a spline undo step keeps: the spline service, the spline and its entity.
struct SplineEditTarget
{
    SplineECS::SplineService* Service = nullptr;
    SplineECS::SplineHandle Handle;
    ECS::World* World = nullptr;
    ECS::EntityHandle Entity;
    EditorChangeNotifications* Notifications = nullptr;
};

inline bool CaptureSplineEdit(const SplineEditTarget& target, UndoRedoService::SnapshotTarget::Snapshot& out)
{
    const auto currentHandle = ResolveSplineUndoHandle(target.World, target.Entity, target.Handle);
    auto* data = target.Service ? target.Service->GetSplineData(currentHandle) : nullptr;
    if (!data)
        return false;
    return EncodeSplineConfig(data, out);
}

inline bool ApplySplineEdit(const SplineEditTarget& target, const UndoRedoService::SnapshotTarget::Snapshot& snap)
{
    return RestoreSplineConfig(target.Service, ResolveSplineUndoHandle(target.World, target.Entity, target.Handle), snap);
}

inline void NotifySplineEdit(const SplineEditTarget& target, EditorChangeNotifications::ChangeKind kind)
{
    if (target.Notifications)
        target.Notifications->NotifyComponentChange<Components::SplineComponent>(target.World, target.Entity, kind);
}

inline UndoRedoService::SnapshotTarget MakeSplineEditableSnapshotTarget(
    SplineECS::SplineService* splineService,
    SplineECS::SplineHandle splineHandle,
    ECS::World* world,
    ECS::EntityHandle entity,
    EditorChangeNotifications* notifications)
{
    return UndoRedoService::SnapshotTarget(SplineEditTarget{splineService, splineHandle, world, entity, notifications},
                                           &CaptureSplineEdit, &ApplySplineEdit, &NotifySplineEdit);
}

/// One spline-data edit pushed as a single undo entry (inspector fields, spline tool taps, etc.).
inline void CommitSplineDataOneShot(
    SplineECS::SplineService* splineService,
    SplineECS::SplineHandle splineHandle,
    ECS::World* world,
    ECS::EntityHandle entity,
    EditorChangeNotifications* notifications,
    UndoRedoService* undo,
    const std::string& editName,
    const std::function<void(GameEngine::Spline::SplineData*)>& mutate)
{
    if (!splineService || !mutate)
        return;

    auto* data = splineService->GetSplineData(splineHandle);
    if (!data)
        return;

    if (!undo)
    {
        mutate(data);
        data->MarkDirty();
        splineService->RebuildCache(splineHandle);
        if (notifications)
        {
            notifications->NotifyComponentChange<Components::SplineComponent>(
                world, entity, EditorChangeNotifications::ChangeKind::Commit);
        }
        return;
    }

    UndoRedoService::InteractiveEdit edit = undo->BeginInteractiveEdit(
        editName,
        MakeSplineEditableSnapshotTarget(splineService, splineHandle, world, entity, notifications));

    data = splineService->GetSplineData(splineHandle);
    if (!data)
        return;

    if (!edit)
    {
        mutate(data);
        data->MarkDirty();
        splineService->RebuildCache(splineHandle);
        if (notifications)
        {
            notifications->NotifyComponentChange<Components::SplineComponent>(
                world, entity, EditorChangeNotifications::ChangeKind::Commit);
        }
        return;
    }

    mutate(data);
    data->MarkDirty();
    splineService->RebuildCache(splineHandle);
    edit.Commit();
}

} // namespace GameEngine::Editor::SplineUndo

#pragma once

#include <cstdint>
#include <cstring>
#include <utility>
#include <vector>

#include "InspectorRegistry.h"
#include "UndoRedo/UndoRedoService.h"

namespace GameEngine
{
namespace InspectorPhysicsUI
{
// The play-mode refresh sets a float field only when the live value and the shown value differ by more than this,
// in the field's own unit.
inline constexpr float kFloatRefreshTolerance = 1.0e-4f;

// Escape after typing in `field` cancels `edit`: each selected entity gets back its value from before the first
// preview, and the history records no step. Without an undo service the field announces its start value.
template <typename NumberField>
inline void CancelEditOnEscape(NumberField& field, const Editor::UndoRedoService* undo,
                               Editor::UndoRedoService::InteractiveEdit& edit)
{
    if (undo)
        field.SetOnCancel([&edit]() {
            // Cancel notifies, which can rebuild the inspector: cancel a local, not the section's member.
            auto open = std::move(edit);
            open.Cancel();
        });
}

template <typename T>
inline void WriteBytes(std::vector<std::uint8_t>& out, const T& v)
{
    out.resize(sizeof(T));
    std::memcpy(out.data(), &v, sizeof(T));
}

template <typename T>
inline bool ReadBytes(const std::vector<std::uint8_t>& in, T& out)
{
    if (in.size() != sizeof(T))
        return false;
    std::memcpy(&out, in.data(), sizeof(T));
    return true;
}

} // namespace InspectorPhysicsUI
} // namespace GameEngine

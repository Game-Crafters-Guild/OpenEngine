#pragma once

#include "Components/Rendering/SkyEnvironment.h"
#include "ECS/ECS.h"

#include <span>

namespace GameEngine
{
namespace Editor
{
class EditorChangeNotifications;
class UndoRedoService;
} // namespace Editor

/// One of the night stars' looks: values for the star dials on the Sky Environment. A look never
/// touches who sees the stars (the observer), the sky's exposure trim or any other sky setting.
struct StarLookPreset
{
    const char* Name;
    /// One line under the name in the Preset list: what the look does.
    const char* Description;
    /// The CSS class of the look's picture in the Preset list (theme/option-pictures.css).
    const char* PictureClass;
    float LimitingMagnitude;
    float TwinkleAmount;
    float Compression;
    float Glow;
    float TwinkleRate;
    float CoreScale;
    float Spikes;
    float SpikeLength;
    Components::StarShapeKind Shape;
};

/// The looks in the order the Preset list shows them: Vivid (the component's defaults), Restrained,
/// Classic (the sparkle) and Physical (every artistic dial at its neutral value).
std::span<const StarLookPreset> StarLookPresets();

/// Sets the look's star dials on the sky as one undo step named after the look.
void ApplyStarLookPreset(const StarLookPreset& preset, ECS::World& world, ECS::EntityHandle sky,
                        Editor::EditorChangeNotifications* notifications, Editor::UndoRedoService* undo);

/// The look the sky's star dials match, or null when they match none (the Preset row reads Custom). The
/// observer is not part of a look, so it is not compared.
const StarLookPreset* FindStarLook(const Components::SkyEnvironment& sky);

/// Sets who sees the stars (Seen by: the eye or a camera) as one undo step, and nothing else.
void ApplyStarObserver(Components::StarObserverKind observer, ECS::World& world, ECS::EntityHandle sky,
                       Editor::EditorChangeNotifications* notifications, Editor::UndoRedoService* undo);

} // namespace GameEngine

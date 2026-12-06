#include "Sky/StarLookPresets.h"

#include "ECS/ECSTemplates.h"
#include "ECS/World.h"
#include "EditorChangeNotifications.h"
#include "Inspectors/InspectorComponent/InspectorComponentRowHelpers.h"
#include "UndoRedo/UndoRedoService.h"

#include <array>
#include <cmath>
#include <string>

namespace GameEngine
{
namespace
{

using Components::StarShapeKind;

// How far a value may sit from a look's and still read as the look: a value typed or dragged to the
// look's number is the look.
constexpr float kMatchTolerance = 1e-3f;

// Vivid is the component's defaults: SkyEnvironment keeps the same values (StarLookPresetTests pins them).
const std::array<StarLookPreset, 4> kPresets = {{
    {"Vivid", "The default. Bright stars glow, with four thin spikes.", "option-picture--star-look-vivid", 7.25f,
     0.3f, 0.775f, 0.9f, 1.0f, 0.75f, 0.2f, 0.6f, StarShapeKind::Point},
    {"Restrained", "A soft round glow around the bright stars, no spikes.", "option-picture--star-look-restrained", 7.25f,
     0.3f, 0.775f, 0.8f, 1.0f, 1.0f, 0.0f, 2.0f, StarShapeKind::Point},
    {"Classic", "Every star a four-pointed sparkle, a soft glow.", "option-picture--star-look-classic", 7.25f,
     0.3f, 0.775f, 0.8f, 1.0f, 1.0f, 0.0f, 2.0f, StarShapeKind::Sparkle},
    {"Physical", "No glow, no spikes, fewer faint stars: real star brightness.", "option-picture--star-look-physical", 6.5f,
     0.3f, 1.0f, 0.0f, Components::kStarTwinkleRateMax, 1.0f, 0.0f, 2.0f, StarShapeKind::Point},
}};

void ApplyStarDials(Components::SkyEnvironment& sky, const StarLookPreset& preset)
{
    sky.StarLimitingMagnitude = preset.LimitingMagnitude;
    sky.StarTwinkleAmount = preset.TwinkleAmount;
    sky.StarHighlightCompression = preset.Compression;
    sky.StarGlow = preset.Glow;
    sky.StarTwinkleRate = preset.TwinkleRate;
    sky.StarCoreScale = preset.CoreScale;
    sky.StarSpikes = preset.Spikes;
    sky.StarSpikeLength = preset.SpikeLength;
    sky.StarShape = preset.Shape;
}

bool Near(float a, float b)
{
    return std::abs(a - b) < kMatchTolerance;
}

bool MatchesStarLook(const Components::SkyEnvironment& sky, const StarLookPreset& preset)
{
    return Near(sky.StarLimitingMagnitude, preset.LimitingMagnitude) && Near(sky.StarTwinkleAmount, preset.TwinkleAmount) &&
           Near(sky.StarHighlightCompression, preset.Compression) && Near(sky.StarGlow, preset.Glow) &&
           Near(sky.StarTwinkleRate, preset.TwinkleRate) && Near(sky.StarCoreScale, preset.CoreScale) &&
           Near(sky.StarSpikes, preset.Spikes) && Near(sky.StarSpikeLength, preset.SpikeLength) &&
           sky.StarShape == preset.Shape;
}

} // namespace

std::span<const StarLookPreset> StarLookPresets()
{
    return kPresets;
}

void ApplyStarLookPreset(const StarLookPreset& preset, ECS::World& world, ECS::EntityHandle sky,
                        Editor::EditorChangeNotifications* notifications, Editor::UndoRedoService* undo)
{
    const std::string label = std::string("Star look: ") + preset.Name;
    InspectorDrag::CommitComponentWithUndo<Components::SkyEnvironment>(
        &world, sky, notifications, undo, label, [&preset](Components::SkyEnvironment& u) { ApplyStarDials(u, preset); });
}

const StarLookPreset* FindStarLook(const Components::SkyEnvironment& sky)
{
    for (const StarLookPreset& preset : kPresets)
    {
        if (MatchesStarLook(sky, preset))
            return &preset;
    }
    return nullptr;
}

void ApplyStarObserver(Components::StarObserverKind observer, ECS::World& world, ECS::EntityHandle sky,
                       Editor::EditorChangeNotifications* notifications, Editor::UndoRedoService* undo)
{
    const char* label = observer == Components::StarObserverKind::Camera ? "Stars seen by: Camera" : "Stars seen by: Eye";
    InspectorDrag::CommitComponentWithUndo<Components::SkyEnvironment>(
        &world, sky, notifications, undo, label, [observer](Components::SkyEnvironment& u) { u.StarObserver = observer; });
}

} // namespace GameEngine

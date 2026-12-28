#include "Inspectors/WindVolumeInspector.h"

#include "Components/Rendering/WindVolume.h"
#include "Editor/Entities/EditorECSHelpers.h"
#include "Engine/Rendering/WindFieldPublisher.h"
#include "InspectorRegistry.h"
#include "Inspectors/InspectorComponent/InspectorComponentRowHelpers.h"
#include "Inspectors/InspectorDragHelpers.h"
#include "Inspectors/InspectorUIHelpers.h"
#include "Mathematics/Interpolation.h"
#include "SceneView/WindVolumeGizmo.h"

#include <algorithm>
#include <format>

namespace GameEngine
{
namespace
{

using Components::WindVolumeBlendMode;
using Components::WindVolumeShape;

static constexpr EnumEntry<WindVolumeShape> kWindVolumeShapes[] = {
    {WindVolumeShape::Box, "Box"},
    {WindVolumeShape::Sphere, "Sphere"},
    {WindVolumeShape::Capsule, "Capsule"},
    {WindVolumeShape::Cylinder, "Cylinder"},
};

static constexpr EnumEntry<uint32> kLayerCounts[] = {
    {0, "0"}, {1, "1"}, {2, "2"}, {3, "3"}, {4, "4"},
};
static_assert(std::size(kLayerCounts) == Components::kMaxWindVolumeLayers + 1);

static constexpr EnumEntry<WindVolumeBlendMode> kWindVolumeBlendModes[] = {
    {WindVolumeBlendMode::Additive, "Additive"},
    {WindVolumeBlendMode::Override, "Override"},
};

} // namespace

void RegisterWindVolumeInspector()
{
    using namespace InspectorDrag;
    using Wind = Components::WindVolume;

    Editor::SceneTools::RegisterWindVolumeGizmo();

    InspectorRegistry::Get().RegisterComponentInspector<Wind>(
        [](const InspectorContext& ctx)
        {
            if (!ctx.Parent || !ctx.World || !ctx.Entity.IsValid())
                return;

            auto* wind = ctx.World->GetComponent<Wind>(ctx.Entity);
            if (!wind)
            {
                InspectorUI::AddLine(ctx.Parent, "(WindVolume missing)");
                return;
            }

            ECS::World* w = ctx.World;
            ECS::EntityHandle e = ctx.Entity;
            Editor::EditorChangeNotifications* n = ctx.ChangeNotifications;
            Editor::UndoRedoService* undo = ctx.Undo;

            using Engine::Renderer::WindFieldPublisher;
            const auto warning = wind->IsGlobal ? WindFieldPublisher::GetOverrideWarning(*w, e) : nullptr;

            // A property edit, undo or script can change which rows belong in this section.
            if (ctx.FrameRefreshCallbacks && ctx.RequestInspectorRefresh)
            {
                ctx.FrameRefreshCallbacks->push_back(
                    [w, e, warning, global = wind->IsGlobal, count = wind->LayerCount,
                     refresh = ctx.RequestInspectorRefresh]()
                    {
                        const auto* current = w->GetComponent<Wind>(e);
                        if (current && (current->IsGlobal != global || (global && current->LayerCount != count) ||
                                        (global && warning != WindFieldPublisher::GetOverrideWarning(*w, e))))
                            refresh();
                    });
            }

            AddToggleRow(ctx.Parent, "Global", wind->IsGlobal,
                [w, e, n, undo](bool v)
                {
                    CommitComponentWithUndo<Wind>(w, e, n, undo, "Change Wind Volume Global",
                        [v](Wind& u) { u.IsGlobal = v; });
                },
                "When enabled, this wind affects the whole world. When disabled, Transform controls the volume bounds.");

            auto* blendMode = InspectorUI::AddEnumRow(ctx.Parent, "Blend Mode", kWindVolumeBlendModes, wind->BlendMode,
                "Additive adds this wind to lower-priority wind. Override blends toward this wind.");
            blendMode->SetOnValueChanged([w, e, n, undo](WindVolumeBlendMode v)
            {
                CommitComponentWithUndo<Wind>(w, e, n, undo, "Change Wind Volume Blend Mode",
                    [v](Wind& u) { u.BlendMode = v; });
            });

            AddComponentIntRowWithDrag<Wind>(ctx.Parent, "Priority", wind->Priority, w, e, n, undo,
                "Change Wind Volume Priority",
                [](Wind& u, int32_t v) { u.Priority = v; },
                0, "Higher priorities apply later. At the same priority, local wind follows global wind.");

            AddComponentFloatRowWithDrag<Wind>(ctx.Parent, "Weight", wind->Weight, w, e, n, undo,
                "Change Wind Volume Weight",
                [](Wind& u, float v) { u.Weight = Math::Clamp01(v); },
                1.0f, "Volume influence [0..1].");

            if (warning)
                InspectorUI::AddNotice(ctx.Parent, *warning, EditorUI::InspectorNotice::Kind::Warning);

            if (!wind->IsGlobal)
            {
                InspectorUI::AddTextBlock(ctx.Parent, "Bounds", "inspector-section-subheader");
                auto* shape = InspectorUI::AddEnumRow(ctx.Parent, "Shape", kWindVolumeShapes, wind->Shape,
                    "Bounding shape for local wind volumes. Transform controls orientation and scale.");
                shape->SetOnValueChanged([w, e, n, undo](WindVolumeShape v)
                {
                    CommitComponentWithUndo<Wind>(w, e, n, undo, "Change Wind Volume Shape",
                        [v](Wind& u) { u.Shape = v; });
                });

                AddComponentFloatRowWithDrag<Wind>(ctx.Parent, "Blend Distance", wind->BlendDistance, w, e, n, undo,
                    "Change Wind Volume Blend Distance",
                    [](Wind& u, float v) { u.BlendDistance = std::max(0.0f, v); },
                    2.0f, "Distance in meters over which the wind fades outside the volume.");
            }

            InspectorUI::AddTextBlock(ctx.Parent, "Wind", "inspector-section-subheader");
            AddComponentFloatRowWithDrag<Wind>(ctx.Parent, "Direction X", wind->DirectionX, w, e, n, undo,
                "Change Wind Volume Direction X",
                [](Wind& u, float v) { u.DirectionX = v; });
            AddComponentFloatRowWithDrag<Wind>(ctx.Parent, "Direction Y", wind->DirectionY, w, e, n, undo,
                "Change Wind Volume Direction Y",
                [](Wind& u, float v) { u.DirectionY = v; });
            AddComponentFloatRowWithDrag<Wind>(ctx.Parent, "Direction Z", wind->DirectionZ, w, e, n, undo,
                "Change Wind Volume Direction Z",
                [](Wind& u, float v) { u.DirectionZ = v; });
            AddComponentFloatRowWithDrag<Wind>(ctx.Parent, "Speed (m/s)", wind->Speed, w, e, n, undo,
                "Change Wind Volume Speed",
                [](Wind& u, float v) { u.Speed = std::clamp(v, 0.0f, Components::kWindVolumeMaxSpeed); },
                1.0f, "Speed at ground level in meters per second.", {}, 0.0f, Components::kWindVolumeMaxSpeed);
            AddComponentFloatRowWithDrag<Wind>(ctx.Parent, "Gustiness", wind->Turbulence, w, e, n, undo,
                "Change Wind Volume Gustiness",
                [](Wind& u, float v) { u.Turbulence = Math::Clamp01(v); },
                0.35f, "Fraction of the steady speed that varies with gusts.", {}, 0.0f, 1.0f);
            AddComponentFloatRowWithDrag<Wind>(ctx.Parent, "Gust Frequency", wind->GustFrequency, w, e, n, undo,
                "Change Wind Volume Gust Frequency",
                [](Wind& u, float v) { u.GustFrequency = std::max(0.0f, v); },
                0.5f, "At 0.5 gusts travel with the wind. At zero the pattern stands still.");
            AddComponentFloatRowWithDrag<Wind>(ctx.Parent, "Gust Size (m)", wind->GustScale, w, e, n, undo,
                "Change Wind Volume Gust Size",
                [](Wind& u, float v)
                {
                    u.GustScale = std::clamp(v, Components::kWindVolumeMinGustSize, Components::kWindVolumeMaxGustSize);
                },
                70.0f, "Width of the largest gust in meters.", {},
                Components::kWindVolumeMinGustSize, Components::kWindVolumeMaxGustSize);
            AddComponentFloatRowWithDrag<Wind>(ctx.Parent, "Gust Seed", wind->GustSeed, w, e, n, undo,
                "Change Wind Volume Gust Seed",
                [](Wind& u, float v) { u.GustSeed = v; }, 3.0f, "Selects the gust pattern.");

            if (!wind->IsGlobal)
                return;
            InspectorUI::AddTextBlock(ctx.Parent, "Wind by Height", "inspector-section-subheader");
            const auto layers = std::min(wind->LayerCount, Components::kMaxWindVolumeLayers);
            // Commit a discrete selection before rebuilding the layer rows.
            auto* layerCount = InspectorUI::AddEnumRow(ctx.Parent, "Height Layers", kLayerCounts, layers,
                "Use up to four layers. Wind changes gradually between their heights.");
            layerCount->SetOnValueChanged([w, e, n, undo](uint32 count)
            {
                CommitComponentWithUndo<Wind>(w, e, n, undo, "Change Wind Layer Count",
                    [count](Wind& u) { u.LayerCount = count; });
            });
            for (uint32 i = 0; i < layers; ++i)
            {
                InspectorUI::AddTextBlock(ctx.Parent, std::format("Layer {}", i + 1), "inspector-section-subheader");
                const auto& layer = wind->Layers[i];
                AddComponentFloatRowWithDrag<Wind>(ctx.Parent, "Height (m)", layer.Height, w, e, n, undo,
                    "Change Wind Layer Height", [i](Wind& u, float v) { u.Layers[i].Height = v; },
                    500.0f, "World Y on a flat terrain or altitude above the planet radius.");
                AddComponentFloatRowWithDrag<Wind>(ctx.Parent, "Blows Toward (°)", layer.BlowsToward, w, e, n, undo,
                    "Change Wind Layer Direction", [i](Wind& u, float v) { u.Layers[i].BlowsToward = v; },
                    30.0f, "0° points east and 90° points north.");
                AddComponentFloatRowWithDrag<Wind>(ctx.Parent, "Speed (m/s)", layer.Speed, w, e, n, undo,
                    "Change Wind Layer Speed", [i](Wind& u, float v)
                    {
                        u.Layers[i].Speed = std::clamp(v, 0.0f, Components::kWindVolumeMaxSpeed);
                    },
                    8.0f, "Speed at this height in meters per second.", {}, 0.0f, Components::kWindVolumeMaxSpeed);
            }
        });
}

} // namespace GameEngine

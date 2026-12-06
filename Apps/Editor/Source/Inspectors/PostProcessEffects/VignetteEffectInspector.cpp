#include "Inspectors/PostProcessEffects/VignetteEffectInspector.h"

#include "InspectorRegistry.h"

#include "Components/Rendering/PostProcessEffects/VignetteEffect.h"
#include "Editor/Entities/EditorECSHelpers.h"

#include "Inspectors/InspectorComponent/InspectorComponentColorRow.h"
#include "Inspectors/InspectorComponent/InspectorComponentRowHelpers.h"
#include "Inspectors/InspectorDragHelpers.h"
#include "Inspectors/InspectorUIHelpers.h"
#include "Mathematics/Interpolation.h"
#include "UndoRedo/UndoRedoService.h"

#include <utility>

namespace GameEngine
{

namespace
{
constexpr Components::VignetteEffect kDefaults{};
} // namespace

void RegisterVignetteEffectInspector()
{
    using namespace InspectorDrag;
    using V = Components::VignetteEffect;

    InspectorFn fn = [](const InspectorContext& ctx)
    {
        if (!ctx.Parent || !ctx.World || !ctx.Entity.IsValid())
            return;

        auto* effect = ctx.World->GetComponent<V>(ctx.Entity);
        if (!effect)
            return;

        ECS::World* w = ctx.World;
        ECS::EntityHandle e = ctx.Entity;
        Editor::EditorChangeNotifications* n = ctx.ChangeNotifications;
        Editor::UndoRedoService* undo = ctx.Undo;

        AddComponentFloatRowWithDrag<V>(ctx.Parent, "Intensity",
            Math::Clamp01(effect->Intensity), w, e, n, undo,
            "Change Vignette Intensity",
            [](V& u, float v) { u.Intensity = Math::Clamp01(v); },
            kDefaults.Intensity,
            "Corner darkening amount (0 = off).",
            {}, 0.0f, 1.0f);

        AddComponentFloatRowWithDrag<V>(ctx.Parent, "Smoothness",
            Math::Clamp01(effect->Smoothness), w, e, n, undo,
            "Change Vignette Smoothness",
            [](V& u, float v) { u.Smoothness = Math::Clamp01(v); },
            kDefaults.Smoothness,
            "How fast the light falls toward the edge. Higher darkens more of the frame; 0 turns the vignette off.",
            {}, 0.0f, 1.0f);

        AddToggleRow(ctx.Parent, "Rounded", effect->Rounded,
            [w, e, n, undo](bool v) {
                CommitComponentWithUndo<V>(w, e, n, undo, "Change Vignette Rounded",
                    [v](V& u) { u.Rounded = v; });
            },
            "Aspect-correct the falloff to a circle (off = follows screen aspect).");

        InspectorUI::ComponentColorBinding<V> color;
        color.World = w;
        color.Entity = e;
        color.Notifications = n;
        color.Undo = undo;
        color.OpenPicker = ctx.OpenColorPickerWindow;
        color.Color = &V::Color;
        color.ChangeLabel = "Change Vignette Color";
        InspectorUI::AddComponentColorRow<V>(ctx.Parent, "Color",
            "Tints the darkened edge. Black darkens every color; white leaves the edge unchanged. "
            "Double-click the label to reset to black.", std::move(color));
    };

    InspectorRegistry::Get().RegisterComponentInspector<V>(std::move(fn));
}

} // namespace GameEngine

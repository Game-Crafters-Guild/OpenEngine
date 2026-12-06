#pragma once

#include "MarkupECS/MarkupRegionDisplayCache.h"
#include "Markups/MarkupHighlightState.h"
#include "Markups/MarkupPresentation.h"

#include "ECS/Entity.h"
#include "Mathematics/Interpolation.h"
#include "Mathematics/Vector4.h"
#include "Mathematics/WorldPosition.h"
#include "Types/Color.h"

#include <array>
#include <cstddef>
#include <vector>

namespace GameEngine::ECS
{
class World;
}

namespace GameEngine::Rendering
{
struct CameraData;
}

namespace GameEngine::Editor
{
class MarkupEditorBridge;

// How many mark-ups get a body (the gizmo's fill or the glow): the highlighted ones, then the
// nearest to the camera. The rest draw their outline only.
inline constexpr std::size_t kMarkupBodyCap = 64;

// One mark-up as a frame of the Scene View draws it: a volume, or a region (Region set), whose
// Volume holds only the bounding sphere of its display (Anchor, FrameCenter, BoundingRadius,
// FrameTopY), in its display's frame.
struct MarkupDrawItem
{
    MarkupWorldVolume Volume;
    // A region's or a path's display, valid for this frame; null for a volume.
    const MarkupECS::MarkupRegionDisplayCache::Entry* Region = nullptr;
    // The display is a path's: its draped line, drawn by the gizmo only (it has no glow body).
    bool Path = false;
    ECS::EntityHandle Entity{};
    ColorSRGB DisplayColor{}; // MarkupDisplayRgb
    float DistanceSq = 0.0f;
    bool Selected = false;
    bool Hovered = false;      // its Mark-ups panel row or Hierarchy row is under the pointer
    bool CameraInside = false; // draws no body
    bool OutOfView = false;    // its bounding sphere is outside the view's frustum: draws no body
    // An Exclude member of a region the viewer has not hidden: at rest (neither selected nor
    // hovered) it draws no body, only its outline, so the hole it cuts reads as a hole and the
    // ground shows through it; selected or hovered it draws as any mark-up.
    bool ExcludeMember = false;

    bool DrawsBody() const { return !CameraInside && !OutOfView && !(ExcludeMember && !Selected && !Hovered); }
};

// The hover highlight, one drawing for a box and a sphere alike: the hovered mark-up's body (the
// glow's or the gizmo's fill) takes its color lifted kMarkupHoverLift of the way to white at a
// denser alpha, and the gizmo outlines it once in the editor's light accent (kMarkupAccentColor).
// The strength comes from the fill: a second or third outline reads as another wireframe.
inline constexpr float32 kMarkupHoverLift = 0.7f;
// The editor's light accent, which reads on any ground: the hovered mark-up's outline and the
// Mark-up tool's outline preview. The value of the theme's --ui_color_accent_blue_hover
// (tokens.css, #4C9AFF), copied: the gizmo pass reads no stylesheet, so a change to the token is
// made here too.
inline constexpr ColorSRGB kMarkupAccentColor{76.0f / 255.0f, 154.0f / 255.0f, 1.0f};

// `color` lifted kMarkupHoverLift of the way to white; alpha kept.
inline ColorSRGB MarkupHoverColor(const ColorSRGB& color)
{
    return ColorSRGB(Math::Lerp(color.r, 1.0f, kMarkupHoverLift), Math::Lerp(color.g, 1.0f, kMarkupHoverLift),
                     Math::Lerp(color.b, 1.0f, kMarkupHoverLift), color.a);
}

// The frustum a collection culls with: a view's six planes (Rendering::ExtractFrustumPlanes), in
// the frame of Origin, the view's render origin.
struct MarkupViewFrustum
{
    Mathematics::WorldPosition Origin{};
    std::array<Mathematics::Vector4, 6> Planes{};
};
// The frustum of `camera`'s view: the planes of its viewProjRel and its render origin.
MarkupViewFrustum MarkupViewFrustumOf(const Rendering::CameraData& camera);

// The mark-ups of `world` the Scene View draws from the world point `eye` into `items`, and how many
// lead them as bodies: at most kMarkupBodyCap, highlighted first, then the nearest. A null
// `frustum` counts every mark-up in view. Main thread only.
std::size_t CollectMarkupDrawItems(ECS::World& world, const MarkupEditorBridge& bridge,
                                   const MarkupHighlightState& highlight, const Mathematics::WorldPosition& eye,
                                   const MarkupViewFrustum* frustum, uint64 frame,
                                   std::vector<MarkupDrawItem>& items, std::vector<ECS::EntityHandle>& excludedScratch);

} // namespace GameEngine::Editor

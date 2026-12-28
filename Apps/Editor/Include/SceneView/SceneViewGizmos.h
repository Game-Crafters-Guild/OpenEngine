#pragma once

#include <array>
#include <cstdint>
#include <cstddef>
#include <functional>
#include <optional>
#include <span>
#include <vector>

#include "Mathematics/Matrix4x4.h"
#include "Mathematics/Vector3.h"
#include "Mathematics/Vector4.h"
#include "Mathematics/WorldPosition.h"
#include "Rendering/Camera/CameraTypes.h"
#include "SceneView/GizmoFrame.h"
#include "SceneView/GizmoPoint.h"
#include "SceneView/Gizmos/GizmoInstances.h"
#include "SceneView/Gizmos/GizmoLineShape.h"
#include "SceneViewEvents.h"
#include "Types/Color.h"

namespace GameEngine::ECS { class World; struct EntityHandle; }

namespace GameEngine {
namespace Editor {
namespace SceneTools {

struct GizmoShapeGroup;

enum class GizmoHitKind : std::uint8_t
{
    None,
    Axis,
    Plane,
    Volume,
    Custom
};

struct GizmoHit
{
    float        distance = 0.0f;
    GizmoHitKind kind     = GizmoHitKind::None;
    std::uint32_t handleId = 0;
};

struct GizmoHitResult
{
    bool     hit  = false;
    GizmoHit info = {};
};

// Where a gizmo's geometry sits relative to the scene depth buffer.
//
// The dividing line: occlusion is information for a gizmo that DESCRIBES the
// scene, and interference for one that ACTS on it. A spline curve, a knot
// marker or a bounds box reads as a place in the world, so dimming it behind a
// ridge tells the user where that place is. A translate handle is a control
// surface — it says "grab here", and geometry between it and the camera only
// makes it harder to grab. Unity, UE and Godot all draw manipulation handles
// unoccluded for this reason.
//
// SceneDepth is the default, and the right answer for anything anchored to
// world geometry: the overlay pass draws it twice against scene depth, dimmed
// where occluded and at full strength where visible.
//
// AlwaysOnTop is the opt-in — drawn once, full strength, no depth test, before
// the depth-tested draws. It covers the marquee that acts on the selection,
// plus geometry whose world position is an artefact of how it is constructed
// rather than a place it means to be: a marquee rectangle parked on a plane in
// front of the camera, or a fill that hugs the very surface it describes.
//
// Handle is AlwaysOnTop drawn after every other gizmo: the translate / rotate /
// scale handles the user grabs sit on top of every overlay, a transparent
// world overlay (a navigation surface, a spline band) included.
enum class GizmoDepthMode : std::uint8_t
{
    SceneDepth,
    AlwaysOnTop,
    Handle
};

// The order the Scene View overlay pass draws the depth modes in; it blends in submission order.
// AlwaysOnTop backdrops first, SceneDepth (occluded, then visible) over them, the handles last.
inline constexpr std::array<GizmoDepthMode, 3> kGizmoDepthModeDrawOrder = {
    GizmoDepthMode::AlwaysOnTop, GizmoDepthMode::SceneDepth, GizmoDepthMode::Handle};

// A SceneDepth draw's strength where scene geometry occludes it: the fraction of its alpha the
// overlay pass's occluded draw keeps. World overlays that draw themselves against scene depth
// (the mark-up glow) dim their occluded part by the same fraction.
inline constexpr float kGizmoOccludedAlphaScale = 0.5f;

/// The drawing interface of the Scene View gizmo pass for one view and frame. Every point it draws is an exact
/// world position narrowed once into the view's render-origin frame (`ToDrawFrame`); the pass projects the
/// vertices through the relative view-projection. Directions, sizes and radii stay `Vector3` and `float`.
class GizmoRenderContext
{
public:
    /// @param camera The view's camera block, filled by `SetCameraEye`. Its render-origin sector is the frame of
    ///        every drawn vertex.
    /// @param cameraWorldPos The exact eye, or null for a context that only draws geometry.
    /// @param cameraUp The view's up vector, or null.
    /// @param world The world the view shows, or null for a context that only draws geometry.
    GizmoRenderContext(Rendering::ViewId viewId,
                       Rendering::CameraId cameraId,
                       const Rendering::CameraData& camera,
                       const Mathematics::WorldPosition* cameraWorldPos = nullptr,
                       const Mathematics::Vector3* cameraUp = nullptr,
                       ECS::World* world = nullptr);

    // Geometry-only drawing contexts have no world; Scene View supplies its bound world.
    ECS::World* GetWorld() const { return m_World; }

    Rendering::ViewId GetViewId() const { return m_ViewId; }
    Rendering::CameraId GetCameraId() const { return m_CameraId; }

    /// An exact world position in the drawn frame: narrowed once, through `ViewRelativePoint`, to the view's
    /// render origin. In sector (0,0,0) it is the position rounded to 32 bits, bit for bit.
    GizmoPoint ToDrawFrame(const Mathematics::WorldPosition& position) const;

    /// A model matrix into the drawn frame: `relativeToBase` with `base` narrowed and added to its translation.
    /// For the matrix of a transform, pass its position as `base` and `ToMatrix4x4(Vector3{})` as the matrix.
    GizmoFrame ToDrawFrame(const Mathematics::WorldPosition& base, const Mathematics::Matrix4x4& relativeToBase) const;

    /// The exact eye that the host supplied, or null. Narrow it with `ToDrawFrame` to draw from it.
    bool HasCameraWorldPosition() const { return m_HasCameraWorldPos; }
    const Mathematics::WorldPosition* GetCameraWorldPosition() const
    {
        return m_HasCameraWorldPos ? &m_CameraWorldPos : nullptr;
    }

    bool HasCameraUp() const { return m_HasCameraUp; }
    const Mathematics::Vector3* GetCameraUp() const { return m_HasCameraUp ? &m_CameraUp : nullptr; }

    // Orthographic vertical extent in world units (total height of the visible
    // frustum). Set by the host only when the camera is in orthographic mode.
    // Transform gizmos use this to stay at a constant pixel size in 2D/ortho
    // mode, where the literal camera-to-pivot distance no longer controls the
    // projection scale.
    void SetOrthoHeight(float heightWorld)
    {
        m_OrthoHeight    = heightWorld;
        m_HasOrthoHeight = true;
    }
    bool  HasOrthoHeight() const { return m_HasOrthoHeight; }
    float GetOrthoHeight() const { return m_OrthoHeight; }

    // Editor "2D view" (orthographic XY side view). Gizmos that draw flat discs
    // in XZ using world +Y should switch to camera-facing billboards in this mode.
    void SetEditor2DMode(bool is2D) { m_Editor2DMode = is2D; }
    bool IsEditor2DMode() const { return m_Editor2DMode; }

    /// The height of the view's render target in pixels. Without it `IsNarrowerThan` is false for every width.
    void SetViewportHeight(float pixels) { m_ViewportHeight = pixels; }

    /// False when no part of the sphere can be in the view. A context whose camera has no matrices sees everything.
    bool IsInView(const GizmoPoint& center, float radius) const;
    /// False when no part of `box`, in meters from `base`, can be in the view. An empty box is not in the view.
    bool IsInView(const GizmoPoint& base, const Mathematics::AABB& box) const;
    /// True when `width` meters at the distance of `center` cover fewer than `pixels` at the middle of the view. The
    /// answer does not change when the camera only turns. Toward the view's edge the same width covers more pixels.
    bool IsNarrowerThan(const GizmoPoint& center, float width, float pixels) const;

    // Configure which logical triangle layer subsequent DrawTriangles / solid
    // primitive calls should use. Layers are consumed by the Scene View
    // overlay pass to order opaque vs transparent gizmo meshes without
    // relying purely on submission order. Layer 0 is the default.
    void SetTriangleLayer(std::int32_t layer) { m_TriangleLayer = layer; }

    // Depth mode applied to subsequent line and triangle draws. Opt-in: a
    // gizmo that says nothing gets SceneDepth, so new gizmos depth-test like
    // the rest without having to know this exists. Prefer GizmoDepthModeScope
    // over calling this directly — the mode is sticky context state shared by
    // every gizmo in the frame.
    void SetDepthMode(GizmoDepthMode mode) { m_DepthMode = mode; }
    GizmoDepthMode GetDepthMode() const { return m_DepthMode; }

    /// Draw a line from `from` to `to`. `thickness` is the line group's width, which the overlay pass maps to
    /// pixels. The color's alpha is the line's blend weight.
    void DrawColoredLine(const GizmoPoint& from, const GizmoPoint& to, const Color& color, float thickness = 1.0f);

    /// Bulk line append: `vertices` holds `lineCount` endpoint pairs (from0, to0, from1, to1, ...).
    void DrawColoredLines(const GizmoPoint* vertices, std::size_t lineCount, const Color& color,
                          float thickness = 1.0f);

    /// Append a triangle list to the per-view gizmo mesh groups: `vertexCount` points, a multiple of 3.
    void DrawTriangles(const GizmoPoint* vertices, std::size_t vertexCount, const Color& color);

    /// Bulk line append from one base: endpoint i is `base + offsets[i]`, added in 32 bits. Data that holds
    /// 32-bit world points passes `ToDrawFrame(WorldPosition{})` as the base, which names the world origin.
    void DrawColoredLines(const GizmoPoint& base, const Mathematics::Vector3* offsets, std::size_t lineCount,
                          const Color& color, float thickness = 1.0f);

    /// Triangle list from one base: vertex i is `base + offsets[i]`, added in 32 bits.
    void DrawTriangles(const GizmoPoint& base, const Mathematics::Vector3* offsets, std::size_t vertexCount,
                       const Color& color);

    /// Draws each line of `lines` in `color` as a quad that faces the camera, with the triangles: in the triangle layer
    /// and in the order of the first draw of that color. The context must have a camera position.
    void DrawThickLines(std::span<const GizmoThickLine> lines, const Color& color);
    /// Draws a solid cube or sphere for each marker in `color`, with the triangles, as `DrawThickLines` does.
    void DrawMarkers(GizmoMarkerShape shape, std::span<const GizmoMarker> markers, const Color& color);
    /// Draws the lines of `shape` around `center`. `axisX`, `axisY` and `axisZ` are the shape's unit axes in meters. A
    /// shape outside the view draws nothing. `shape` must have static lifetime.
    void DrawLineShape(const GizmoLineShape& shape, const GizmoPoint& center, const Mathematics::Vector3& axisX,
                       const Mathematics::Vector3& axisY, const Mathematics::Vector3& axisZ, const Color& color);

    /// Solid oriented box: axes[i] is the box's local axis i in world space.
    void DrawSolidOrientedBox(const GizmoPoint& center,
                              const Mathematics::Vector3& halfExtents,
                              const std::array<Mathematics::Vector3, 3>& axes,
                              const Color& color);
    /// Solid sphere.
    void DrawSolidSphere(const GizmoPoint& center, float radius, const Color& color);
    /// Solid cylinder from `start` to `end`.
    void DrawSolidCylinder(const GizmoPoint& start, const GizmoPoint& end, float radius, const Color& color);
    /// Solid cone from `apex` to the base disc at `baseCenter`.
    void DrawSolidCone(const GizmoPoint& apex, const GizmoPoint& baseCenter, float baseRadius, const Color& color);
    /// Solid disc in the plane of `normal`.
    void DrawSolidDisc(const GizmoPoint& center, const Mathematics::Vector3& normal, float radius, const Color& color);

    /// Wire axis-aligned box, built on the line API.
    void DrawWireBox(const GizmoPoint& center,
                     const Mathematics::Vector3& halfExtents,
                     const Color& color,
                     float thickness = 1.0f);
    /// Wire sphere as three world-axis rings.
    void DrawWireSphere(const GizmoPoint& center, float radius, const Color& color, float thickness = 1.0f);
    /// Wire circle in the plane of `normal`.
    void DrawWireCircle(const GizmoPoint& center,
                        const Mathematics::Vector3& normal,
                        float radius,
                        const Color& color,
                        float thickness = 1.0f);

    /// Draw an ellipse from two world-space radius vectors, including skewed bases.
    void DrawWireEllipse(const GizmoPoint& center,
                         const Mathematics::Vector3& radiusA,
                         const Mathematics::Vector3& radiusB,
                         const Color& color,
                         float thickness = 1.0f);

    /// Solid torus (thick ring) for rotation handles: `majorRadius` is the ring's radius, `tubeRadius` the tube's.
    /// When `cullTowardCameraPos` is non-null, only the half of the ring that faces that point is emitted, so the
    /// near side reads clearly and the hidden back arc cannot be grabbed. Pass null to draw the full ring.
    void DrawSolidTorus(const GizmoPoint& center,
                        const Mathematics::Vector3& normal,
                        float majorRadius,
                        float tubeRadius,
                        const Color& color,
                        int ringSegments = 32,
                        int tubeSegments = 8,
                        const GizmoPoint* cullTowardCameraPos = nullptr);

    /// Wire box with the corners `localMin` and `localMax` in the local space of `frame`.
    void DrawTransformedWireBox(const GizmoFrame& frame,
                                const Mathematics::Vector3& localMin,
                                const Mathematics::Vector3& localMax,
                                const Color& color,
                                float thickness = 1.0f);

private:
    // The groups store offsets from the render origin; these append them.
    void AppendLineVertices(const Mathematics::Vector3* vertices, std::size_t lineCount, const Color& color,
                            float thickness);
    void AppendTriangleVertices(const Mathematics::Vector3* vertices, std::size_t vertexCount, const Color& color);

    Rendering::ViewId          m_ViewId{0};
    Rendering::CameraId        m_CameraId{0};
    ECS::World* const          m_World;
    Rendering::CameraData      m_Camera;
    Mathematics::WorldPosition m_CameraWorldPos{};
    bool                       m_HasCameraWorldPos{false};
    Mathematics::Vector3       m_CameraUp{0.0f, 1.0f, 0.0f};
    bool                       m_HasCameraUp{false};
    float                      m_OrthoHeight{0.0f};
    bool                       m_HasOrthoHeight{false};
    bool                       m_Editor2DMode{false};
    // The view's six planes in the drawn frame (Rendering::ExtractFrustumPlanes).
    std::array<Mathematics::Vector4, 6> m_ViewPlanes{};
    // The view's line shapes, looked up on the first drawn shape: a pass draws thousands.
    std::vector<GizmoShapeGroup>* m_ShapeGroups{nullptr};
    float                      m_ViewportHeight{0.0f};
    std::int32_t               m_TriangleLayer{0};
    GizmoDepthMode             m_DepthMode{GizmoDepthMode::SceneDepth};
};

// Scoped depth-mode override. The mode is sticky state on a context shared by
// every gizmo in the frame, so an opt-in that is not restored leaks
// always-on-top into whatever renders next; this makes forgetting impossible.
class GizmoDepthModeScope
{
public:
    GizmoDepthModeScope(GizmoRenderContext& ctx, GizmoDepthMode mode)
        : m_Ctx(ctx)
        , m_Previous(ctx.GetDepthMode())
    {
        ctx.SetDepthMode(mode);
    }

    ~GizmoDepthModeScope() { m_Ctx.SetDepthMode(m_Previous); }

    GizmoDepthModeScope(const GizmoDepthModeScope&) = delete;
    GizmoDepthModeScope& operator=(const GizmoDepthModeScope&) = delete;

private:
    GizmoRenderContext& m_Ctx;
    GizmoDepthMode      m_Previous;
};

// RAII accumulator that collects line vertices sharing a single color +
// thickness, then submits them via a single GizmoRenderContext::DrawColoredLines
// call on destruction.
//
// Use this when a gizmo emits multiple lines that share styling (e.g. an
// icon silhouette, a wire sphere, a direction arrow). Calling
// ctx.DrawColoredLine(...) N times performs N linear-scan group lookups
// into the per-view gizmo line groups; batching collapses that to one
// lookup + one bulk insert.
//
// Helpers such as DrawCircleInto take a GizmoLineBatch& so they don't need
// to know how submission works — they just call AddLine().
//
// The batch holds a fixed-size INLINE buffer (no heap allocation). When the
// buffer fills, AddLine() auto-flushes via DrawColoredLines and resets the
// count, so streaming any number of lines is safe — they merge into the same
// per-view (color, thickness) group on the rendering side regardless of how
// many flush boundaries we cross.
//
// Typical use:
//
//     {
//         GizmoLineBatch batch(ctx, color, thickness);
//         DrawCircleInto(batch, center, axisA, rA, axisB, rB, segments);
//         batch.AddLine(p0, p1); // two GizmoPoint ends
//         // ...
//     } // dtor flushes via DrawColoredLines.
//
// Non-copyable / non-movable: lifetime is intentionally scope-bound.
class GizmoLineBatch
{
public:
    // Inline-buffer size in lines. 128 lines = 256 endpoints = 3 KB stack per
    // batch — fits all current icon helpers (the largest, DrawAmbientIcon,
    // is ~108 lines). Helpers exceeding this stream-flush, no heap involved.
    static constexpr std::size_t kInlineLineCap = 128;

    GizmoLineBatch(GizmoRenderContext& ctx, const Color& color, float thickness)
        : m_Ctx(&ctx), m_Color(color), m_Thickness(thickness)
    {
    }

    GizmoLineBatch(const GizmoLineBatch&) = delete;
    GizmoLineBatch& operator=(const GizmoLineBatch&) = delete;
    GizmoLineBatch(GizmoLineBatch&&) = delete;
    GizmoLineBatch& operator=(GizmoLineBatch&&) = delete;

    ~GizmoLineBatch() { Flush(); }

    // Append a single line a -> b. Streams via Flush() if the inline buffer
    // fills.
    void AddLine(const GizmoPoint& a, const GizmoPoint& b)
    {
        if (m_Count >= kInlineLineCap)
            Flush();
        m_Buffer[m_Count * 2u] = a;
        m_Buffer[m_Count * 2u + 1u] = b;
        ++m_Count;
    }

    // Submit accumulated lines immediately and reset. The dtor calls this
    // automatically; explicit Flush() is rarely needed except during a
    // stream-overflow inside AddLine.
    void Flush()
    {
        if (m_Count == 0u || !m_Ctx)
            return;
        m_Ctx->DrawColoredLines(m_Buffer, m_Count, m_Color, m_Thickness);
        m_Count = 0u;
    }

    std::size_t LineCount() const { return m_Count; }
    bool        Empty()     const { return m_Count == 0u; }

private:
    GizmoRenderContext* m_Ctx;
    Color               m_Color;
    float               m_Thickness;
    std::size_t         m_Count {0};
    GizmoPoint          m_Buffer[kInlineLineCap * 2];
};

// Orthographic views have no camera distance that sets the projected scale, so
// screen-size-stable gizmos use orthoHeight * this factor instead: the distance at
// which a 45-degree vertical FOV sees the same height, 1 / (2 tan 22.5°).
inline constexpr float kOrthoEffectiveDistanceFactor = 1.2071f;

// Emit `segments` lines tracing an ellipse at `center` in the plane of (axisA,
// axisB), with semi-axes rA along axisA and rB along axisB.
void DrawCircleInto(GizmoLineBatch& batch,
                    const GizmoPoint& center,
                    const Mathematics::Vector3& axisA, float rA,
                    const Mathematics::Vector3& axisB, float rB,
                    int segments = 32);

// Wire ellipsoid as three rings of `segments` lines, in the planes of (axisX,
// axisY), (axisY, axisZ) and (axisZ, axisX), with semi-axes radii.x, radii.y and
// radii.z along the matching axes. Pass unit axes; equal radii draw a sphere, as
// GizmoRenderContext::DrawWireSphere does with the world axes.
void DrawWireEllipsoid(GizmoRenderContext& context,
                       const GizmoPoint& center,
                       const Mathematics::Vector3& axisX,
                       const Mathematics::Vector3& axisY,
                       const Mathematics::Vector3& axisZ,
                       const Mathematics::Vector3& radii,
                       const Color& color,
                       float thickness,
                       int segments = 32);

// Orthonormal camera-facing (right, up) basis for a billboarded icon, from the
// offset from the icon to the camera. World-X stands in for world-up when the view
// is near-vertical, so the basis stays well-conditioned above and below the point.
void BuildBillboardBasis(const Mathematics::Vector3& cameraFromIcon,
                         Mathematics::Vector3& right,
                         Mathematics::Vector3& up);

// World-space radius of a camera-facing gizmo icon (light, reflection probe, DDGI
// volume) at the offset `iconFromCamera` from the camera. With `orthoHeight > 0` the
// radius is a fixed fraction of the visible height, so the icon keeps its on-screen
// size at every zoom. Otherwise it scales with camera distance, clamped so far icons
// do not vanish and near ones do not balloon. Picking ray-tests against the same radius.
float ComputeGizmoIconWorldRadius(const Mathematics::Vector3& iconFromCamera, float orthoHeight);

// A camera-facing gizmo icon as picking sees it: a sphere around the icon centre
// whose radius is the icon's world radius padded so its outer details stay
// clickable.
struct GizmoIconPickSphere
{
    Mathematics::Vector3 Center;
    float PickRadius = 0.0f;
};

// Index of the icon sphere the ray reaches first, at or in front of the ray
// origin (entry point, or exit point when the origin is inside); empty when the
// ray reaches none. The ray direction must be unit length. Equal distances go to
// the earlier icon.
std::optional<std::size_t> PickNearestGizmoIcon(const GizmoRay& ray,
                                                std::span<const GizmoIconPickSphere> icons);

// The light or reflection probe whose camera-facing icon the pointer of `event` meets first; probe icons go
// before light icons, their draw order. Invalid when it meets none. The icons are tested as offsets from the
// event's anchor, against its AnchorRay. `orthoHeight` is the orthographic view height, 0 for perspective.
// `revealHidden` includes disabled entities and skips `isPickable`; otherwise `isPickable` filters each entity.
ECS::EntityHandle PickLightOrProbeIcon(ECS::World& world, const ScenePointerEvent& event, float orthoHeight,
                                       bool revealHidden, const std::function<bool(ECS::EntityHandle)>& isPickable);

// Unit tangent and bitangent spanning the plane whose normal is `unitNormal`:
// tangent = seed x normal, bitangent = normal x tangent. The seed is world up, or
// world X when |dot(normal, up)| exceeds 0.99 (within about 8 degrees of
// vertical). The normal must be unit length; a zero normal gives zero axes.
void BuildPlaneBasis(const Mathematics::Vector3& unitNormal,
                     Mathematics::Vector3& tangent,
                     Mathematics::Vector3& bitangent);

// --- Thick lines ------------------------------------------------------------
// Wide lines are not available on every backend (MoltenVK has none), so a gizmo
// line thicker than kThinLineThickness is drawn as a camera-facing quad, which
// gizmo_thick_line.vert makes.
//
// Thickness: with constantScreenSpaceWidth, thickness tracks an approximate
// pixel width (the world width scales with camera distance, or with the
// orthographic height). Otherwise it is a world-space half-width in hundredths
// of a unit (2.0 -> 0.02). smartDistanceScaling scales with
// sqrt(distance * kGizmoSmartDistanceReference) instead of distance.

// At or below this thickness DrawThickLine stays on the line pipeline.
inline constexpr float kThinLineThickness = 1.05f;

// Smart distance scaling equals linear distance scaling at this camera distance
// (world units): gizmos drawn nearer are larger than linear, farther smaller.
inline constexpr float kGizmoSmartDistanceReference = 6.0f;

// Half of the width in meters that a line of `thickness` has at `point` in the view of `context`.
float ThickLineHalfWidth(const GizmoRenderContext& context,
                         const GizmoPoint& point,
                         float thickness,
                         bool constantScreenSpaceWidth,
                         bool smartDistanceScaling);

// Line a -> b at `thickness`: a thick line above kThinLineThickness, otherwise a
// plain line. Above kThinLineThickness a degenerate segment draws nothing, and a
// context with no camera position draws a plain line.
void DrawThickLine(GizmoRenderContext& context,
                   const GizmoPoint& a,
                   const GizmoPoint& b,
                   const Color& color,
                   float thickness,
                   bool constantScreenSpaceWidth = true,
                   bool smartDistanceScaling = false);

// Append the thick line a -> b to outLines, for callers that submit many thick
// lines of one colour in one DrawThickLines call. Appends nothing at or below
// kThinLineThickness or for a degenerate segment.
void AppendThickLine(const GizmoPoint& a,
                     const GizmoPoint& b,
                     float thickness,
                     bool constantScreenSpaceWidth,
                     bool smartDistanceScaling,
                     std::vector<GizmoThickLine>& outLines);

// Append the lines between the points of the polyline base + offsets[i], as AppendThickLine does for each.
void AppendThickPolyline(const GizmoPoint& base,
                         std::span<const Mathematics::Vector3> offsets,
                         float thickness,
                         bool constantScreenSpaceWidth,
                         bool smartDistanceScaling,
                         std::vector<GizmoThickLine>& outLines);

// Wire circle of `segments` DrawThickLine segments in the plane of `normal`.
// Draws nothing for a non-positive radius, fewer than 3 segments or a
// degenerate normal.
void DrawThickWireCircle(GizmoRenderContext& context,
                         const GizmoPoint& center,
                         const Mathematics::Vector3& normal,
                         float radius,
                         const Color& color,
                         float thickness,
                         bool constantScreenSpaceLineWidth,
                         bool smartDistanceScaling = false,
                         int segments = 32);

// The DrawThickWireCircle segments as AppendThickLine lines.
void AppendThickWireCircle(const GizmoPoint& center,
                           const Mathematics::Vector3& normal,
                           float radius,
                           float thickness,
                           bool constantScreenSpaceLineWidth,
                           bool smartDistanceScaling,
                           std::vector<GizmoThickLine>& outLines,
                           int segments = 32);

		// Internal representation of a batch of gizmo lines that share the same
		// color and thickness. Vertices are stored as tightly packed xyz triplets,
		// in meters from the view's render origin.
		struct GizmoLineGroup
		{
		    Color color       {1.0f, 1.0f, 1.0f, 1.0f};
		    float thickness   {1.0f};
		    GizmoDepthMode depthMode {GizmoDepthMode::SceneDepth};
		    std::vector<float> vertices; // xyz triplets, 2 vertices per line
		};
		
		// Internal representation of a batch of gizmo triangles that share the same
		// color. Vertices are stored as tightly packed xyz triplets forming a
		// triangle list, in meters from the view's render origin. The vertex stage makes the
		// triangles of the thick lines and of the solid markers.
		struct GizmoTriangleGroup
		{
			    Color       color    {1.0f, 1.0f, 1.0f, 1.0f};
			    std::int32_t layer    {0};
			    GizmoDepthMode depthMode {GizmoDepthMode::SceneDepth};
		    std::vector<float> vertices; // xyz triplets, 3 vertices per triangle
		    std::vector<GizmoThickLine> ThickLines;
		    std::vector<GizmoMarker> Cubes;
		    std::vector<GizmoMarker> Spheres;
		};

		// The instances of one line shape that share a depth mode; each has its own color.
		struct GizmoShapeGroup
		{
		    const GizmoLineShape* Shape {nullptr};
		    GizmoDepthMode DepthMode {GizmoDepthMode::SceneDepth};
		    std::vector<GizmoShapeInstance> Instances;
		};
		
			// Per-view line/triangle groups accumulated by GizmoRenderContext. The Scene
			// View gizmo overlay pass consumes these groups to build vertex buffers and
			// issue draws. Call the Reset* helpers once per frame per view before
			// rendering gizmos for that view. ResetGizmoLineGroups also clears the line shapes.
			void ResetGizmoLineGroups(Rendering::ViewId viewId);
			const std::vector<GizmoLineGroup>* GetGizmoLineGroups(Rendering::ViewId viewId);
			// The line shapes the view has drawn, or null. A group with no instance is a shape of an earlier frame.
			const std::vector<GizmoShapeGroup>* GetGizmoShapeGroups(Rendering::ViewId viewId);
			void ResetGizmoTriangleGroups(Rendering::ViewId viewId);
			const std::vector<GizmoTriangleGroup>* GetGizmoTriangleGroups(Rendering::ViewId viewId);
			// Frees the line, line shape and triangle groups of a closed view and the vertex streams they keep.
			// The groups are per thread: call it on the thread that records the view's gizmos.
			void ReleaseGizmoGroups(Rendering::ViewId viewId);

			// Utility used by interactive gizmos for picking/dragging. Projects a
			// world-space ray onto an infinite line defined by an origin and
			// direction. Returns false if the ray and line are nearly parallel.
			bool ProjectRayOntoLine(const GizmoRay& ray,
			                        const Mathematics::Vector3& lineOrigin,
			                        const Mathematics::Vector3& lineDirection,
			                        float& outRayT,
			                        float& outLineT,
			                        Mathematics::Vector3& outClosestPoint);

		struct ScenePointerEvent;

class IGizmo
{
public:
    virtual ~IGizmo() = default;

    virtual void Render(GizmoRenderContext& context) = 0;

    // Hit-tests the pointer of `event`: its AnchorRay against points taken as offsets from its Anchor.
    virtual GizmoHitResult HitTest(const ScenePointerEvent& /*event*/)
    {
        return {};
    }

    virtual bool HandlePointerEvent(const ScenePointerEvent& /*event*/, const GizmoHit& /*hit*/)
    {
        return false;
    }
};

} // namespace SceneTools
} // namespace Editor
} // namespace GameEngine

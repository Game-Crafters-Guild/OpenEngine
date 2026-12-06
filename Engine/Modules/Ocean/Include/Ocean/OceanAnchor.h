#pragma once

#include "Mathematics/Matrix4x4.h"
#include "Mathematics/Vector3.h"
#include "Mathematics/WorldPosition.h"
#include "Types/Types.h"

namespace GameEngine::Rendering
{
struct CameraData;
} // namespace GameEngine::Rendering

namespace GameEngine::Engine::Renderer
{
class ViewRegistry;
} // namespace GameEngine::Engine::Renderer

namespace GameEngine::Ocean
{

/// A sector frame: the X and Z of one render origin sector, Y = 0; a point in it holds X and Z relative to that
/// origin and a world Y. It names any such frame: the anchor of the camera-snapped cascades and the records, a
/// view's frame (OceanCameraSector), the spray's frame. A point d meters from the origin rounds by ulp(d) / 2.
struct OceanAnchor
{
    int32 SectorX = 0;
    int32 SectorZ = 0;

    friend bool operator==(const OceanAnchor&, const OceanAnchor&) = default;
};

/// An eye in an anchor frame: the anchor, and the eye's X and Z in meters relative to the anchor origin.
struct OceanSnapEye
{
    OceanAnchor Anchor;
    float X = 0.0f;
    float Z = 0.0f;
};

/// The anchor of the frame: the X and Z of the render origin sector of the viewpoint camera, else of the first
/// pipeline Scene View with render layers, else of the first pipeline view; sector (0,0) with no camera. It reads
/// no current view, so every view and the extraction use one anchor in a frame.
OceanAnchor ResolveOceanAnchor(const Engine::Renderer::ViewRegistry& views);

/// The X and Z of the camera's render origin sector: the frame a view draws the surface in.
OceanAnchor OceanCameraSector(const Rendering::CameraData& camera);

/// The world position of the anchor origin: X and Z of the sector origin, Y = 0.
Mathematics::WorldPosition OceanAnchorOrigin(const OceanAnchor& anchor);

/// The camera's exact eye in the anchor frame: X and Z subtract the anchor origin in double and round once.
/// With the anchor at (0,0) they are cameraPos.x and cameraPos.z, bit for bit.
OceanSnapEye OceanEyeInAnchor(const Rendering::CameraData& camera, const OceanAnchor& anchor);

/// A point of the anchor frame in the world: X and Z add the anchor origin in double, Y is world. An axis
/// whose origin is 0 keeps the float, -0 included.
Mathematics::WorldPosition OceanAnchorPointToWorld(const OceanAnchor& anchor, const Mathematics::Vector3& point);

/// A point of the frame `from` in the frame `to`: X and Z move by the exact sector step in double and round
/// once; Y is world. In one frame it is the point, bit for bit.
Mathematics::Vector3 OceanPointInAnchor(const Mathematics::Vector3& point, const OceanAnchor& from,
                                        const OceanAnchor& to);

/// The view-projection of the camera for a point of the anchor frame. When the anchor and the camera's sector
/// both have X and Z 0 it is viewProj, bit for bit; else viewProjRel moved from the camera's sector to the anchor
/// origin in double, rounded once.
Mathematics::Matrix4x4 OceanAnchorViewProjection(const Rendering::CameraData& camera, const OceanAnchor& anchor);

/// The view matrix of the camera for a point of the anchor frame. When the anchor and the camera's sector both
/// have X and Z 0 it is view, bit for bit; else viewRel moved from the camera's sector to the anchor origin in
/// double, rounded once.
Mathematics::Matrix4x4 OceanAnchorView(const Rendering::CameraData& camera, const OceanAnchor& anchor);

/// The phase of a texel grid at an anchor origin on one axis: the origin modulo `texel` in double, in
/// [0, texel). A snap in the anchor frame adds it before it rounds to the grid and subtracts it after, so the
/// snapped origin lies on the world texel grid in every anchor. +0 at origin 0.
float64 OceanAnchorGridPhase(float64 anchorOrigin, float32 texel);

/// The texel-grid corner at or below `coordinate` of the anchor frame on one axis, on the world texel grid:
/// floor((coordinate + s) / texel) * texel - s with s = OceanAnchorGridPhase. At origin 0 it is
/// floor(coordinate / texel) * texel, bit for bit.
float32 OceanSnapToAnchorGrid(float64 anchorOrigin, float32 coordinate, float32 texel);

/// The FFT pattern offset of a sector origin on one axis: the origin modulo the pattern period (the largest
/// FFT tile, a power of two) in meters, exact in 32 bits; 0 at origin 0. A shader samples the tile of size w at
/// `relative / w + fract(offset / w)`, so a point relative to that origin reads the pattern of its world point.
float32 OceanFFTPatternOffset(float64 sectorOriginMeters);

} // namespace GameEngine::Ocean

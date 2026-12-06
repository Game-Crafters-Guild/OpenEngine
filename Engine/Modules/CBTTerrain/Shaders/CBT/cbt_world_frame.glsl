// The world frame constants that the CBT kernels and the terrain bake kernel read: the sector size (mirror
// Mathematics::kWorldSectorSize and GE_SECTOR_SIZE) and the near band of a planar bake frame (mirror
// Mathematics::kNearOriginFrameMeters, through CBTLayout.h kCBTPlanarNearBandMeters).

#ifndef CBT_WORLD_FRAME_GLSL
#define CBT_WORLD_FRAME_GLSL

// Meters per world sector.
const float CBT_SECTOR_SIZE = 1024.0;

// Meters from a planar bake frame's origin on each axis. Inside it a reader keeps the frame's 32-bit values; past it
// the modifier bake measures each modifier in its own frame.
const float CBT_PLANAR_NEAR_BAND = 16384.0;

// True when a frame position is inside the near band on both axes, the bound included (mirror InNearBand in
// TerrainModifierFootprint.h).
bool CBT_InNearBand(vec2 frame)
{
    return all(lessThanEqual(abs(frame), vec2(CBT_PLANAR_NEAR_BAND)));
}

#endif // CBT_WORLD_FRAME_GLSL

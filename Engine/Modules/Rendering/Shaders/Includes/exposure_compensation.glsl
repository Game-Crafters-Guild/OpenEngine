// The view's exposure compensation state, 8 bytes (Pipeline::kViewExposureCompensationBytes): the stops
// that auto_exposure_resolve.comp took from the compensation curve, and valid = 1 once it wrote them. The
// star pass multiplies by GE_ExposureCompensationUndo() so that the stars keep their metered brightness.
//
// Includers define GE_EXPOSURE_COMPENSATION_BINDING (set 0). GE_EXPOSURE_COMPENSATION_WRITABLE is
// defined only by the resolve, the one pass that writes it (read-write: the web cook refuses writeonly
// storage).
#ifndef GE_EXPOSURE_COMPENSATION_GLSL
#define GE_EXPOSURE_COMPENSATION_GLSL

#ifndef GE_EXPOSURE_COMPENSATION_BINDING
#error "define GE_EXPOSURE_COMPENSATION_BINDING before including exposure_compensation.glsl"
#endif

#ifdef GE_EXPOSURE_COMPENSATION_WRITABLE
layout(set = 0, binding = GE_EXPOSURE_COMPENSATION_BINDING, std430) restrict buffer ExposureCompensationBlock
#else
layout(set = 0, binding = GE_EXPOSURE_COMPENSATION_BINDING, std430) readonly buffer ExposureCompensationBlock
#endif
{
    float compensationStops; // the curve's stops at the reading (+ brightens)
    uint compensationValid;  // 1 once the resolve has written
} uCompensation;

// The stops the compensation curve may be undone by: it never brightens past the metered exposure
// and never by more than 8 stops (a stale or garbage word reads as no undo).
const float kExposureCompensationUndoMaxStops = 8.0;

#ifndef GE_EXPOSURE_COMPENSATION_WRITABLE
// The factor that cancels a darkening compensation: 2^-stops for a negative compensation, 1 when the
// resolve has not written or the curve brightens.
float GE_ExposureCompensationUndo()
{
    if (uCompensation.compensationValid != 1u)
        return 1.0;
    float stops = uCompensation.compensationStops;
#if defined(GE_COMPAT_PROFILE)
    bool finite = stops == stops && abs(stops) < 3.4e38;
#else
    bool finite = !isnan(stops) && !isinf(stops);
#endif
    if (!finite)
        return 1.0;
    return exp2(clamp(-stops, 0.0, kExposureCompensationUndoMaxStops));
}
#endif

#endif // GE_EXPOSURE_COMPENSATION_GLSL

#include "Engine/Rendering/ColorGradeParamsUBO.h"

#include "Engine/Rendering/PostProcessSettings.h"
#include "Mathematics/Interpolation.h"
#include "Mathematics/Matrix3x3.h"
#include "Mathematics/MatrixOps.h"
#include "Mathematics/Vector2.h"
#include "Mathematics/Vector3.h"

#include <algorithm>
#include <cmath>

#include <glm/glm.hpp>

namespace GameEngine::Engine::Renderer {

namespace {

using Mathematics::Matrix3x3;
using Mathematics::Vector2;
using Mathematics::Vector3;

// CIE 1931 xy chromaticities of the Rec. 709 primaries and of the D65 white (ITU-R BT.709-6).
const Vector2 kRec709RedXy{0.640f, 0.330f};
const Vector2 kRec709GreenXy{0.300f, 0.600f};
const Vector2 kRec709BlueXy{0.150f, 0.060f};
const Vector2 kD65WhiteXy{0.3127f, 0.3290f};

// Nominal correlated color temperature of D65 in kelvin (CIE 15:2004).
constexpr float kD65Kelvin = 6504.0f;
// CIE standard illuminant A, the tungsten source, in kelvin (CIE 15:2004). Temperature -100 corrects
// a light near it: the light keeps the Duv offset of D65 from the locus.
constexpr float kTungstenKelvin = 2856.0f;
// Hottest temperature of the Planckian locus approximation (Krystek 1985). Temperature +100 corrects it.
constexpr float kLocusHottestKelvin = 15000.0f;
// A mired is one per megakelvin: mired = kMiredPerKelvinReciprocal / kelvin.
constexpr float kMiredPerKelvinReciprocal = 1.0e6f;
// Distance from the Planckian locus at which CIE 15:2004 stops defining a color temperature.
// Tint +-100 reaches it.
constexpr float kMaxDuv = 0.05f;
// Half the mired step of the finite difference that gives the locus tangent.
constexpr float kLocusTangentHalfStepMired = 0.5f;
// Lowest cone response of the light to correct, as a fraction of D65's, so no cone gain is above 5.
// Tint stops on this contour where a cool Temperature would carry the light past it.
constexpr float kMinConeResponse = 0.2f;

// Rows of the Bradford cone response matrix, XYZ to LMS (Lam 1985; ICC.1:2010 Annex E).
const Vector3 kBradfordRowL{0.8951f, 0.2664f, -0.1614f};
const Vector3 kBradfordRowM{-0.7502f, 1.7135f, 0.0367f};
const Vector3 kBradfordRowS{0.0389f, -0.0685f, 1.0296f};

// Band-limit sanitizer (the single choke point — schema, converter, blend and
// IPC writes all funnel through here before the GPU sees a value): start clamps
// to [0,1]; end clamps to [0,1] then raises to start + kColorGradeMinBandWidth,
// so a degenerate or reversed authored pair yields the narrowest valid ramp at
// the authored start instead of an undefined smoothstep.
void SanitizeBandRange(float32 start, float32 end, float& outStart, float& outEnd)
{
    outStart = Math::Clamp01(start);
    outEnd = std::max(Math::Clamp01(end), outStart + kColorGradeMinBandWidth);
}

// CIE XYZ of a chromaticity at luminance Y = 1.
Vector3 XyToXyz(const Vector2& xy)
{
    return Vector3(xy.x / xy.y, 1.0f, (1.0f - xy.x - xy.y) / xy.y);
}

// CIE 1931 xy to the CIE 1960 uv diagram, where the Planckian locus and Duv are defined.
Vector2 XyToUv(const Vector2& xy)
{
    const float d = -2.0f * xy.x + 12.0f * xy.y + 3.0f;
    return Vector2(4.0f * xy.x / d, 6.0f * xy.y / d);
}

Vector2 UvToXy(const Vector2& uv)
{
    const float d = 2.0f * uv.x - 8.0f * uv.y + 4.0f;
    return Vector2(3.0f * uv.x / d, 2.0f * uv.y / d);
}

// The Planckian locus in CIE 1960 uv, valid from 1000 K to 15000 K (Krystek 1985, Color Res. Appl. 10(1)).
Vector2 PlanckianUv(float kelvin)
{
    const float t = kelvin;
    const float u = (0.860117757f + 1.54118254e-4f * t + 1.28641212e-7f * t * t) /
                    (1.0f + 8.42420235e-4f * t + 7.08145163e-7f * t * t);
    const float v = (0.317398726f + 4.22806245e-5f * t + 4.20481691e-8f * t * t) /
                    (1.0f - 2.89741816e-5f * t + 1.61456053e-7f * t * t);
    return Vector2(u, v);
}

// Mired of the light that Temperature corrects. Each half of the slider is linear in mired, the unit
// in which equal steps look equal: -100 is illuminant A, 0 is D65, +100 the locus' hottest point.
float SourceMired(float temperature)
{
    const float d65 = kMiredPerKelvinReciprocal / kD65Kelvin;
    const float end = temperature < 0.0f ? kMiredPerKelvinReciprocal / kTungstenKelvin
                                         : kMiredPerKelvinReciprocal / kLocusHottestKelvin;
    return Math::Lerp(d65, end, std::abs(temperature) / kColorGradeTemperatureTintRange);
}

// The light to correct at Tint 0, in CIE 1960 uv, and the unit locus normal there, + toward green.
struct LocusPoint
{
    Vector2 Uv;
    Vector2 Normal;
};

// Temperature moves D65 along the Planckian locus by the locus' own displacement, so 0 gives D65 exactly.
LocusPoint SourceLocusPoint(float temperature)
{
    const float mired = SourceMired(temperature);
    const Vector2 along = PlanckianUv(kMiredPerKelvinReciprocal / mired) - PlanckianUv(kD65Kelvin);
    const Vector2 tangent = PlanckianUv(kMiredPerKelvinReciprocal / (mired + kLocusTangentHalfStepMired)) -
                            PlanckianUv(kMiredPerKelvinReciprocal / (mired - kLocusTangentHalfStepMired));
    Vector2 normal(-tangent.y, tangent.x);
    normal = normal * (1.0f / normal.Length());
    if (normal.y < 0.0f)
        normal = normal * -1.0f;
    return {XyToUv(kD65WhiteXy) + along, normal};
}

// Bradford cone responses of a light at luminance 1, each as a fraction of D65's.
Vector3 RelativeConeResponses(const Matrix3x3& bradford, const Vector2& uv)
{
    const Vector3 cones = bradford.Transform(XyToXyz(UvToXy(uv)));
    const Vector3 d65 = bradford.Transform(XyToXyz(kD65WhiteXy));
    return Vector3(cones.x / d65.x, cones.y / d65.y, cones.z / d65.z);
}

// Tint's Duv along the normal (+ toward green, so the correction pushes magenta), stopped where a cone
// response reaches kMinConeResponse. (response - floor) x v is linear in uv: the stop is a line's root.
float SourceDuv(const Matrix3x3& bradford, const LocusPoint& point, float tint)
{
    const float duv = kMaxDuv * tint / kColorGradeTemperatureTintRange;
    const Vector2 offsetUv = point.Uv + point.Normal * duv;
    const Vector3 floorResponse(kMinConeResponse, kMinConeResponse, kMinConeResponse);
    const Vector3 atLocus = (RelativeConeResponses(bradford, point.Uv) - floorResponse) * point.Uv.y;
    const Vector3 atOffset = (RelativeConeResponses(bradford, offsetUv) - floorResponse) * offsetUv.y;
    float reach = 1.0f;
    for (int cone = 0; cone < 3; ++cone)
        if (atOffset[cone] < 0.0f)
            reach = std::min(reach, atLocus[cone] / (atLocus[cone] - atOffset[cone]));
    return duv * reach;
}

// Rec. 709 linear RGB to XYZ, from the primaries and the white (SMPTE RP 177).
Matrix3x3 Rec709ToXyz()
{
    const Matrix3x3 primaries(glm::mat3(glm::vec3(XyToXyz(kRec709RedXy)), glm::vec3(XyToXyz(kRec709GreenXy)),
                                        glm::vec3(XyToXyz(kRec709BlueXy))));
    const Vector3 scale = Mathematics::Inverse(primaries).Transform(XyToXyz(kD65WhiteXy));
    Matrix3x3 normalized = primaries;
    for (int column = 0; column < 3; ++column)
        normalized[column] *= scale[column];
    return normalized;
}

// Von Kries adaptation in Bradford cone space from the light to correct to D65, as a Rec. 709 RGB
// matrix: RGB to XYZ to LMS, each cone divided by its response to the light, then back.
Matrix3x3 WhiteBalanceMatrix(float temperature, float tint)
{
    const Matrix3x3 bradford = Matrix3x3::FromRows(kBradfordRowL, kBradfordRowM, kBradfordRowS);
    const Matrix3x3 toCones = bradford * Rec709ToXyz();
    const LocusPoint point = SourceLocusPoint(temperature);
    const Vector3 response =
        RelativeConeResponses(bradford, point.Uv + point.Normal * SourceDuv(bradford, point, tint));
    Matrix3x3 gains = Matrix3x3::Identity();
    for (int cone = 0; cone < 3; ++cone)
        gains[cone][cone] = 1.0f / response[cone];
    return Mathematics::Inverse(toCones) * gains * toCones;
}

} // namespace

void FillColorGradeParamsUBO(const PostProcessSettings& settings, ColorGradeParamsUBO& out)
{
    out.shadowsR = settings.ColorGradeShadowsR;
    out.shadowsG = settings.ColorGradeShadowsG;
    out.shadowsB = settings.ColorGradeShadowsB;
    out.shadowsMaster = settings.ColorGradeShadowsMaster;
    out.midtonesR = settings.ColorGradeMidtonesR;
    out.midtonesG = settings.ColorGradeMidtonesG;
    out.midtonesB = settings.ColorGradeMidtonesB;
    out.midtonesMaster = settings.ColorGradeMidtonesMaster;
    out.highlightsR = settings.ColorGradeHighlightsR;
    out.highlightsG = settings.ColorGradeHighlightsG;
    out.highlightsB = settings.ColorGradeHighlightsB;
    out.highlightsMaster = settings.ColorGradeHighlightsMaster;

    // Delta encoding so a zero-filled placeholder reads as an identity grade.
    out.contrastMinusOne = settings.ColorGradeContrast - 1.0f;
    out.saturationMinusOne = settings.ColorGradeSaturation - 1.0f;
    out.gradeInLinear = (settings.ColorGradeInLog != 0) ? 0.0f : 1.0f;
    out.hueShiftTurns = std::clamp(settings.ColorGradeHueShift, -kColorGradeHueShiftRangeDegrees,
                                   kColorGradeHueShiftRangeDegrees) /
                        360.0f;

    // Band limits: sanitize, then delta-encode against the shader-side defaults
    // (zero-filled placeholder == default partition).
    float shadowsStart = 0.0f, shadowsEnd = 0.0f, highlightsStart = 0.0f, highlightsEnd = 0.0f;
    SanitizeBandRange(settings.ColorGradeShadowsStart, settings.ColorGradeShadowsEnd,
                      shadowsStart, shadowsEnd);
    SanitizeBandRange(settings.ColorGradeHighlightsStart, settings.ColorGradeHighlightsEnd,
                      highlightsStart, highlightsEnd);
    out.shadowsStartDelta = shadowsStart - kColorGradeShadowsStartDefault;
    out.shadowsEndDelta = shadowsEnd - kColorGradeShadowsEndDefault;
    out.highlightsStartDelta = highlightsStart - kColorGradeHighlightsStartDefault;
    out.highlightsEndDelta = highlightsEnd - kColorGradeHighlightsEndDefault;

    // White balance only for authored values: at neutral the rows and the active flag stay
    // exactly zero, so the shader skips the stage and a neutral grade does not pay a rounded matrix.
    const float temperature = std::clamp(settings.ColorGradeTemperature, -kColorGradeTemperatureTintRange,
                                         kColorGradeTemperatureTintRange);
    const float tint = std::clamp(settings.ColorGradeTint, -kColorGradeTemperatureTintRange,
                                  kColorGradeTemperatureTintRange);
    const bool neutral = temperature == 0.0f && tint == 0.0f;
    const Matrix3x3 matrix = neutral ? Matrix3x3::Identity() : WhiteBalanceMatrix(temperature, tint);
    out.whiteBalanceActive = neutral ? 0.0f : 1.0f;
    // Matrix3x3 is column-major: matrix[column][row].
    out.whiteBalanceRow0X = matrix[0][0] - 1.0f;
    out.whiteBalanceRow0Y = matrix[1][0];
    out.whiteBalanceRow0Z = matrix[2][0];
    out.whiteBalanceRow1X = matrix[0][1];
    out.whiteBalanceRow1Y = matrix[1][1] - 1.0f;
    out.whiteBalanceRow1Z = matrix[2][1];
    out.whiteBalanceRow2X = matrix[0][2];
    out.whiteBalanceRow2Y = matrix[1][2];
    out.whiteBalanceRow2Z = matrix[2][2] - 1.0f;
}

} // namespace GameEngine::Engine::Renderer

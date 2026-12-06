#include "UI/Controls/Widgets/SceneView/SceneViewRulerOverlay.h"

#include "Editor/Settings/SceneViewSettings.h"
#include "Logger/Logger.h"
#include "Mathematics/Interpolation.h"
#include "Rendering/Text/FontAtlas.h"
#include "SceneView/SceneViewController.h"
#include "UI/Controls/Label.h"
#include "UI/Controls/Widgets/SceneView/SceneViewRulerLabels.h"
#include "UI/Registration/ElementRegistration.h"
#include "UI/ResolvedStyle.h"
#include "UI/StyleProperties.h"
#include "UI/UIManager.h"
#include "UI/UIPrimitive.h"
#include "UI/UIStyle.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace GameEngine
{
namespace
{
// Layout constants.
constexpr float kFontSize      = 10.0f; // physical pixels
// The least camera distance the rulers map, in world units: it keeps the scale finite.
constexpr float kMinDistance = 0.0001f;
// A major tick spans its band. A mid tick starts at this fraction of the band from its outer edge, a minor tick at this
// fraction.
constexpr float kMidTickStart = 0.33f;
constexpr float kMinorTickStart = 0.66f;
// In physical pixels: the gap between a label and its tick or the band's inner edge, the drop of a label below the top
// band's top edge or below its left-band tick, and the least space between a label and its band's outer edge.
constexpr float kLabelGapPx = 2.0f;
constexpr float kLabelDropPx = 1.0f;
constexpr float kLabelMarginPx = 1.0f;

// Major tick spacing in pixels stays in this range as the user zooms.
constexpr float kMinMajorPx  = 64.0f;
constexpr float kMaxMajorPx  = 130.0f;

// Pick a "nice" world-unit step for the ruler so a major tick spans at least
// kMinMajorPx and at most kMaxMajorPx pixels at the current zoom. Steps follow
// the standard 1, 2, 5, 10, 20, 50, 100, ... progression (and 0.5, 0.2, 0.1
// at small scales). worldPerPixel must be > 0.
float ChooseMajorStepWorld(float worldPerPixel)
{
    if (!(worldPerPixel > 0.0f))
        return 1.0f;

    float step = 1.0f;
    auto pxOf = [&]() { return step / worldPerPixel; };

    int guard = 64;
    while (pxOf() < kMinMajorPx && guard-- > 0)
    {
        const float exp10 = std::pow(10.0f, std::floor(std::log10(step)));
        const float mant  = step / exp10;
        if      (mant < 1.5f) step = 2.0f  * exp10;
        else if (mant < 3.5f) step = 5.0f  * exp10;
        else                  step = 10.0f * exp10;
    }
    guard = 64;
    while (pxOf() > kMaxMajorPx && guard-- > 0)
    {
        const float exp10 = std::pow(10.0f, std::floor(std::log10(step)));
        const float mant  = step / exp10;
        if      (mant > 7.0f) step = 5.0f * exp10;
        else if (mant > 3.0f) step = 2.0f * exp10;
        else if (mant > 1.5f) step = 1.0f * exp10;
        else                  step = 5.0f * (exp10 * 0.1f);
    }
    return step;
}

// One ruler's map between the visible world values along its axis and the overlay's physical pixels. The top ruler
// maps world X to the left and right edges; the left ruler maps world Y, which points up, to the bottom and top edges.
struct RulerAxis
{
    float WorldMin = 0.0f;
    float WorldMax = 1.0f;
    float PixelAtMin = 0.0f; // the pixel of WorldMin
    float PixelAtMax = 1.0f; // the pixel of WorldMax
};

float WorldToPixel(const RulerAxis& axis, float world)
{
    return Math::Remap(axis.WorldMin, axis.WorldMax, axis.PixelAtMin, axis.PixelAtMax, world);
}

float PixelToWorld(const RulerAxis& axis, float pixel)
{
    return Math::Remap(axis.PixelAtMin, axis.PixelAtMax, axis.WorldMin, axis.WorldMax, pixel);
}

// The first and the last minor tick between two world values, as multiples of `minorWorld`.
void TickRange(float fromWorld, float toWorld, float minorWorld, long long& firstTick, long long& lastTick)
{
    firstTick = static_cast<long long>(std::floor(std::min(fromWorld, toWorld) / minorWorld));
    lastTick = static_cast<long long>(std::ceil(std::max(fromWorld, toWorld) / minorWorld));
}

// Width of a string in physical pixels at the given (physical) font size.
float MeasureTextWidth(Rendering::Text::FontAtlas* font, std::string_view text, float physicalSize)
{
    if (!font || text.empty()) return 0.0f;
    static thread_local Rendering::Text::FontAtlas::ShapeResult s_Shape;
    font->ShapeText(text, physicalSize, s_Shape, 0xFFFFFFFFu);
    float maxX = 0.0f;
    for (const auto& gp : s_Shape.glyphs)
        maxX = std::max(maxX, gp.x + gp.width);
    return maxX;
}
} // namespace

SceneViewRulerOverlay::SceneViewRulerOverlay()
{
    AddClass("scene-view-ruler-overlay");
}

void SceneViewRulerOverlay::SetCursor(float localX, float localY, bool inside)
{
    if (inside == m_CursorInside &&
        std::fabs(localX - m_CursorX) < 0.5f &&
        std::fabs(localY - m_CursorY) < 0.5f)
        return;

    m_CursorX     = localX;
    m_CursorY     = localY;
    m_CursorInside = inside;

    if (m_LastShown)
        MarkDirty(VisualDirty);
}

void SceneViewRulerOverlay::Tick()
{
    if (!m_Controller)
    {
        if (!HasClass("hidden"))
            AddClass("hidden");
        if (m_LastShown)
        {
            m_LastShown = false;
            MarkDirty(VisualDirty);
        }
        return;
    }

    const auto& settings = Editor::SceneViewSettings::Get();
    const bool show = m_Controller->Is2DMode() && settings.GetShowRulers();

    static bool s_LoggedOnce = false;
    if (!s_LoggedOnce)
    {
        s_LoggedOnce = true;
        Logger::Log::Info("SceneViewRulerOverlay: first tick — Is2DMode={} ShowRulers={} viewport={}x{}",
                          m_Controller->Is2DMode(),
                          settings.GetShowRulers(),
                          GetLayoutWidth(),
                          GetLayoutHeight());
    }

    if (!show)
    {
        if (!HasClass("hidden"))
            AddClass("hidden");
        if (m_LastShown)
        {
            m_LastShown = false;
            MarkDirty(VisualDirty);
        }
        return;
    }

    if (HasClass("hidden"))
        RemoveClass("hidden");

    const auto pose = m_Controller->GetCameraPose();
    const Mathematics::Vector3 camera = pose.Position - Mathematics::WorldPosition{};
    const float vw  = GetLayoutWidth();
    const float vh  = GetLayoutHeight();
    const int  scale = settings.GetPixelPerfectScale();
    const bool pp    = settings.GetPixelPerfect2D();
    const float op   = settings.GetRulerOpacity();
    const uint32_t indCol = settings.GetRulerIndicatorColor();
    const float    indTh  = settings.GetRulerIndicatorThickness();
    const UIManager* manager = GetOwnerManager();
    const float contentScale = manager && manager->GetContentScale() > 0.0f ? manager->GetContentScale() : 1.0f;

    if (!m_LastShown
        || camera.x  != m_LastCamX
        || camera.y  != m_LastCamY
        || pose.Distance != m_LastDistance
        || vw            != m_LastViewW
        || vh            != m_LastViewH
        || scale         != m_LastPixelScale
        || pp            != m_LastPixelPerfect
        || std::fabs(op - m_LastOpacity) > 0.001f
        || indCol        != m_LastIndicatorColor
        || std::fabs(indTh - m_LastIndicatorThickness) > 0.01f
        || contentScale  != m_LastContentScale)
    {
        m_LastCamX        = camera.x;
        m_LastCamY        = camera.y;
        m_LastDistance    = pose.Distance;
        m_LastViewW       = vw;
        m_LastViewH       = vh;
        m_LastPixelScale  = scale;
        m_LastPixelPerfect = pp;
        m_LastOpacity     = op;
        m_LastIndicatorColor     = indCol;
        m_LastIndicatorThickness = indTh;
        m_LastContentScale       = contentScale;
        m_LastShown       = true;
        UpdateReadout(pose.Distance, contentScale, op);
        MarkDirty(VisualDirty);
    }
}

void SceneViewRulerOverlay::UpdateReadout(float distance, float contentScale, float opacity)
{
    if (!m_Readout)
        return;
    // The readout counts the physical pixels that one world unit spans: the overlay's layout height times the content
    // scale, over the camera distance. The rulers use the height of their emit rectangle.
    const float paneHeightPx = std::max(1.0f, GetLayoutHeight() * contentScale);
    const float worldPerPixel = std::max(kMinDistance, distance) / paneHeightPx;
    const auto& settings = Editor::SceneViewSettings::Get();
    const std::optional<int> pixelScale =
        settings.GetPixelPerfect2D() ? std::optional<int>(settings.GetPixelPerfectScale()) : std::nullopt;
    m_Readout->SetText(MagnificationLabel(worldPerPixel, pixelScale));
    m_Readout->Style().Set(Style::Opacity, Math::Clamp01(opacity));
}

void SceneViewRulerOverlay::OnGeneratePrimitives(UI::PrimitiveEmitContext& ctx,
                                                 const ResolvedStyle& /*style*/,
                                                 float x, float y, float w, float h)
{
    // Parallel-drain thread contract: custom emission may touch shared
    // text/measure state, so it never runs on a JobSystem worker — escalate
    // and let the drain re-emit this element on the UI thread.
    if (ctx.OffThread)
    {
        if (ctx.EscalateFlag)
            *ctx.EscalateFlag = true;
        return;
    }

    using namespace UI;

    if (!m_Controller || !m_Controller->Is2DMode())
        return;
    if (w <= 4.0f || h <= 4.0f)
        return;
    if (!Editor::SceneViewSettings::Get().GetShowRulers())
        return;

    // The bands draw where their boxes lie (SceneViewport.css). The boxes lay out in logical pixels; this overlay
    // draws in physical pixels.
    if (!m_TopBand || !m_LeftBand)
        return;
    const float scale = ctx.ContentScale > 0.0f ? ctx.ContentScale : 1.0f;
    const float topBand = m_TopBand->GetLayoutHeight() * scale;
    const float leftBand = m_LeftBand->GetLayoutWidth() * scale;
    const float topNudge = (m_TopBand->GetLayoutY() - GetLayoutY()) * scale;
    // The readout covers the corner and, when its text is wide, the start of the top band: the top ruler starts at
    // its right edge.
    const float readoutRight =
        m_Readout ? (m_Readout->GetLayoutX() - GetLayoutX() + m_Readout->GetLayoutWidth()) * scale : 0.0f;
    const float topRulerStart = std::max(leftBand, readoutRight);

    const auto pose = m_Controller->GetCameraPose();
    const float distance = std::max(kMinDistance, pose.Distance);

    // 2D camera basis: right=+X, up=+Y, forward=+Z. The camera distance is the
    // orthographic visible height in world units.
    const float halfHeight = distance * 0.5f;
    const float aspect = (h > 0.0f) ? (w / h) : 1.0f;
    const float halfWidth = halfHeight * aspect;
    const Mathematics::Vector3 camera = pose.Position - Mathematics::WorldPosition{};
    const RulerAxis horizontal{camera.x - halfWidth, camera.x + halfWidth, x, x + w};
    const RulerAxis vertical{camera.y - halfHeight, camera.y + halfHeight, y + h, y};

    const float worldPerPixelX = (2.0f * halfWidth) / std::max(1.0f, w);
    const float worldPerPixelY = (2.0f * halfHeight) / std::max(1.0f, h);

    // The top band draws where its box lies, which can be above the overlay's own top edge.
    const float topY = y + topNudge;

    // User-configurable transparency multiplier (0..1). Scales the alpha of
    // every ruler primitive so the whole overlay can be made more see-through
    // without rebalancing the per-element opacities individually.
    const float rulerOpacity = Math::Clamp01(Editor::SceneViewSettings::Get().GetRulerOpacity());

    // Color palette — neutral dark with a warm cursor accent.
    const uint32_t bandColor = PackColor(0.10f, 0.10f, 0.10f, 0.85f * rulerOpacity);
    const uint32_t tickMinor = PackColor(0.55f, 0.55f, 0.55f, 0.90f * rulerOpacity);
    const uint32_t tickMajor = PackColor(0.85f, 0.85f, 0.85f, 1.00f * rulerOpacity);
    const uint32_t labelColor = PackColor(0.78f, 0.78f, 0.78f, 1.00f * rulerOpacity);

    // Cursor indicator color and thickness come from settings. The configured
    // ARGB alpha is honored, then scaled by rulerOpacity for the global fade.
    const uint32_t indicatorArgb = Editor::SceneViewSettings::Get().GetRulerIndicatorColor();
    const float indicatorThickness =
        std::max(0.5f, Editor::SceneViewSettings::Get().GetRulerIndicatorThickness());
    uint32_t cursorColor;
    {
        const uint8_t red = static_cast<uint8_t>((indicatorArgb >> 16) & 0xFF);
        const uint8_t green = static_cast<uint8_t>((indicatorArgb >> 8) & 0xFF);
        const uint8_t blue = static_cast<uint8_t>(indicatorArgb & 0xFF);
        const uint8_t alpha = static_cast<uint8_t>((indicatorArgb >> 24) & 0xFF);
        const uint8_t scaledAlpha = static_cast<uint8_t>(
            std::clamp(static_cast<int>(std::round(static_cast<float>(alpha) * rulerOpacity)), 0, 255));
        cursorColor = PackColorU8(red, green, blue, scaledAlpha);
    }

    // ---------- Background bands ----------
    ctx.Emit(MakeRect(x, topY, w, topBand, bandColor));                   // top
    ctx.Emit(MakeRect(x, y + topBand, leftBand, h - topBand, bandColor)); // left

    // The labels' font size in logical pixels: the text draws kFontSize physical pixels high at every scale.
    const float labelSize = kFontSize / scale;

    // ---------- Horizontal ruler ticks ----------
    {
        const float majorWorld = ChooseMajorStepWorld(worldPerPixelX);
        const float minorWorld = majorWorld * 0.1f;

        const float startScreenX = x + topRulerStart;
        const float endScreenX   = x + w;

        long long firstTick = 0;
        long long lastTick = 0;
        TickRange(PixelToWorld(horizontal, startScreenX), PixelToWorld(horizontal, endScreenX), minorWorld,
                  firstTick, lastTick);

        for (long long tick = firstTick; tick <= lastTick; ++tick)
        {
            const float worldValue = static_cast<float>(tick) * minorWorld;
            const float tickX = std::round(WorldToPixel(horizontal, worldValue));
            if (tickX < startScreenX - 1.0f || tickX > endScreenX + 1.0f)
                continue;

            const bool isMajor = (tick % 10 == 0);
            const bool isMid   = !isMajor && (tick % 5 == 0);
            const float top = isMajor ? topY
                            : isMid   ? (topY + topBand * kMidTickStart)
                                      : (topY + topBand * kMinorTickStart);
            ctx.Emit(MakeLine(tickX, top, tickX, topY + topBand, 1.0f,
                              isMajor ? tickMajor : tickMinor));

            if (isMajor && ctx.FontAtlas)
                ctx.EmitText(RulerLabel(worldValue), tickX + kLabelGapPx, topY + kLabelDropPx, labelSize, labelColor,
                             ctx.FontAtlas);
        }
    }

    // ---------- Vertical ruler ticks ----------
    {
        const float majorWorld = ChooseMajorStepWorld(worldPerPixelY);
        const float minorWorld = majorWorld * 0.1f;

        const float startScreenY = y + topBand;
        const float endScreenY   = y + h;

        long long firstTick = 0;
        long long lastTick = 0;
        TickRange(PixelToWorld(vertical, startScreenY), PixelToWorld(vertical, endScreenY), minorWorld, firstTick,
                  lastTick);

        for (long long tick = firstTick; tick <= lastTick; ++tick)
        {
            const float worldValue = static_cast<float>(tick) * minorWorld;
            const float tickY = std::round(WorldToPixel(vertical, worldValue));
            if (tickY < startScreenY - 1.0f || tickY > endScreenY + 1.0f)
                continue;

            const bool isMajor = (tick % 10 == 0);
            const bool isMid   = !isMajor && (tick % 5 == 0);
            const float left = isMajor ? x
                              : isMid   ? (x + leftBand * kMidTickStart)
                                        : (x + leftBand * kMinorTickStart);
            ctx.Emit(MakeLine(left, tickY, x + leftBand, tickY, 1.0f,
                              isMajor ? tickMajor : tickMinor));

            if (isMajor && ctx.FontAtlas)
            {
                const std::string label = RulerLabel(worldValue);
                // Right-align the label inside the band so digits stack neatly.
                const float advance = MeasureTextWidth(ctx.FontAtlas, label, kFontSize);
                const float labelX = x + std::max(kLabelMarginPx, leftBand - advance - kLabelGapPx);
                ctx.EmitText(label, labelX, tickY + kLabelDropPx, labelSize, labelColor, ctx.FontAtlas);
            }
        }
    }

    // ---------- Cursor indicators ----------
    if (m_CursorInside)
    {
        // SetCursor is fed from pointer events, which are logical CSS px; the
        // rest of this overlay works in physical px, so convert on the way in.
        const float cursorX = m_CursorX * scale;
        const float cursorY = m_CursorY * scale;
        if (cursorX >= topRulerStart && cursorX <= w)
        {
            const float indicatorX = x + std::round(cursorX);
            ctx.Emit(MakeLine(indicatorX, topY, indicatorX, topY + topBand, indicatorThickness, cursorColor));
        }
        if (cursorY >= topBand && cursorY <= h)
        {
            const float indicatorY = y + std::round(cursorY);
            ctx.Emit(MakeLine(x, indicatorY, x + leftBand, indicatorY, indicatorThickness, cursorColor));
        }
    }

}

} // namespace GameEngine

namespace RegisterWidgets
{
static auto s_reg_sceneViewRulerOverlay =
    GameEngine::UIRegistration::RegisterWithFactory<GameEngine::SceneViewRulerOverlay>(
        "SceneViewRulerOverlay",
        []() { return std::make_unique<GameEngine::SceneViewRulerOverlay>(); })
    .TagAlias("sceneviewruleroverlay");
}

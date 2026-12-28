#include "Rendering/ParticleRunRegroup.h"

#include <algorithm>
#include <cmath>

namespace GameEngine::Particles
{
namespace
{
// The whole screen in normalized device coordinates.
const Mathematics::Rect kWholeScreen = Mathematics::Rect::FromEdges(-1.0f, -1.0f, 1.0f, 1.0f);

// A row of a clip-space transform: clip = Dot(Axes, point) + Offset.
struct ClipRow
{
    Mathematics::Vector3 Axes;
    float Offset = 0.0f;

    float At(const Mathematics::Vector3& point) const { return Mathematics::Vector3::Dot(Axes, point) + Offset; }
    // How far the row moves over a sphere of `radius`: the radius times the length of the row's axes.
    float Reach(float radius) const { return radius * Axes.Length(); }
};

ClipRow RowOf(const Mathematics::Matrix4x4& matrix, int row)
{
    return {{matrix[0][row], matrix[1][row], matrix[2][row]}, matrix[3][row]};
}

// The range of clip / w over the box [clip - reach, clip + reach] x [lowW, highW], with lowW > 0. The ratio takes
// its extremes at the corners of the box.
void ProjectedRange(float clip, float reach, float lowW, float highW, float& low, float& high)
{
    low = std::min((clip - reach) / lowW, (clip - reach) / highW);
    high = std::max((clip + reach) / lowW, (clip + reach) / highW);
}

// True when the closed rectangles share a point. Rect::Overlaps is false for rectangles that only touch.
bool ShareAPoint(const Mathematics::Rect& a, const Mathematics::Rect& b)
{
    return a.X <= b.Right() && b.X <= a.Right() && a.Y <= b.Bottom() && b.Y <= a.Bottom();
}
} // namespace

Mathematics::Rect SphereScreenRect(const Mathematics::Matrix4x4& viewProj, const Mathematics::Vector3& center,
                                   float radius, const Mathematics::Vector2& margin)
{
    const ClipRow x = RowOf(viewProj, 0);
    const ClipRow y = RowOf(viewProj, 1);
    const ClipRow z = RowOf(viewProj, 2);
    const ClipRow w = RowOf(viewProj, 3);
    // Clip w - z is the distance to the near plane in reverse-Z.
    const ClipRow nearDistance{w.Axes - z.Axes, w.Offset - z.Offset};
    const float lowW = w.At(center) - w.Reach(radius);
    if (!(nearDistance.At(center) - nearDistance.Reach(radius) > 0.0f && lowW > 0.0f))
        return kWholeScreen;
    const float highW = w.At(center) + w.Reach(radius);
    float left = 0.0f, right = 0.0f, bottom = 0.0f, top = 0.0f;
    ProjectedRange(x.At(center), x.Reach(radius), lowW, highW, left, right);
    ProjectedRange(y.At(center), y.Reach(radius), lowW, highW, bottom, top);
    const Mathematics::Rect rect =
        Mathematics::Rect::FromEdges(left - margin.x, bottom - margin.y, right + margin.x, top + margin.y);
    if (!(std::isfinite(rect.X) && std::isfinite(rect.Y) && std::isfinite(rect.Right()) && std::isfinite(rect.Bottom())))
        return kWholeScreen;
    return rect;
}

void ParticleRunRegroup::Build(std::span<const ParticleRunKey> keys, RectOf rectOf)
{
    const auto count = static_cast<uint32>(keys.size());
    m_NewestKeyDraw.Clear();
    m_DrawOfRecord.resize(count);
    m_FirstRecordOfDraw.clear();
    m_Draws.clear();
    m_Lookups = 0;
    if (++m_Build == 0u)
    {
        std::fill(m_RectBuild.begin(), m_RectBuild.end(), 0u);
        m_Build = 1u;
    }
    m_Rects.resize(count);
    m_RectBuild.resize(count, 0u);
    for (uint32 record = 0; record < count; ++record)
    {
        const NewestDraw newest = NewestDrawOf(keys, record);
        uint32 draw = newest.Draw;
        if (draw == kNoDraw || SharesAPointWithALaterDraw(record, draw, rectOf))
            draw = StartDraw(keys, record, newest.MapEntry);
        ++m_Draws[draw].Count;
        m_DrawOfRecord[record] = draw;
    }
    // Place the records draw by draw; each draw keeps its records in sorted order.
    uint32 first = 0;
    for (Draw& draw : m_Draws)
    {
        draw.First = first;
        first += draw.Count;
        draw.Count = 0;
    }
    m_Order.resize(count);
    for (uint32 record = 0; record < count; ++record)
    {
        Draw& draw = m_Draws[m_DrawOfRecord[record]];
        m_Order[draw.First + draw.Count++] = record;
    }
}

// The newest draw of the key of `record`, or kNoDraw. A record of the key of the record before it gets the draw of
// that record, and a record of the key of the last draw gets the last draw: neither looks its key up.
ParticleRunRegroup::NewestDraw ParticleRunRegroup::NewestDrawOf(std::span<const ParticleRunKey> keys, uint32 record)
{
    if (m_Draws.empty())
        return {};
    if (keys[record] == keys[record - 1u])
        return {.Draw = m_DrawOfRecord[record - 1u]};
    const auto lastDraw = static_cast<uint32>(m_Draws.size()) - 1u;
    if (keys[record] == keys[m_FirstRecordOfDraw[lastDraw]])
        return {.Draw = lastDraw};
    ++m_Lookups;
    uint32& entry = m_NewestKeyDraw.GetOrInsert(keys[record]);
    if (entry != 0u)
        return {.Draw = entry - 1u, .MapEntry = &entry};
    // The first draw writes no entry, so a key with no entry is new or has only the first draw.
    return {.Draw = keys[record] == keys[0] ? 0u : kNoDraw, .MapEntry = &entry};
}

// Starts a draw at `record` and returns it. A draw after the first writes itself into the key map entry of its key:
// `mapEntry` when the record looked its key up, else one more map operation.
uint32 ParticleRunRegroup::StartDraw(std::span<const ParticleRunKey> keys, uint32 record, uint32* mapEntry)
{
    const auto draw = static_cast<uint32>(m_Draws.size());
    if (draw != 0u)
    {
        if (!mapEntry)
        {
            ++m_Lookups;
            mapEntry = &m_NewestKeyDraw.GetOrInsert(keys[record]);
        }
        *mapEntry = draw + 1u;
    }
    m_Draws.push_back({});
    m_FirstRecordOfDraw.push_back(record);
    return draw;
}

// True when the rectangle of `record` shares a point with a record of a draw after `draw`, or when more than
// kMostPassedRecords records lie between the start of the next draw and `record`.
bool ParticleRunRegroup::SharesAPointWithALaterDraw(uint32 record, uint32 draw, RectOf rectOf)
{
    const uint32 nextDraw = draw + 1u;
    if (nextDraw == m_Draws.size())
        return false;
    const uint32 first = m_FirstRecordOfDraw[nextDraw];
    if (record - first > kMostPassedRecords)
        return true;
    for (uint32 passed = first; passed < record; ++passed)
        if (m_DrawOfRecord[passed] > draw && ShareAPoint(RectOfRecord(passed, rectOf), RectOfRecord(record, rectOf)))
            return true;
    return false;
}

// The screen rectangle of `record`, built on the first read in this Build.
const Mathematics::Rect& ParticleRunRegroup::RectOfRecord(uint32 record, RectOf rectOf)
{
    if (m_RectBuild[record] != m_Build)
    {
        m_Rects[record] = rectOf(record);
        m_RectBuild[record] = m_Build;
        ++m_Lookups;
    }
    return m_Rects[record];
}

} // namespace GameEngine::Particles

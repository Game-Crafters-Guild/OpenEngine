#pragma once

#include "Mathematics/Matrix4x4.h"
#include "Mathematics/Rect.h"
#include "Mathematics/Vector2.h"
#include "Mathematics/Vector3.h"
#include "Types/FlatMap.h"
#include "Types/FunctionRef.h"
#include "Types/Types.h"

#include <compare>
#include <span>
#include <vector>

namespace GameEngine::Particles
{

/// The rectangle in normalized device coordinates that holds every pixel the sphere at `center` with `radius` can
/// cover through `viewProj`, grown by `margin` (NDC units on each axis). A sphere that reaches the near plane covers
/// the whole screen. Reverse-Z: the near plane is clip z = w. The rectangle can extend past the screen.
Mathematics::Rect SphereScreenRect(const Mathematics::Matrix4x4& viewProj, const Mathematics::Vector3& center,
                                   float radius, const Mathematics::Vector2& margin);

/// What a sorted record must share with the other records of an instanced draw: its mesh and its draw class.
struct ParticleRunKey
{
    uint64 Mesh = 0;
    uint64 Class = 0;

    auto operator<=>(const ParticleRunKey&) const = default;
};

/// Groups the sorted records of a view into instanced draws with the same picture: a record joins the newest draw of
/// its key when its screen rectangle shares no point with a record of a later draw, and passes at most
/// kMostPassedRecords records to find out. Records that share a point keep their sorted order.
class ParticleRunRegroup
{
  public:
    /// The most sorted records that a record passes to join an older draw.
    static constexpr uint32 kMostPassedRecords = 64;

    /// One instanced draw: the records at [First, First + Count) of Order().
    struct Draw
    {
        uint32 First = 0;
        uint32 Count = 0;
    };

    /// The screen rectangle of the record at a sorted position.
    using RectOf = FunctionRef<Mathematics::Rect(uint32 sortedPosition)>;

    /// Groups the records into draws. `keys` holds one entry per record, in sorted order. Build calls `rectOf` only
    /// for the records that a pass to an older draw reads, at most once for each record.
    void Build(std::span<const ParticleRunKey> keys, RectOf rectOf);

    /// The sorted positions of the records in draw order: the records of each draw follow each other, in sorted order.
    std::span<const uint32> Order() const { return m_Order; }

    /// The draws in the order they draw.
    std::span<const Draw> Draws() const { return m_Draws; }

    /// The key map lookups and the screen rectangles that the last Build made: at most one of each for a record.
    uint32 Lookups() const { return m_Lookups; }

  private:
    // The value of NewestDrawOf for a key with no draw.
    static constexpr uint32 kNoDraw = ~0u;

    // The newest draw of a record's key, and the key map entry of the key when the record looked it up. The entry
    // stays valid until the next key map operation.
    struct NewestDraw
    {
        uint32 Draw = kNoDraw;
        uint32* MapEntry = nullptr;
    };

    NewestDraw NewestDrawOf(std::span<const ParticleRunKey> keys, uint32 record);
    uint32 StartDraw(std::span<const ParticleRunKey> keys, uint32 record, uint32* mapEntry);
    bool SharesAPointWithALaterDraw(uint32 record, uint32 draw, RectOf rectOf);
    const Mathematics::Rect& RectOfRecord(uint32 record, RectOf rectOf);

    // The newest draw + 1 of each key with a draw after the first draw. 0 or no entry: no draw, or only the first.
    FlatMap<ParticleRunKey, uint32> m_NewestKeyDraw;
    std::vector<uint32> m_DrawOfRecord;
    // The sorted position of the record that started each draw.
    std::vector<uint32> m_FirstRecordOfDraw;
    std::vector<uint32> m_Order;
    std::vector<Draw> m_Draws;
    // The screen rectangle of each record: valid for this Build where m_RectBuild holds m_Build.
    std::vector<Mathematics::Rect> m_Rects;
    std::vector<uint32> m_RectBuild;
    uint32 m_Build = 0;
    uint32 m_Lookups = 0;
};

} // namespace GameEngine::Particles

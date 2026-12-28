#pragma once

#include "ShapeParts.h"
#include "UI/SlotAllocator.h"
#include "Mathematics/Matrix3x3.h"
#include "Mathematics/Rect.h"
#include "Mathematics/Vector2.h"
#include "Mathematics/Vector4.h"
#include "Types/FlatMap.h"
#include "Types/FlatSet.h"

#include "../BorderPaint.h"

#include <array>
#include <cstdint>
#include <span>
#include <utility>
#include <vector>

namespace GameEngine
{
class UIElement;
}

namespace GameEngine::UI
{

struct UIPrimitive;

// Paints joined shapes (`shape-group`, `shape-join`, `shape-part`): finds the parts of a group,
// writes their records into the shape part store that the UI pass binds at binding 4, and logs each
// authoring mistake once for each element, with the fix. UI thread only.
class ShapeGroupPainter
{
  public:
    // The Rects of one joined shape: the ring color's Rect and one for each side in another color.
    static constexpr size_t kMaxRingVariants = 5;

    // The mistakes of an author that a joined shape reports, once each for each element.
    enum class Mistake : uint8_t
    {
        PartGap,
        TooManyParts,
        TooManyPoints,
        ClipBetween,
        OwnBorderColor,
        NoAddingPart,
        PatternOnParts,
        GroupAndPart,
        SideColors,
        UnpaintedGroup,
        PartOpacity,
    };

    // The group's own Rect in physical px: its snapped border box, its corner semi-axes (TL, TR, BR,
    // BL), and its border sides (left, top, right, bottom): snapped widths and packed RGBA8 colors.
    struct GroupBox
    {
        Mathematics::Rect Box{};
        Mathematics::Vector4 RadiiX{};
        Mathematics::Vector4 RadiiY{};
        Mathematics::Vector4 SideWidths{};
        std::array<uint32_t, 4> SideColors{};
        float ContentScale = 1.0f;
        // A dotted or dashed border: the group's own box has no ring, its parts have a solid one.
        bool PatternedBorder = false;
    };

    // One Rect of the joined shape and the ring it paints on each side of the group's box (left,
    // top, right, bottom; physical px). A part on a side takes that side's ring, as an arrow did.
    struct RingVariant
    {
        Mathematics::Vector4 Ring{};
    };

    // What the joined Rects need besides their records.
    struct JoinedShape
    {
        // How far the shape reaches past each side of the group's box: left, top, right, bottom.
        Mathematics::Vector4 Reach{};
        // The spans of the group's sides that a dotted or dashed pattern leaves out.
        std::span<const BorderGap> PatternGaps;
        // The TextureIndex of each variant's Rect: its first part slot and its part count.
        std::array<uint32_t, kMaxRingVariants> TextureIndex{};
        // The side (0 left, 1 top, 2 right, 3 bottom) of the first adding part: a dotted or dashed
        // group's parts take its color.
        uint32_t FirstPartSide = 1;
    };

    // The store starts with one empty slot, so the binding is never empty.
    ShapeGroupPainter() : m_Records(1) {}

    // The element whose shape `part` joins: its nearest ancestor with `shape-group`, else its parent.
    static UIElement* FindGroup(const UIElement& part);

    // True when `element` paints a joined shape: it has `shape-group`, or a child joins it.
    static bool PaintsJoinedShape(const UIElement& element);

    // Physical px: the bounds of what the joined shape of `group` paints before its shadow and glow, its
    // snapped box and every adding part with the anti-aliased edge. Reads the layout and the style only, so
    // the own-rect cull asks it before CollectParts runs.
    static Mathematics::Rect JoinedBounds(const UIElement& group, float contentScale);

    // Finds the parts of `group` in tree order and marks on each whether it joined. A part that
    // cannot join paints as its own box, and its mistake is logged once. When the group paints
    // nothing (`groupPaints` false), its parts join all the same, so they show nothing, and that
    // mistake is logged once.
    void CollectParts(UIElement& group, bool groupPaints);

    // Joins the parts that CollectParts found to `box`, the group's Rect, whose solid border ring
    // AddBorderRing has added in `ringColor`. A dotted or dashed border (`patterned`) rings only the
    // parts. Fills `bands` for the side bands in other colors (AppendBorderSidesInOtherColors). False,
    // with `box` untouched, when no part joined: the group paints as an ordinary box.
    bool JoinRect(UIElement& group, UIPrimitive& box, const SolidBorderSides& border, uint32_t ringColor,
                  bool patterned, float contentScale, JoinedBands& bands);

    // Frees the records `group` owns.
    void FreeRecords(UIElement& group);

    // The store the UI pass uploads: every slot up to the allocator's high-water mark, at least one.
    const std::vector<ShapePartRecord>& Records() const { return m_Records; }
    size_t SlotCount() const;
    uint64_t Version() const { return m_Version; }

    // True the first time it is called for (`element`, `mistake`): the caller then logs the mistake.
    bool MarkWarned(const UIElement& element, Mistake mistake);

  private:
    // One joined part, placed in the group's paint space.
    struct PlacedPart
    {
        UIElement* Element = nullptr;
        ShapePartOperation Operation = ShapePartOperation::Add;
        ShapePartRecord Record{};
        // From part space (centered on Center) to the group's paint space.
        Mathematics::Matrix3x3 GroupFromPart = Mathematics::Matrix3x3::Identity();
        Mathematics::Vector2 Center{};
        // A polygon's corners in part space, in the order whose inside lies on the left of each edge.
        std::array<Mathematics::Vector2, kMaxShapePartPoints> Corners{};
        uint32_t CornerCount = 0;
        // The part's outer contour's bounds in the group's paint space, physical px.
        Mathematics::Rect Bounds{};
        // The side of the group's box the part lies beyond (0 left, 1 top, 2 right, 3 bottom).
        uint32_t FacingSide = 1;
        // The width of the part's own border, physical px; 0 when it sets none.
        float OwnRing = 0.0f;
        // The edges on another adding part (box: the sides L, T, R, B; polygon: edge i).
        uint32_t JoinedEdges = 0;
        // How far the outer contour of each joined edge runs into the parts it lies on, group px.
        std::array<float, kMaxShapePartPoints> JoinedRun{};
        // An edge that is not joined faces into another adding part along some of its length: the two
        // parts only touch there, and the shader blends them by one pixel.
        bool TouchesAlongPartOfAnEdge = false;
    };

    // One edge of a part in part space, with its unit outward normal.
    struct PartEdge
    {
        Mathematics::Vector2 Start{};
        Mathematics::Vector2 End{};
        Mathematics::Vector2 Outward{};
    };

    bool WriteRecords(UIElement& group, const GroupBox& geometry, std::span<const RingVariant> variants,
                      JoinedShape& out);
    bool PlacePart(const UIElement& group, const GroupBox& geometry, UIElement& element, PlacedPart& out);
    // True when the group-space point `p` lies `least` px or more inside an adding part other than
    // `self`; a negative `least` lets it lie that far outside.
    bool AnotherAddHolds(size_t self, Mathematics::Vector2 p, float least) const;
    // True when the part-space edge from `a` to `b` of part `self` lies on or inside other adding parts
    // along its whole length, read at points one tolerance apart.
    bool EdgeOnAnotherAdd(size_t self, Mathematics::Vector2 a, Mathematics::Vector2 b) const;
    // True when the points just outside `edge` of part `self` lie inside another adding part anywhere
    // along the edge.
    bool EdgeFacesAnotherAdd(size_t self, const PartEdge& edge) const;
    // True when `edge` of part `self`, moved `depth` group px out, lies inside other adding parts.
    bool RunFits(size_t self, uint32_t edge, float depth) const;
    // The deepest run, up to `depthCap` group px, that joined `edge` of part `self` fits.
    float DeepestRun(size_t self, uint32_t edge, float depthCap) const;
    // True when the corner where `edge` of part `self` meets the next edge, moved by both their runs,
    // lies inside other adding parts.
    bool CornerHolds(size_t self, uint32_t edge) const;
    static uint32_t EdgeCount(const PlacedPart& part);
    static PartEdge EdgeOf(const PlacedPart& part, uint32_t edge);
    void MarkJoinedEdges();
    // Runs each joined edge as deep as `depthCap` group px into the parts it lies on, as far as they hold it.
    void MeasureJoinedRuns(float depthCap);
    void FillPatternGaps(const GroupBox& geometry);
    void WarnAboutPlacement(const UIElement& group, const GroupBox& geometry);
    // The records of `part` for `variant`, with the ring and the joined edges applied.
    void WriteVariant(const PlacedPart& part, const RingVariant& variant, bool groupBox, bool patterned,
                      float runPastPx, uint32_t pointSlot, uint32_t slot);
    uint32_t AllocateRange(UIElement& group, uint16_t slots);

    std::vector<UIElement*> m_Parts;
    std::vector<PlacedPart> m_Placed;
    std::vector<BorderGap> m_Gaps;

    std::vector<ShapePartRecord> m_Records;
    SlotAllocator m_Allocator;
    // The range each group owns: its first slot and its capacity.
    FlatMap<const UIElement*, std::pair<uint32_t, uint16_t>> m_Ranges;
    uint64_t m_Version = 1;
    FlatSet<uint64_t> m_Warned;
};

} // namespace GameEngine::UI

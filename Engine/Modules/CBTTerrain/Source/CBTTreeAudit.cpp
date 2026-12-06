#include "CBTTerrain/CBTTreeAudit.h"

#include "CBTTerrain/CBTDeepDecode.h"
#include "CBTTerrain/CBTInstance.h"
#include "CBTTerrain/CBTSphereRoots.h"
#include "Mathematics/Matrix4x4.h"
#include "Mathematics/Vector2.h"
#include "Mathematics/Vector3.h"
#include "Mathematics/Vector3Int.h"
#include "Mathematics/Vector4.h"
#include "Mathematics/WorldPosition.h"
#include "Rendering/Common/Frustum.h"
#include "Types/Fnv1a.h"
#include "Types/Types.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <limits>
#include <tuple>
#include <type_traits>
#include <utility>

#include <ankerl/unordered_dense.h>

namespace GameEngine::CBTTerrain
{

namespace
{
constexpr uint32_t kHeapWordsPerSlot = 2u;
constexpr uint32_t kNeighborWordsPerSlot = sizeof(CBTNeighbors) / 4u;
constexpr uint32_t kBisectorWordsPerSlot = sizeof(CBTBisectorData) / 4u;
constexpr uint32_t kVertexWordsPerSlot = sizeof(CBTVertexData) / 4u;
constexpr size_t kSampleBadLimit = 16u;
// WalkBary is exact to this many subdivisions (Scale < 2^63); a deeper leaf is corrupt on every
// arm (the GPU decode caps lower still) and is counted malformed rather than decoded.
constexpr uint32_t kAuditMaxSubdiv = 52u;
// A cached corner UV within this of the decode is the same dyadic point: the finest live facet
// edge at kMaxDecodeSubdiv is 2^-20 in UV, four decades above this.
constexpr float kCornerUvTolerance = 2.5e-7f;
// Planar coordinates in [0, 2^31] fit in uint32_t per axis (64 bits per 2D point).
constexpr uint32_t kPackedPlanarMaxSubdiv = 31u;
// Shifted spherical coordinates in [0, 2^20] fit in 21 bits per axis (63 bits per 3D point).
constexpr uint32_t kPackedSphereMaxSubdiv = 19u;
constexpr uint32_t kPackedSphereAxisBits = 21u;
constexpr uint32_t kPackedPlanarAxisBits = 32u;
// Counts saturate at 3 so any edge owned by 3 or more leaves stays non-conforming.
constexpr uint8_t kSaturatedEdgeCount = 3u;
constexpr uint32_t kHeapIdTopBit = 63u;
constexpr size_t kEdgeReserveSlack = 16u;
// Large trees partition edges into 256 buckets so one reused FastHashMap stays cache-resident.
constexpr uint32_t kEdgeBucketBits = 8u;
constexpr size_t kEdgeBucketCount = size_t{1} << kEdgeBucketBits;
constexpr size_t kBucketedEdgeLeafThreshold = 8192u;
constexpr uint32_t kBitsPerUint64 = 64u;
// The start value of the tree signature. It is not the FNV-1a offset basis.
constexpr uint64_t kTreeSignatureSeed = 1469598103934665603ull;

uint32_t HeapDepth(uint64_t heapId)
{
    return heapId <= 1u ? 0u : static_cast<uint32_t>(std::bit_width(heapId) - 1u);
}

using PackedEdgeKey = std::pair<uint64_t, uint64_t>;
using PackedEdgeCountMap = FastHashMap<PackedEdgeKey, uint8_t, ankerl::unordered_dense::hash<PackedEdgeKey>>;
using WidePoint = std::tuple<int64_t, int64_t, int64_t>;
using WideEdgeKey = std::pair<WidePoint, WidePoint>;
using WideEdgeCountMap = FastHashMap<WideEdgeKey, uint8_t, ankerl::unordered_dense::hash<WideEdgeKey>>;

struct PlanarLeafCorners
{
    int64_t U[3];
    int64_t V[3];
};

struct AlignedHeapLeaf
{
    uint64_t Aligned = 0u;
    uint32_t Depth = 0u;

    bool operator<(const AlignedHeapLeaf& other) const
    {
        return Aligned != other.Aligned ? Aligned < other.Aligned : Depth < other.Depth;
    }
};

struct LeafAddress
{
    uint32_t Depth = 0u;
    uint32_t NumSubdiv = 0u;
    uint32_t RootIndex = 0u;
};

bool DecodeLeafAddress(uint64_t heapId, uint32_t baseDepth, uint32_t rootCount, LeafAddress& out)
{
    out.Depth = HeapDepth(heapId);
    if (out.Depth < baseDepth)
        return false;
    out.NumSubdiv = out.Depth - baseDepth;
    if (out.NumSubdiv > kAuditMaxSubdiv)
        return false;
    out.RootIndex = static_cast<uint32_t>(heapId >> out.NumSubdiv) - (1u << baseDepth);
    return out.RootIndex < rootCount;
}

const int64_t* CornerWeights(const DeepDecode::Bary& bary, uint32_t corner)
{
    return corner == 0u ? bary.B0 : corner == 1u ? bary.B1 : bary.B2;
}

// Planar root 0 has corners {(1,0),(0,0),(0,1)}; root 1 has {(0,1),(1,1),(1,0)}.
PlanarLeafCorners DecodePlanarCorners(const DeepDecode::Bary& weights, uint32_t rootIndex)
{
    if ((rootIndex & 1u) == 0u)
    {
        return {
            {weights.B0[0], weights.B1[0], weights.B2[0]},
            {weights.B0[2], weights.B1[2], weights.B2[2]},
        };
    }
    return {
        {weights.B0[1] + weights.B0[2], weights.B1[1] + weights.B1[2], weights.B2[1] + weights.B2[2]},
        {weights.B0[0] + weights.B0[1], weights.B1[0] + weights.B1[1], weights.B2[0] + weights.B2[1]},
    };
}

uint64_t PackPlanarPoint(int64_t coordU, int64_t coordV)
{
    return (static_cast<uint64_t>(coordU) << kPackedPlanarAxisBits) | static_cast<uint64_t>(coordV);
}

uint64_t PackSphereCorner(const DeepDecode::Bary& weights, const CBTSphereRoot& root, uint32_t corner, uint32_t shift,
                          int64_t extent)
{
    const int64_t* bary = CornerWeights(weights, corner);
    const uint64_t coordX = static_cast<uint64_t>(
        ((bary[0] * root.V0.x + bary[1] * root.V1.x + bary[2] * root.V2.x) << shift) + extent);
    const uint64_t coordY = static_cast<uint64_t>(
        ((bary[0] * root.V0.y + bary[1] * root.V1.y + bary[2] * root.V2.y) << shift) + extent);
    const uint64_t coordZ = static_cast<uint64_t>(
        ((bary[0] * root.V0.z + bary[1] * root.V1.z + bary[2] * root.V2.z) << shift) + extent);
    return (coordX << (kPackedSphereAxisBits * 2u)) | (coordY << kPackedSphereAxisBits) | coordZ;
}

WidePoint WideSphereCornerPoint(const DeepDecode::Bary& weights, const CBTSphereRoot& root, uint32_t corner,
                                uint32_t shift)
{
    const int64_t* bary = CornerWeights(weights, corner);
    return {
        (bary[0] * root.V0.x + bary[1] * root.V1.x + bary[2] * root.V2.x) << shift,
        (bary[0] * root.V0.y + bary[1] * root.V1.y + bary[2] * root.V2.y) << shift,
        (bary[0] * root.V0.z + bary[1] * root.V1.z + bary[2] * root.V2.z) << shift,
    };
}

PackedEdgeKey MakePackedEdge(uint64_t pointA, uint64_t pointB)
{
    return (pointB < pointA) ? PackedEdgeKey{pointB, pointA} : PackedEdgeKey{pointA, pointB};
}

// Independent of ankerl::unordered_dense::hash so keys in one bucket do not share high map-index bits and cluster.
size_t PackedEdgeBucketIndex(const PackedEdgeKey& edge)
{
    const uint64_t mixed = Hashing::SplitMix64(Hashing::HashCombine(edge.first, edge.second));
    return static_cast<size_t>(mixed >> (kBitsPerUint64 - kEdgeBucketBits));
}

void RecordPackedEdge(PackedEdgeCountMap& edgeCounts, uint64_t pointA, uint64_t pointB)
{
    uint8_t& edgeCount = edgeCounts[MakePackedEdge(pointA, pointB)];
    if (edgeCount < kSaturatedEdgeCount)
        ++edgeCount;
}

void PushBucketedPackedEdge(std::array<std::vector<PackedEdgeKey>, kEdgeBucketCount>& buckets, uint64_t pointA,
                            uint64_t pointB)
{
    const PackedEdgeKey key = MakePackedEdge(pointA, pointB);
    buckets[PackedEdgeBucketIndex(key)].push_back(key);
}

void RecordWideEdge(WideEdgeCountMap& edgeCounts, const WidePoint& pointA, const WidePoint& pointB)
{
    const WideEdgeKey key = (pointB < pointA) ? WideEdgeKey{pointB, pointA} : WideEdgeKey{pointA, pointB};
    uint8_t& edgeCount = edgeCounts[key];
    if (edgeCount < kSaturatedEdgeCount)
        ++edgeCount;
}

// A planar edge on the terrain boundary has both endpoints on one side of the unit square.
bool IsPackedPlanarBoundaryEdge(const PackedEdgeKey& edge, uint32_t extent)
{
    const uint32_t firstU = static_cast<uint32_t>(edge.first >> kPackedPlanarAxisBits);
    const uint32_t firstV = static_cast<uint32_t>(edge.first);
    const uint32_t secondU = static_cast<uint32_t>(edge.second >> kPackedPlanarAxisBits);
    const uint32_t secondV = static_cast<uint32_t>(edge.second);
    return (firstU == 0u && secondU == 0u) || (firstU == extent && secondU == extent) ||
           (firstV == 0u && secondV == 0u) || (firstV == extent && secondV == extent);
}

bool IsWideBoundaryEdge(const WideEdgeKey& edge, uint32_t domainMode, int64_t extent)
{
    if (domainMode == kDomainSpherical)
        return false;
    const int64_t firstU = std::get<0>(edge.first);
    const int64_t firstV = std::get<1>(edge.first);
    const int64_t secondU = std::get<0>(edge.second);
    const int64_t secondV = std::get<1>(edge.second);
    return (firstU == 0 && secondU == 0) || (firstU == extent && secondU == extent) ||
           (firstV == 0 && secondV == 0) || (firstV == extent && secondV == extent);
}

uint32_t CountNonConformingPackedEdges(const PackedEdgeCountMap& edgeCounts, uint32_t domainMode, uint32_t planarExtent)
{
    uint32_t nonConforming = 0u;
    if (domainMode == kDomainPlanar)
    {
        for (const auto& [edge, edgeCount] : edgeCounts)
        {
            const uint8_t expected = IsPackedPlanarBoundaryEdge(edge, planarExtent) ? 1u : 2u;
            if (edgeCount != expected)
                ++nonConforming;
        }
        return nonConforming;
    }
    for (const auto& [edge, edgeCount] : edgeCounts)
    {
        if (edgeCount != 2u)
            ++nonConforming;
    }
    return nonConforming;
}

void SampleBad(CBTTreeAuditResult& result, uint64_t heapId)
{
    if (result.SampleBadHeapIds.size() < kSampleBadLimit)
        result.SampleBadHeapIds.push_back(heapId);
}

// Kernel_VertexEval's planar corner UV: exact integer numerator scaled by the power-of-two reciprocal.
bool HasStalePlanarCornerUv(const PlanarLeafCorners& corners, int64_t scale, const CBTVertexData& vertex)
{
    const float invScale = 1.0f / static_cast<float>(scale);
    return std::fabs(vertex.Corner0[3] - static_cast<float>(corners.U[0]) * invScale) > kCornerUvTolerance ||
           std::fabs(vertex.Meta[0] - static_cast<float>(corners.V[0]) * invScale) > kCornerUvTolerance ||
           std::fabs(vertex.Corner1[3] - static_cast<float>(corners.U[1]) * invScale) > kCornerUvTolerance ||
           std::fabs(vertex.Meta[1] - static_cast<float>(corners.V[1]) * invScale) > kCornerUvTolerance ||
           std::fabs(vertex.Corner2[3] - static_cast<float>(corners.U[2]) * invScale) > kCornerUvTolerance ||
           std::fabs(vertex.Meta[2] - static_cast<float>(corners.V[2]) * invScale) > kCornerUvTolerance;
}

bool IsLive(const CBTTreeSnapshot& s, uint32_t slot)
{
    return slot < s.PoolSize && s.HeapIds[slot] != kFreeSlotHeapID;
}

bool RecordPointsAt(const CBTNeighbors& n, uint32_t slot)
{
    return n.Neighbor0 == slot || n.Neighbor1 == slot || n.Twin == slot;
}

uint32_t NeighborAt(const CBTNeighbors& n, uint32_t i)
{
    return i == 0u ? n.Neighbor0 : i == 1u ? n.Neighbor1 : n.Twin;
}

// Kernel_Validate's reciprocity rule on one record: any live neighbour must point back, and a
// same-depth twin must point back through ITS twin link (equal-depth twins share their split
// edge). Planar-boundary links (INVALID) and free targets are unverifiable by design.
bool LinksReciprocal(const CBTTreeSnapshot& s, uint32_t slot, uint32_t myDepth)
{
    const CBTNeighbors& n = s.Neighbors[slot];
    for (uint32_t i = 0; i < 3u; ++i)
    {
        const uint32_t nb = NeighborAt(n, i);
        if (nb == kInvalidPointer || !IsLive(s, nb))
            continue;
        const CBTNeighbors& nn = s.Neighbors[nb];
        if (!RecordPointsAt(nn, slot))
            return false;
        if (i == 2u && HeapDepth(s.HeapIds[nb]) == myDepth && nn.Twin != slot)
            return false;
    }
    return true;
}

// IndicesX[0..count) must be exactly the live slots satisfying `member`, each once.
uint32_t AuditStream(const CBTTreeSnapshot& s, const std::vector<uint32_t>& stream, uint32_t count,
                     uint32_t expectedCount, std::vector<uint8_t>& visited,
                     bool (*member)(const CBTTreeSnapshot&, uint32_t))
{
    uint32_t errors = 0;
    std::fill(visited.begin(), visited.end(), uint8_t{0});
    if (count != expectedCount || stream.size() < count)
        ++errors;
    const uint32_t n = std::min<uint32_t>(count, static_cast<uint32_t>(stream.size()));
    for (uint32_t i = 0; i < n; ++i)
    {
        const uint32_t slot = stream[i];
        if (!member(s, slot) || visited[slot] != 0u)
        {
            ++errors;
            continue;
        }
        visited[slot] = 1u;
    }
    return errors;
}

bool LiveMember(const CBTTreeSnapshot& s, uint32_t slot)
{
    return IsLive(s, slot);
}

bool VisibleMember(const CBTTreeSnapshot& s, uint32_t slot)
{
    return IsLive(s, slot) && (s.Bisectors[slot].Flags & kFlagVisible) != 0u;
}

template <typename T>
void UnpackRecords(const std::vector<uint32_t>& words, uint32_t wordsPerSlot, uint32_t poolSize,
                   std::vector<T>& out)
{
    static_assert(std::is_trivially_copyable_v<T>);
    out.resize(poolSize);
    const size_t available = words.size() / wordsPerSlot;
    const size_t n = std::min<size_t>(available, poolSize);
    for (size_t i = 0; i < n; ++i)
    {
        std::array<uint32_t, sizeof(T) / sizeof(uint32_t)> recordWords;
        std::copy_n(&words[i * wordsPerSlot], recordWords.size(), recordWords.data());
        out[i] = std::bit_cast<T>(recordWords);
    }
}
// Corner k of the corner cache relative to the render origin sector `origin`, in meters: a world position,
// or a sector and a sector-local offset when the slot carries the deep tag.
Mathematics::Vector3 CornerFromOrigin(const CBTVertexData& v, uint32_t k, const Mathematics::Vector3Int& origin)
{
    const Mathematics::Vector3 local = k == 0u   ? Mathematics::Vector3(v.Corner0[0], v.Corner0[1], v.Corner0[2])
                                       : k == 1u ? Mathematics::Vector3(v.Corner1[0], v.Corner1[1], v.Corner1[2])
                                                 : Mathematics::Vector3(v.Corner2[0], v.Corner2[1], v.Corner2[2]);
    const uint32_t sectorXY = k == 0u ? v.Sector0[0] : k == 1u ? v.Sector1[0] : v.Sector2[0];
    const uint32_t sectorZ = k == 0u ? v.Sector0[1] : k == 1u ? v.Sector1[1] : v.Sector2[1];
    const Mathematics::Vector3Int sector =
        v.DeepTag[0] == 0u ? Mathematics::Vector3Int()
                           : Mathematics::Vector3Int(UnpackSectorLo(sectorXY), UnpackSectorHi(sectorXY), UnpackSectorLo(sectorZ));
    const float size = static_cast<float>(Mathematics::kWorldSectorSize);
    const Mathematics::Vector3 sectorOffset(static_cast<float>(sector.x - origin.x) * size,
                                            static_cast<float>(sector.y - origin.y) * size,
                                            static_cast<float>(sector.z - origin.z) * size);
    return local + sectorOffset;
}

// CBT_TriangleInFrustum's rule on the planes of Rendering::ExtractFrustumPlanes: culled only when the three
// corners are all outside one plane. Classify takes the same planes (FrustumPlanesFromViewProjection), not normalized.
bool CornersInFrustum(const std::array<Mathematics::Vector4, 6>& planes, const Mathematics::Vector3& c0,
                      const Mathematics::Vector3& c1, const Mathematics::Vector3& c2)
{
    for (const Mathematics::Vector4& plane : planes)
    {
        const Mathematics::Vector3 normal(plane.x, plane.y, plane.z);
        const auto outside = [&normal, &plane](const Mathematics::Vector3& point)
        { return Mathematics::Vector3::Dot(normal, point) + plane.w < 0.0f; };
        if (outside(c0) && outside(c1) && outside(c2))
            return false;
    }
    return true;
}

// The point in viewport pixels; false at or behind the eye plane (clip w <= 1e-5, as CBT_ProjectPixels).
bool ProjectToPixels(const Mathematics::Matrix4x4& viewProjectionRel, const Mathematics::Vector3& point, float widthPx,
                     float heightPx, Mathematics::Vector2& outPixels)
{
    const Mathematics::Vector4 clip = viewProjectionRel.Transform(Mathematics::Vector4(point.x, point.y, point.z, 1.0f));
    if (clip.w <= 1e-5f)
        return false;
    outPixels = Mathematics::Vector2((clip.x / clip.w * 0.5f + 0.5f) * widthPx, (clip.y / clip.w * 0.5f + 0.5f) * heightPx);
    return true;
}

// Left-aligned binary heap intervals nest, so sorting by (Aligned, Depth) finds every live leaf with a live ancestor.
void AuditOverlappingLeaves(const CBTTreeSnapshot& snapshot, const std::vector<uint32_t>& liveSlots,
                            uint64_t liveDepthMask, CBTTreeAuditResult& result)
{
    if (std::popcount(liveDepthMask) <= 1)
        return;

    std::vector<AlignedHeapLeaf> alignedLeaves;
    alignedLeaves.reserve(liveSlots.size());
    for (uint32_t slot : liveSlots)
    {
        const uint64_t heapId = snapshot.HeapIds[slot];
        const uint32_t depth = HeapDepth(heapId);
        alignedLeaves.push_back(AlignedHeapLeaf{heapId << (kHeapIdTopBit - depth), depth});
    }
    std::sort(alignedLeaves.begin(), alignedLeaves.end());

    bool hasCover = false;
    uint64_t coverLast = 0u;
    uint32_t coverDepth = 0u;
    for (const AlignedHeapLeaf& entry : alignedLeaves)
    {
        if (hasCover && entry.Aligned <= coverLast)
        {
            if (entry.Depth > coverDepth)
            {
                ++result.OverlappingLeaves;
                SampleBad(result, entry.Aligned >> (kHeapIdTopBit - entry.Depth));
            }
            continue;
        }
        hasCover = true;
        coverLast = entry.Aligned | ((uint64_t(1) << (kHeapIdTopBit - entry.Depth)) - 1u);
        coverDepth = entry.Depth;
    }
}

void AuditLeafLinks(const CBTTreeSnapshot& snapshot, uint32_t slot, uint64_t heapId, uint32_t depth,
                    CBTTreeAuditResult& result)
{
    if (!LinksReciprocal(snapshot, slot, depth))
    {
        ++result.NonReciprocalLinks;
        SampleBad(result, heapId);
    }
}

struct DecodedLeaf
{
    DeepDecode::Bary Weights;
    PlanarLeafCorners PlanarCorners;
    uint32_t RootIndex = 0u;
    uint32_t Shift = 0u;
};

DecodedLeaf AuditLeafAndDecode(const CBTTreeSnapshot& snapshot, uint32_t slot, uint32_t commonSubdiv, uint64_t rootFull,
                               bool checkPlanarUvs, std::vector<uint64_t>& rootCoverage, CBTTreeAuditResult& result)
{
    const uint32_t rootBand = 1u << snapshot.BaseDepth;
    const uint64_t heapId = snapshot.HeapIds[slot];
    const uint32_t depth = HeapDepth(heapId);
    const uint32_t numSubdiv = depth - snapshot.BaseDepth;
    const uint32_t rootIndex = static_cast<uint32_t>(heapId >> numSubdiv) - rootBand;
    const DeepDecode::Bary weights = DeepDecode::WalkBary(heapId, snapshot.BaseDepth);

    uint64_t& cover = rootCoverage[rootIndex];
    if (cover <= rootFull)
        cover += uint64_t(1) << (commonSubdiv - numSubdiv);

    AuditLeafLinks(snapshot, slot, heapId, depth, result);

    DecodedLeaf decoded;
    decoded.Weights = weights;
    decoded.RootIndex = rootIndex;
    decoded.Shift = commonSubdiv - numSubdiv;
    if (snapshot.DomainMode == kDomainPlanar)
    {
        decoded.PlanarCorners = DecodePlanarCorners(weights, rootIndex);
        if (checkPlanarUvs && HasStalePlanarCornerUv(decoded.PlanarCorners, weights.Scale, snapshot.Vertices[slot]))
        {
            ++result.StaleCornerUVs;
            SampleBad(result, heapId);
        }
    }
    return decoded;
}

std::array<uint64_t, 3> PackLeafCorners(const DecodedLeaf& leaf, uint32_t domainMode,
                                        const std::array<CBTSphereRoot, kSphereRootCount>& sphereRoots,
                                        uint64_t rootFull)
{
    if (domainMode == kDomainPlanar)
    {
        return {
            PackPlanarPoint(leaf.PlanarCorners.U[0] << leaf.Shift, leaf.PlanarCorners.V[0] << leaf.Shift),
            PackPlanarPoint(leaf.PlanarCorners.U[1] << leaf.Shift, leaf.PlanarCorners.V[1] << leaf.Shift),
            PackPlanarPoint(leaf.PlanarCorners.U[2] << leaf.Shift, leaf.PlanarCorners.V[2] << leaf.Shift),
        };
    }

    const int64_t extent = static_cast<int64_t>(rootFull);
    const CBTSphereRoot& root = sphereRoots[leaf.RootIndex];
    return {
        PackSphereCorner(leaf.Weights, root, 0u, leaf.Shift, extent),
        PackSphereCorner(leaf.Weights, root, 1u, leaf.Shift, extent),
        PackSphereCorner(leaf.Weights, root, 2u, leaf.Shift, extent),
    };
}

uint32_t AuditPackedEdgesDirect(const CBTTreeSnapshot& snapshot, const std::vector<uint32_t>& liveSlots,
                                const std::array<CBTSphereRoot, kSphereRootCount>& sphereRoots, uint32_t commonSubdiv,
                                uint64_t rootFull, bool checkPlanarUvs, std::vector<uint64_t>& rootCoverage,
                                CBTTreeAuditResult& result)
{
    PackedEdgeCountMap edgeCounts;
    edgeCounts.reserve(liveSlots.size() * 3u / 2u + kEdgeReserveSlack);
    for (uint32_t slot : liveSlots)
    {
        const DecodedLeaf leaf =
            AuditLeafAndDecode(snapshot, slot, commonSubdiv, rootFull, checkPlanarUvs, rootCoverage, result);
        const std::array<uint64_t, 3> points = PackLeafCorners(leaf, snapshot.DomainMode, sphereRoots, rootFull);
        RecordPackedEdge(edgeCounts, points[0], points[1]);
        RecordPackedEdge(edgeCounts, points[1], points[2]);
        RecordPackedEdge(edgeCounts, points[2], points[0]);
    }
    return CountNonConformingPackedEdges(edgeCounts, snapshot.DomainMode, static_cast<uint32_t>(rootFull));
}

uint32_t AuditPackedEdgesBucketed(const CBTTreeSnapshot& snapshot, const std::vector<uint32_t>& liveSlots,
                                  const std::array<CBTSphereRoot, kSphereRootCount>& sphereRoots, uint32_t commonSubdiv,
                                  uint64_t rootFull, bool checkPlanarUvs, std::vector<uint64_t>& rootCoverage,
                                  CBTTreeAuditResult& result)
{
    std::array<std::vector<PackedEdgeKey>, kEdgeBucketCount> buckets;
    const size_t edgesPerBucketHint = (liveSlots.size() * 3u) / kEdgeBucketCount + kEdgeReserveSlack;
    for (std::vector<PackedEdgeKey>& bucket : buckets)
        bucket.reserve(edgesPerBucketHint);

    for (uint32_t slot : liveSlots)
    {
        const DecodedLeaf leaf =
            AuditLeafAndDecode(snapshot, slot, commonSubdiv, rootFull, checkPlanarUvs, rootCoverage, result);
        const std::array<uint64_t, 3> points = PackLeafCorners(leaf, snapshot.DomainMode, sphereRoots, rootFull);
        PushBucketedPackedEdge(buckets, points[0], points[1]);
        PushBucketedPackedEdge(buckets, points[1], points[2]);
        PushBucketedPackedEdge(buckets, points[2], points[0]);
    }

    PackedEdgeCountMap edgeCounts;
    edgeCounts.reserve(edgesPerBucketHint / 2u + kEdgeReserveSlack);
    const uint32_t planarExtent = static_cast<uint32_t>(rootFull);
    uint32_t nonConforming = 0u;
    for (const std::vector<PackedEdgeKey>& bucket : buckets)
    {
        edgeCounts.clear();
        for (const PackedEdgeKey& edge : bucket)
        {
            uint8_t& edgeCount = edgeCounts[edge];
            if (edgeCount < kSaturatedEdgeCount)
                ++edgeCount;
        }
        nonConforming += CountNonConformingPackedEdges(edgeCounts, snapshot.DomainMode, planarExtent);
    }
    return nonConforming;
}

uint32_t AuditPackedEdgesAndCaches(const CBTTreeSnapshot& snapshot, const std::vector<uint32_t>& liveSlots,
                                   const std::array<CBTSphereRoot, kSphereRootCount>& sphereRoots,
                                   uint32_t commonSubdiv, uint64_t rootFull, bool checkPlanarUvs,
                                   std::vector<uint64_t>& rootCoverage, CBTTreeAuditResult& result)
{
    if (liveSlots.size() >= kBucketedEdgeLeafThreshold)
    {
        return AuditPackedEdgesBucketed(snapshot, liveSlots, sphereRoots, commonSubdiv, rootFull, checkPlanarUvs,
                                        rootCoverage, result);
    }
    return AuditPackedEdgesDirect(snapshot, liveSlots, sphereRoots, commonSubdiv, rootFull, checkPlanarUvs,
                                  rootCoverage, result);
}

uint32_t AuditWideEdgesAndCaches(const CBTTreeSnapshot& snapshot, const std::vector<uint32_t>& liveSlots,
                                 const std::array<CBTSphereRoot, kSphereRootCount>& sphereRoots, uint32_t commonSubdiv,
                                 uint64_t rootFull, bool checkPlanarUvs, std::vector<uint64_t>& rootCoverage,
                                 CBTTreeAuditResult& result)
{
    WideEdgeCountMap edgeCounts;
    edgeCounts.reserve(liveSlots.size() * 3u / 2u + kEdgeReserveSlack);
    const int64_t extent = static_cast<int64_t>(rootFull);

    for (uint32_t slot : liveSlots)
    {
        const DecodedLeaf leaf =
            AuditLeafAndDecode(snapshot, slot, commonSubdiv, rootFull, checkPlanarUvs, rootCoverage, result);
        if (snapshot.DomainMode == kDomainPlanar)
        {
            const WidePoint point0{leaf.PlanarCorners.U[0] << leaf.Shift, leaf.PlanarCorners.V[0] << leaf.Shift,
                                   int64_t{0}};
            const WidePoint point1{leaf.PlanarCorners.U[1] << leaf.Shift, leaf.PlanarCorners.V[1] << leaf.Shift,
                                   int64_t{0}};
            const WidePoint point2{leaf.PlanarCorners.U[2] << leaf.Shift, leaf.PlanarCorners.V[2] << leaf.Shift,
                                   int64_t{0}};
            RecordWideEdge(edgeCounts, point0, point1);
            RecordWideEdge(edgeCounts, point1, point2);
            RecordWideEdge(edgeCounts, point2, point0);
        }
        else
        {
            const CBTSphereRoot& root = sphereRoots[leaf.RootIndex];
            const WidePoint point0 = WideSphereCornerPoint(leaf.Weights, root, 0u, leaf.Shift);
            const WidePoint point1 = WideSphereCornerPoint(leaf.Weights, root, 1u, leaf.Shift);
            const WidePoint point2 = WideSphereCornerPoint(leaf.Weights, root, 2u, leaf.Shift);
            RecordWideEdge(edgeCounts, point0, point1);
            RecordWideEdge(edgeCounts, point1, point2);
            RecordWideEdge(edgeCounts, point2, point0);
        }
    }

    uint32_t nonConforming = 0u;
    for (const auto& [edge, edgeCount] : edgeCounts)
    {
        const uint8_t expected = IsWideBoundaryEdge(edge, snapshot.DomainMode, extent) ? 1u : 2u;
        if (edgeCount != expected)
            ++nonConforming;
    }
    return nonConforming;
}

} // namespace

CBTTreeSnapshot ReadTreeSnapshot(CBTInstance& instance, bool withCorners)
{
    CBTTreeSnapshot s;
    s.PoolSize = instance.GetPoolSize();
    s.BaseDepth = instance.GetBaseDepth();
    s.RootCount = instance.GetRootCount();
    s.DomainMode = instance.GetDomainMode();
    if (s.PoolSize == 0u)
        return s;

    const std::vector<uint32_t> heap =
        instance.DebugReadWords(CBTBinding::HeapID, s.PoolSize * kHeapWordsPerSlot);
    s.HeapIds.assign(s.PoolSize, kFreeSlotHeapID);
    for (uint32_t i = 0; i < s.PoolSize && i * 2u + 1u < heap.size(); ++i)
        s.HeapIds[i] = static_cast<uint64_t>(heap[i * 2u]) |
                       (static_cast<uint64_t>(heap[i * 2u + 1u]) << 32);

    // RecordUpdate flips the parity at its tail, so the buffer it now reads as CURRENT is the
    // settled NEXT of the last update — the record every consumer dereferences next frame.
    const CBTBinding current =
        instance.GetNeighborsReadIsA() ? CBTBinding::NeighborsA : CBTBinding::NeighborsB;
    UnpackRecords(instance.DebugReadWords(current, s.PoolSize * kNeighborWordsPerSlot),
                  kNeighborWordsPerSlot, s.PoolSize, s.Neighbors);
    UnpackRecords(instance.DebugReadWords(CBTBinding::BisectorData, s.PoolSize * kBisectorWordsPerSlot),
                  kBisectorWordsPerSlot, s.PoolSize, s.Bisectors);
    s.Bitfield = instance.DebugReadWords(CBTBinding::Bitfield, CBTBitfieldWords(s.PoolSize));
    s.Bitfield.resize(CBTBitfieldWords(s.PoolSize), 0u);
    if (withCorners)
        UnpackRecords(instance.DebugReadWords(CBTBinding::CurrentVertex, s.PoolSize * kVertexWordsPerSlot),
                      kVertexWordsPerSlot, s.PoolSize, s.Vertices);

    const std::vector<uint32_t> draw = instance.DebugReadWords(CBTBinding::IndirectDraw, kIndirectDrawWords);
    auto streamCount = [&](uint32_t stream) -> uint32_t {
        const uint32_t w = DrawStreamWordOffset(stream) + kDrawIndexCountField;
        return w < draw.size() ? std::min(draw[w] / 3u, s.PoolSize) : 0u;
    };
    s.AllCount = streamCount(kDrawStreamAll);
    s.VisibleCount = streamCount(kDrawStreamVisible);
    s.ModifiedCount = streamCount(kDrawStreamModified);
    s.IndicesAll = instance.DebugReadWords(CBTBinding::IndicesAll, s.AllCount);
    s.IndicesVisible = instance.DebugReadWords(CBTBinding::IndicesVisible, s.VisibleCount);
    const uint32_t streams = instance.GetResources().GetCullViewStreams();
    for (uint32_t view = 1u; view < streams; ++view)
    {
        s.CullViewCounts[view - 1u] = streamCount(CBTCullViewDrawStream(view));
        s.IndicesCullViews[view - 1u] =
            instance.DebugReadWords(CBTBinding::IndicesVisible, s.CullViewCounts[view - 1u], view * s.PoolSize);
    }
    return s;
}

Mathematics::WorldPosition CornerWorldPosition(const CBTVertexData& vertex, uint32_t corner)
{
    // The GPU vertex record holds each corner as raw floats; the corner becomes a WorldPosition below.
    const float* const locals[] = {vertex.Corner0, vertex.Corner1, vertex.Corner2};
    const float* local = locals[corner];
    if (vertex.DeepTag[0] == 0u)
        return Mathematics::WorldPosition{local[0], local[1], local[2]};
    const uint32_t* const sectors[] = {vertex.Sector0, vertex.Sector1, vertex.Sector2};
    const uint32_t* words = sectors[corner];
    const double size = Mathematics::kWorldSectorSize;
    return Mathematics::WorldPosition{size * UnpackSectorLo(words[0]) + local[0], size * UnpackSectorHi(words[0]) + local[1],
                                      size * UnpackSectorLo(words[1]) + local[2]};
}

CBTTreeAuditResult AuditTree(const CBTTreeSnapshot& snapshot)
{
    CBTTreeAuditResult result;
    if (snapshot.PoolSize == 0u || snapshot.HeapIds.size() < snapshot.PoolSize ||
        snapshot.Neighbors.size() < snapshot.PoolSize || snapshot.Bisectors.size() < snapshot.PoolSize)
        return result;
    const std::array<CBTSphereRoot, kSphereRootCount> sphereRoots = BuildSphereRoots();

    // Pass 1: validate live leaves and find the deepest subdivision scale.
    std::vector<uint32_t> liveSlots;
    liveSlots.reserve(std::min(snapshot.AllCount, snapshot.PoolSize));
    uint32_t commonSubdiv = 0u;
    uint32_t visibleLive = 0u;
    uint64_t liveDepthMask = 0u;
    for (uint32_t slot = 0u; slot < snapshot.PoolSize; ++slot)
    {
        const uint64_t heapId = snapshot.HeapIds[slot];
        const bool isLive = heapId != kFreeSlotHeapID;
        const bool bitSet = ((snapshot.Bitfield[slot / 32u] >> (slot % 32u)) & 1u) != 0u;
        if (bitSet != isLive)
            ++result.Zombies;
        if (!isLive)
            continue;
        ++result.LiveCount;
        if ((snapshot.Bisectors[slot].Flags & kFlagVisible) != 0u)
            ++visibleLive;
        LeafAddress address{};
        if (!DecodeLeafAddress(heapId, snapshot.BaseDepth, snapshot.RootCount, address))
        {
            ++result.MalformedLeaves;
            SampleBad(result, heapId);
            continue;
        }
        result.MaxDepth = std::max(result.MaxDepth, address.Depth);
        commonSubdiv = std::max(commonSubdiv, address.NumSubdiv);
        liveDepthMask |= uint64_t(1) << address.Depth;
        liveSlots.push_back(slot);
    }

    // Pass 2: overlaps, per-root coverage, edge multiplicity, and per-leaf caches.
    AuditOverlappingLeaves(snapshot, liveSlots, liveDepthMask, result);

    std::vector<uint64_t> rootCoverage(snapshot.RootCount, 0u);
    const uint64_t rootFull = uint64_t(1) << commonSubdiv;
    const bool checkPlanarUvs = snapshot.DomainMode == kDomainPlanar && snapshot.Vertices.size() >= snapshot.PoolSize;
    const bool usePackedEdges = (snapshot.DomainMode == kDomainPlanar && commonSubdiv <= kPackedPlanarMaxSubdiv) ||
                                (snapshot.DomainMode == kDomainSpherical && commonSubdiv <= kPackedSphereMaxSubdiv);
    result.NonConformingEdges =
        usePackedEdges
            ? AuditPackedEdgesAndCaches(snapshot, liveSlots, sphereRoots, commonSubdiv, rootFull, checkPlanarUvs,
                                        rootCoverage, result)
            : AuditWideEdgesAndCaches(snapshot, liveSlots, sphereRoots, commonSubdiv, rootFull, checkPlanarUvs,
                                      rootCoverage, result);
    for (uint64_t cover : rootCoverage)
    {
        if (cover != rootFull)
            ++result.IncompleteRoots;
    }

    // Pass 3: live and visible compact index streams.
    std::vector<uint8_t> visited(snapshot.PoolSize, 0u);
    result.StreamAllErrors =
        AuditStream(snapshot, snapshot.IndicesAll, snapshot.AllCount, result.LiveCount, visited, LiveMember);
    result.StreamVisibleErrors =
        AuditStream(snapshot, snapshot.IndicesVisible, snapshot.VisibleCount, visibleLive, visited, VisibleMember);
    return result;
}

uint64_t TreeSignature(const CBTTreeSnapshot& snapshot)
{
    std::vector<uint64_t> ids;
    ids.reserve(snapshot.AllCount);
    for (uint64_t heapId : snapshot.HeapIds)
        if (heapId != kFreeSlotHeapID)
            ids.push_back(heapId);
    std::sort(ids.begin(), ids.end());
    // The bytes of each id in memory order: the low byte first, because the engine builds little-endian only.
    static_assert(std::endian::native == std::endian::little);
    const uint64_t hash = Hashing::Fnv1a64(ids.data(), ids.size() * sizeof(uint64_t), kTreeSignatureSeed);
    return hash ^ ids.size();
}

CBTVisibleAreaBands CountVisibleLeavesByArea(const CBTTreeSnapshot& s, const Mathematics::Matrix4x4& viewProjectionRel,
                                             const Mathematics::Vector3Int& renderOriginSector, uint32_t widthPx,
                                             uint32_t heightPx)
{
    CBTVisibleAreaBands bands;
    const float width = static_cast<float>(widthPx);
    const float height = static_cast<float>(heightPx);
    const uint32_t count = std::min<uint32_t>(s.VisibleCount, static_cast<uint32_t>(s.IndicesVisible.size()));
    for (uint32_t i = 0; i < count; ++i)
    {
        const CBTVertexData& v = s.Vertices[s.IndicesVisible[i]];
        Mathematics::Vector2 p0;
        Mathematics::Vector2 p1;
        Mathematics::Vector2 p2;
        const bool projects =
            ProjectToPixels(viewProjectionRel, CornerFromOrigin(v, 0u, renderOriginSector), width, height, p0) &&
            ProjectToPixels(viewProjectionRel, CornerFromOrigin(v, 1u, renderOriginSector), width, height, p1) &&
            ProjectToPixels(viewProjectionRel, CornerFromOrigin(v, 2u, renderOriginSector), width, height, p2);
        const float areaPx = projects ? 0.5f * std::fabs((p1.x - p0.x) * (p2.y - p0.y) - (p1.y - p0.y) * (p2.x - p0.x))
                                      : std::numeric_limits<float>::infinity();
        if (areaPx < 1.0f)
            ++bands.BelowOnePx;
        else if (areaPx <= 16.0f)
            ++bands.OneToSixteenPx;
        else
            ++bands.AboveSixteenPx;
    }
    return bands;
}

uint32_t CountFrustumLeavesMissingFromStream(const CBTTreeSnapshot& s, std::span<const uint32_t> stream,
                                             const Mathematics::Matrix4x4& viewProjectionRel,
                                             const Mathematics::Vector3Int& renderOriginSector)
{
    if (s.Vertices.size() < s.PoolSize || s.HeapIds.size() < s.PoolSize)
        return 0u;
    std::vector<uint8_t> inStream(s.PoolSize, 0u);
    for (const uint32_t slot : stream)
        if (slot < s.PoolSize)
            inStream[slot] = 1u;
    std::array<Mathematics::Vector4, 6> planes;
    Rendering::ExtractFrustumPlanes(viewProjectionRel, planes.data());
    uint32_t missing = 0u;
    for (uint32_t slot = 0; slot < s.PoolSize; ++slot)
    {
        if (s.HeapIds[slot] == kFreeSlotHeapID || inStream[slot] != 0u)
            continue;
        const CBTVertexData& v = s.Vertices[slot];
        if (CornersInFrustum(planes, CornerFromOrigin(v, 0u, renderOriginSector),
                             CornerFromOrigin(v, 1u, renderOriginSector), CornerFromOrigin(v, 2u, renderOriginSector)))
            ++missing;
    }
    return missing;
}

} // namespace GameEngine::CBTTerrain

#pragma once

// Cooked HLOD cluster cache (.gehlod). Persists a scene's baked proxy clusters —
// per-cluster bounds and render layers, the FULL bake key inputs for every member
// (stable GUID, content hash, resolved material GUID, mesh handle selector,
// cluster-relative transform, chosen LOD, render layers), and the merged proxy
// geometry per material submesh —
// so repeat editor loads skip the merge
// entirely (design v0.2 §4.3, §10). Mirrors the .gelod discipline
// (MeshLODCache.h): little-endian, magic + format version, atomic temp+rename
// write, fully bounds-checked read that never applies an out-of-range index.
//
// Two keys: the whole-file header carries {SourceHash, ConfigHash}. ConfigHash
// (grid config + cook-semantics versions) gates load validity — the reconcile
// recomputes it from the live scene and rejects a bake whose cook semantics no
// longer match, so stale proxies never draw silently. SourceHash records the
// baked member fold for diagnostics; member drift is deliberately NOT a load
// gate — the per-cluster source hash (over that cluster's members, C3) drives
// per-cluster staleness so one edited member fails one cluster, not the whole
// scene.

#include "Assets/FbxLoaderOptions.h"
#include "Assets/HlodClustering.h"
#include "Assets/MeshLODCache.h"
#include "Assets/ModelAsset.h"
#include "AssetCore/GUID.h"
#include "Types/Types.h"

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <span>

namespace GameEngine {
namespace Hlod {

// Bump when the .gehlod byte layout changes. Gates format compatibility only,
// never folded into the key (that is the config hash's job). A file of another
// version reads as FormatMismatch: there is no reader of an older layout.
// v3 holds the grid origin in double and each cluster's anchor sector.
inline constexpr uint32 kHlodCacheFormatVersion = 3u;

// Bump when the baker changes produced proxy geometry for an unchanged input +
// config. Folded into ConfigHash so a baker change makes every prior cook a miss.
// v2 preserves the selected authored LOD's RGBA instead of baking white.
// v3 takes the UV1 of an own-vertex level from that level: meshes with UV1 now keep own levels.
inline constexpr uint32 kHlodBakerVersion = 3u;

// Whole-file cache identity, persisted in the header.
struct HlodCacheKey {
    uint64 SourceHash = 0;   // fold of every cluster's source hash (member identity)
    uint64 ConfigHash = 0;   // grid config + baker/meshopt/loader/LOD-gen versions
};

enum class HlodCacheStatus : uint8 {
    Hit,            // valid: format + (optional) config hash agreed, all indices in bounds
    Missing,        // file absent or unreadable
    FormatMismatch, // a .gehlod of another format version
    NotHlodFile,    // the file does not start with the .gehlod magic
    KeyMismatch,    // ConfigHash disagrees with expectConfigHash (stale bake)
    Corrupt,        // truncated, oversized, or an out-of-range index
};

// One member's full bake-key inputs, persisted so a load can reconcile against
// the live scene (F6) and recompute the cluster key for staleness (C3).
struct BakedMemberRef {
    GUID   StableId;
    uint64 MeshContentHash = 0;
    GUID   MaterialGuid;
    uint64 MeshHandleKey = 0;
    Mathematics::Matrix4x4 Transform; // the member in its cluster's frame, less the frame center
    uint32 ChosenLod = 0u;
    uint8  CastsShadow = 1u;
    Rendering::RenderLayerMask RenderLayers;
};

// One proxy submesh: merged cluster-relative geometry for a single material.
struct BakedSubmesh {
    GUID           MaterialGuid;
    Vector<Vertex> Vertices;   // core interleaved stream
    Vector<uint32> Indices;    // every index < Vertices.size() (validated on read)
    Vector<float>  Color0;     // optional: size == Vertices*4, else empty
    Vector<float>  TexCoords1; // optional: size == Vertices*2, else empty
};

// Spatial values are in the cluster's frame: the world position of a frame value
// is FromSector(AnchorSector, value).
struct BakedCluster {
    CellCoord Cell;
    Mathematics::Vector3Int AnchorSector;
    Mathematics::Vector3 SphereCenter; // the proxy's origin
    float  SphereRadius = 0.0f;
    Mathematics::Vector3 BoundsMin;
    Mathematics::Vector3 BoundsMax;
    uint64 ClusterSourceHash = 0; // over Members (ComputeClusterSourceHash)
    Rendering::RenderLayerMask RenderLayers; // every member's layers; the proxy draws on these
    Vector<BakedMemberRef> Members;
    Vector<BakedSubmesh>   Submeshes;
};

struct HlodBakedScene {
    HlodCacheKey Key;
    float CellSize = 0.0f;
    Mathematics::WorldPosition GridOrigin;
    Vector<BakedCluster> Clusters;
};

// FNV-1a over a cluster's anchor and members (stable GUID order assumed already
// applied by the caller): each member's GUID, content hash, material GUID, mesh
// handle selector, frame transform quantized to 1/4096 m, chosen LOD and render
// layers (the C3 fold). A material reassignment, a member move or a layer edit
// perturbs this.
uint64 ComputeClusterSourceHash(const Mathematics::Vector3Int& anchorSector,
                                std::span<const BakedMemberRef> members);

// The C3 key inputs of `member` in a cluster with the given anchor and frame
// center. The bake and the live reconcile both build the record here, so a member
// that did not move hashes to the same value. The member's offset from the anchor
// rounds to 32 bits. The error of the transform stays under 0.25 mm while that
// offset is less than 4,096 m on each axis.
BakedMemberRef MakeBakedMemberRef(const MemberInput& member, const Mathematics::Vector3Int& anchorSector,
                                  const Mathematics::Vector3& frameCenter);

// FNV-1a over the grid config + baker + meshopt versions, plus the FBX import
// geometry version — the proxy is merged from FBX-imported member meshes, so a
// loader-geometry change (kFbxImportGeometryVersion bump) must invalidate stale
// .gehlod proxies exactly like the .gelod fold does for cooked LODs — plus the
// LOD generator version: the proxy bakes each member's COARSEST cooked LOD
// (HlodMemberGather), so a cook-semantics change (kLodGeneratorVersion bump)
// changes the geometry a rebake would merge and must miss the cache. The
// versions are defaulted parameters so the baker binds the current salts while
// tests can perturb them — including the baker's own revision, which decides
// whether a proxy cooked by an older baker still validates.
uint64 ComputeHlodConfigHash(const GridConfig& config,
                             uint8 fbxGeometryVersion = kFbxImportGeometryVersion,
                             uint32 lodGeneratorVersion = kLodGeneratorVersion,
                             uint32 bakerVersion = kHlodBakerVersion);

// Serialize `scene` atomically (temp + rename). Returns false on I/O failure
// (target left as-is). Empty path returns false.
bool WriteHlodCache(const std::filesystem::path& file, const HlodBakedScene& scene);

// Read + validate a .gehlod into `out` (cleared first). Every count is capped and
// every spatial value must be finite before use; a file that fails is Corrupt.
// On any non-Hit status `out` is left empty. When `expectConfigHash` is non-null the header's
// ConfigHash must match — the reconcile computes it from the live HLODVolume
// via ComputeHlodConfigHash (binding the CURRENT cook-semantics versions), so
// a bake produced by an older generator/baker/config is rejected as
// KeyMismatch instead of silently drawing stale proxy geometry. SourceHash is
// deliberately not an expectation: member drift is handled per-cluster by the
// reconcile (C3). Callers wanting exact-freshness can compare out.Key after a
// Hit. Never throws, never yields an out-of-range index.
HlodCacheStatus ReadHlodCache(const std::filesystem::path& file,
                              const uint64* expectConfigHash,
                              HlodBakedScene& out);

} // namespace Hlod
} // namespace GameEngine

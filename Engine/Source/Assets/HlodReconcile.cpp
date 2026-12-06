#include "Assets/HlodReconcile.h"

namespace GameEngine {
namespace Hlod {

ReconcileResult ReconcileBakedScene(const HlodBakedScene& baked, const LiveMemberIndex& live) {
    ReconcileResult result;
    result.Clusters.reserve(baked.Clusters.size());

    for (size_t ci = 0; ci < baked.Clusters.size(); ++ci) {
        const BakedCluster& bc = baked.Clusters[ci];

        ReconciledCluster rc;
        rc.ClusterId = static_cast<uint32>(ci);
        rc.SphereCenter = Mathematics::WorldPosition::FromSector(bc.AnchorSector, bc.SphereCenter);
        rc.SphereRadius = bc.SphereRadius;

        // Resolve members in the BAKED order so the recomputed source hash lines
        // up field-for-field with ComputeClusterSourceHash(bc.AnchorSector, bc.Members).
        std::vector<BakedMemberRef> liveRefs;
        liveRefs.reserve(bc.Members.size());
        for (const BakedMemberRef& baked_m : bc.Members) {
            auto it = live.find(baked_m.StableId);
            if (it == live.end()) {
                ++rc.MissingMembers;
                continue;
            }
            rc.Members.push_back(it->second.Entity);
            liveRefs.push_back(MakeBakedMemberRef(it->second.Member, bc.AnchorSector, bc.SphereCenter));
        }

        // Stale when a member vanished (proxy no longer covers the live scene) or
        // when the live-recomputed cluster source hash disagrees with the baked
        // one (C3: a material/mesh reassignment or a member move perturbs it).
        bool hashMismatch = false;
        if (rc.MissingMembers == 0)
            hashMismatch = ComputeClusterSourceHash(bc.AnchorSector, liveRefs) != bc.ClusterSourceHash;
        rc.Stale = rc.MissingMembers > 0 || hashMismatch;

        result.TotalMissingMembers += rc.MissingMembers;
        if (rc.Stale)
            ++result.StaleClusters;
        result.Clusters.push_back(std::move(rc));
    }

    return result;
}

} // namespace Hlod
} // namespace GameEngine

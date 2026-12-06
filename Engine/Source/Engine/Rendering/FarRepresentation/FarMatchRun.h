#pragma once

// The match check of one finished far form (designs/rendering/far-representation.md, 2f): its far material made
// from the maps in memory, one pass per frame that draws the mesh levels of the switch and the far card at each ladder
// size from every direction of the set, the scoring on jobs, and the record.

#include "Assets/FarRepresentationCache.h"
#include "Engine/Rendering/FarRepresentation/FarRepresentationBaker.h"
#include "FarMatchCapture.h"
#include "JobSystem/TaskHandle.h"
#include "Rendering/Camera/CameraTypes.h"
#include "Types/Types.h"

#include <memory>
#include <string>

namespace GameEngine::Engine::Renderer
{

class FarFormMaterial;
class RenderServices;
struct FarMatchScore;

/// Runs on the thread that declares the frame; its scoring jobs run on the job system. The far material is
/// released only after the last pass that drew it read back, so every graph that declared a draw of it has run.
class FarMatchRun
{
  public:
    enum class Step : uint8
    {
        Running,
        Done,
        Failed,
    };

    /// The check of the far form that `request` bakes, each part at its level in `partLevels` (FarSwitchLevel), drawn
    /// on the registered submesh 0 of `card`, with the finished `maps` of its file.
    FarMatchRun(const FarBakeRequest& request, Vector<uint32> partLevels, const GUID& card, const FarFormMaps& maps);
    ~FarMatchRun();
    FarMatchRun(const FarMatchRun&) = delete;
    FarMatchRun& operator=(const FarMatchRun&) = delete;

    /// Collects readbacks and scores, and declares at most one pass into `frame`, through the view `viewId` of the
    /// camera `cameraId`. Failed with `failure` set when the far material does not register, a part is gone, or a part's
    /// shader did not compile.
    Step Advance(Rendering::RenderGraph::RGFrame& frame, RenderServices& services, Rendering::ViewId viewId,
                 Rendering::CameraId cameraId, std::string& failure);

    /// The record, once Advance returned Done.
    const FarMatchRecord& Record() const { return m_Record; }
    uint32 PassesDeclared() const { return m_PassesDeclared; }

  private:
    struct Pass;

    bool FindParts(RenderServices& services, Vector<FarMatchPart>& reference, Vector<FarMatchPart>& candidate,
                   std::string& failure) const;
    bool ArePartsReady(RenderServices& services, const Vector<FarMatchPart>& parts) const;
    bool DeclarePass(Rendering::RenderGraph::RGFrame& frame, RenderServices& services, Rendering::ViewId viewId,
                     Rendering::CameraId cameraId, Pass& pass, Vector<FarMatchPart> reference,
                     Vector<FarMatchPart> candidate);
    void Collect(Pass& pass);
    void Fold(const Pass& pass);

    FarBakeRequest m_Request;
    Vector<uint32> m_PartLevels;
    GUID m_Card;
    // The maps of the bake's file, which outlives the check.
    const FarFormMaps& m_Maps;
    std::unique_ptr<FarFormMaterial> m_Material;
    // Per ladder size, its view; and the size that is the anchor, where M4 is recorded.
    Vector<FarMatchView> m_Views;
    std::size_t m_AnchorSize = 0;
    bool m_HasAnchor = false;
    Vector<std::unique_ptr<Pass>> m_Passes;
    FarMatchRecord m_Record;
    uint32 m_PassesDeclared = 0;
};

} // namespace GameEngine::Engine::Renderer

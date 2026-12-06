#include "DebugServer/SkyDebugHandlers.h"

#include "Core/Engine.h"
#include "DebugServer/DebugServerReply.h"
#include "DebugServer/EditorDebugServer.h"
#include "Engine/Rendering/RenderServices.h"
#include "Engine/Rendering/SunGlareRenderFeature.h"
#include "Engine/Rendering/SunGlareReport.h"
#include "Engine/Rendering/ViewRegistry.h"
#include "Mathematics/Vector2.h"
#include "Serialization/JsonMath.h"

#include <memory>

#include <nlohmann/json.hpp>

namespace GameEngine
{

using json = nlohmann::json;

namespace
{

// Editor updates to wait for a frame that declares the glare node; after them the request is refused.
constexpr int kFramesToDeclare = 10;
// Editor updates to wait, after the frame of the report, for its readbacks; after them the reply has no vertexStage.
constexpr int kFramesToReadBack = 60;
// Editor updates the server waits for the reply: more than the two waits above.
constexpr int kPollBudget = 120;
static_assert(kFramesToDeclare + kFramesToReadBack < kPollBudget);

// A get_sun_glare request between its frame and its reply. Two requests can share one report (OpenReport joins an
// open one); the decoded values live on the report, so both replies carry them.
struct PendingSunGlareReport
{
    std::shared_ptr<Engine::Renderer::SunGlareReport> Report;
    int Polls = 0;
    // The poll that closed the report; 0 while it is open.
    int ClosedAtPoll = 0;
};

// The fields by their meaning in sun_glare_vs.glsl's GlarePC. The probe is null while it is off (Params.w 0):
// its UV then holds no position of the sun.
json DescribePushConstants(const Engine::Renderer::SunGlarePushConstants& pc)
{
    const bool probeOn = pc.Params.w >= 1.0f;
    return json{
        {"sunDirRadius", Serialization::ToJson(pc.SunDirRadius)},
        {"sunColorIrradiance", Serialization::ToJson(pc.SunColorIrradiance)},
        {"probe",
         probeOn ? json{{"sunUv", Serialization::ToJson(Mathematics::Vector2(pc.Probe.x, pc.Probe.y))},
                        {"radiusUv", Serialization::ToJson(Mathematics::Vector2(pc.Probe.z, pc.Probe.w))}}
                 : json(nullptr)},
        {"params", {{"skyScale", pc.Params.x},
                    {"sunZenithCosine", pc.Params.y},
                    {"normalizedAltitude", pc.Params.z},
                    {"probeSamples", pc.Params.w}}},
        {"horizon", {{"skyline", pc.Horizon.x},
                     {"planetRadius", pc.Horizon.y},
                     {"atmosphereRadius", pc.Horizon.z},
                     {"casters", pc.Horizon.w}}}};
}

json DescribeVertexTerms(const Engine::Renderer::SunGlareVertexTerms& terms)
{
    return json{{"sunTransmittance", Serialization::ToJson(terms.SunTransmittance)},
                {"screenProbe", terms.ScreenProbe},
                {"casters", terms.Casters},
                {"scale", terms.Scale}};
}

// Each view of the renderer, with the report's entry for it, or "notDeclared" when the glare node did not declare
// for it in the frame of the report.
json DescribeReport(const Engine::Renderer::SunGlareReport& report)
{
    json views = json::array();
    for (const Rendering::ViewDesc& view : EngineCore::GetInstance().GetRenderServices()->Views().GetViews())
    {
        json entry = {{"viewId", static_cast<uint32_t>(view.id)},
                      {"viewName", view.debugName ? view.debugName : ""},
                      {"gate", "notDeclared"},
                      {"pushConstants", nullptr},
                      {"vertexStage", nullptr}};
        for (const Engine::Renderer::SunGlareViewReport& reported : report.Views)
        {
            if (reported.ViewId != static_cast<uint32_t>(view.id))
                continue;
            entry["gate"] = Engine::Renderer::SunGlareGateName(reported.Gate);
            if (reported.PushConstants)
                entry["pushConstants"] = DescribePushConstants(*reported.PushConstants);
            if (reported.VertexTerms)
                entry["vertexStage"] = DescribeVertexTerms(*reported.VertexTerms);
        }
        views.push_back(std::move(entry));
    }
    return json{{"views", std::move(views)}};
}

// Ready when the frame of the report has declared and every report pass of it has been read back, or when the
// readbacks did not resolve in kFramesToReadBack updates: the reply then keeps the gates and has no vertexStage.
bool PollSunGlareReport(PendingSunGlareReport& pending, json& outResult)
{
    ++pending.Polls;
    if (pending.Report->Views.empty())
    {
        if (pending.Polls < kFramesToDeclare)
            return false;
        pending.Report->Closed = true;
        outResult = Editor::RefuseRequest(
            "No frame rendered: no view declared the sun glare in the last editor updates. Show a Scene View or a "
            "Game View with the scene open, then call get_sun_glare again");
        return true;
    }
    if (!pending.ClosedAtPoll)
    {
        pending.Report->Closed = true;
        pending.ClosedAtPoll = pending.Polls;
    }
    const bool resolved = Engine::Renderer::ResolveSunGlareVertexTerms(*pending.Report);
    if (!resolved && pending.Polls - pending.ClosedAtPoll < kFramesToReadBack)
        return false;
    outResult = DescribeReport(*pending.Report);
    return true;
}

json GetSunGlare(EditorDebugServer& server, const EditorDebugServer::RequestContext& ctx)
{
    auto* renderServices = EngineCore::GetInstance().GetRenderServices();
    if (!renderServices)
        return Editor::RefuseRequest("No render services: the renderer is not running");
    auto pending = std::make_shared<PendingSunGlareReport>();
    pending->Report = renderServices->EnsureFeature<Engine::Renderer::SunGlareRenderFeature>().OpenReport();
    server.EnqueueDeferredResponse(
        ctx.id, [pending](json& outResult) { return PollSunGlareReport(*pending, outResult); }, kPollBudget);
    return EditorDebugServer::DeferredMarker();
}

} // namespace

void RegisterSunGlareDebugHandlers(EditorDebugServer& server)
{
    // get_sun_glare — for each view of the next frame: "gate" ("drawn", the glare node's gate such as "nightFade", or
    // "notDeclared"), "pushConstants" (params, horizon, and probe, null while it is off) and "vertexStage"
    // (sunTransmittance, screenProbe, casters, scale, read back from the shipped vertex stage; null when not drawn).
    server.RegisterHandler("get_sun_glare", [&server](const EditorDebugServer::RequestContext& ctx)
                           { return GetSunGlare(server, ctx); });
}

} // namespace GameEngine

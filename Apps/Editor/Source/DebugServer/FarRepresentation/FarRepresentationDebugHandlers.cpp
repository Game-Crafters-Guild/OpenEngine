#include "DebugServer/DebugHandlers.h"

#include "Assets/TextureCook.h"
#include "Core/Engine.h"
#include "DebugServer/DebugServerReply.h"
#include "DebugServer/EditorDebugServer.h"
#include "DebugServer/FarRepresentation/FarFormFrameSizeRequest.h"
#include "Engine/Rendering/FarRepresentation/FarFormRenderFeature.h"
#include "Engine/Rendering/FarRepresentation/FarMatchCheck.h"
#include "Engine/Rendering/FarRepresentation/FarRepresentationBaker.h"
#include "Engine/Rendering/RenderServices.h"
#include "FarRepresentation/FarRepresentationBakeService.h"
#include "FarRepresentation/FarRepresentationEditorService.h"
#include "Image/Encode.h"

#include <optional>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

namespace GameEngine
{

using json = nlohmann::json;

namespace
{

const char* StateName(Engine::Renderer::FarBakeState state)
{
    using Engine::Renderer::FarBakeState;
    switch (state)
    {
    case FarBakeState::None: return "none";
    case FarBakeState::WaitingToBeSeenFar: return "waitingToBeSeenFar";
    case FarBakeState::Queued: return "queued";
    case FarBakeState::WaitingForVariants: return "waitingForVariants";
    case FarBakeState::WaitingForTextures: return "waitingForTextures";
    case FarBakeState::WaitingForMeshes: return "waitingForMeshes";
    case FarBakeState::Baking: return "baking";
    case FarBakeState::Finishing: return "finishing";
    case FarBakeState::Checking: return "checking";
    case FarBakeState::Baked: return "baked";
    case FarBakeState::Failed: return "failed";
    }
    return "unknown";
}

// The request's model and materials: "model" a GUID, "materials" an array of GUIDs or nulls, one per
// submesh (absent: the model's embedded materials).
bool ReadRequest(const json& params, GUID& model, std::vector<GUID>& materials, std::string& error)
{
    if (!params.contains("model") || !params["model"].is_string())
    {
        error = "Missing model: the model asset's GUID";
        return false;
    }
    model = GUID(params["model"].get<std::string>());
    if (model.IsNull())
    {
        error = "model is not a GUID";
        return false;
    }
    if (!params.contains("materials"))
        return true;
    if (!params["materials"].is_array())
    {
        error = "materials must be an array of material GUIDs or nulls, one per submesh";
        return false;
    }
    for (const json& material : params["materials"])
        materials.push_back(material.is_string() ? GUID(material.get<std::string>()) : GUID{});
    return true;
}

// Level 0 of maps 0 to 2, decoded from the file's BC7 and BC5 blocks, as PNG files in `directory`. The file's
// layout is valid (ReadFarFormFile checks it), so the atlas side fits in 32 bits.
json DumpMaps(const FarFormFile& file, const std::filesystem::path& directory)
{
    const uint64 atlasSide = static_cast<uint64>(file.Layout.FrameCount) * file.Layout.FrameSize;
    if (atlasSide > static_cast<uint64>(kFarFormFrameCount) * kFarFormLargestFrameSize)
        return json::array();
    const uint32 side = static_cast<uint32>(atlasSide);
    json written = json::array();
    const struct
    {
        const char* Name;
        TextureFormat Format;
        const Vector<uint8>& Bytes;
    } maps[] = {{"map0_color_coverage.png", TextureFormat::BC7, file.Maps.Map0[0]},
                {"map1_normal_depth_roughness.png", TextureFormat::BC7, file.Maps.Map1[0]},
                {"map2_occlusion_mean_normal_z.png", TextureFormat::BC5, file.Maps.Map2[0]}};
    std::error_code ec;
    std::filesystem::create_directories(directory, ec);
    for (const auto& map : maps)
    {
        std::vector<uint8> rgba;
        if (!DecodeBlockPayloadRGBA8(map.Format, side, side, map.Bytes.data(), map.Bytes.size(), rgba))
            continue;
        const std::filesystem::path path = directory / map.Name;
        if (Image::WritePngFile(path, rgba, side, side))
            written.push_back(path.generic_string());
    }
    return written;
}

const char* MatchResultName(Engine::Renderer::FarMatch::Kind result)
{
    using Engine::Renderer::FarMatch;
    switch (result)
    {
    case FarMatch::Kind::Matched: return "matched";
    case FarMatch::Kind::Limited: return "limited";
    case FarMatch::Kind::AboveLadder: return "aboveLadder";
    case FarMatch::Kind::NoSize: return "noSize";
    }
    return "unknown";
}

// A direction of the match check's set, for the record: its index and its vector in the model's frame.
json MatchDirection(uint32 index)
{
    const Mathematics::Vector3& direction = Engine::Renderer::FarMatchDirections()[index];
    return json{{"index", index}, {"vector", {direction.x, direction.y, direction.z}}};
}

// The match check's record and the size up to which the far form matches under each preset.
json MatchRecord(const FarMatchRecord& record)
{
    using Engine::Renderer::FarMatch;
    using Engine::Renderer::FarMatchPreset;
    json sizes = json::array();
    for (const FarMatchSizeRecord& size : record.Sizes)
        sizes.push_back(json{{"sizePx", size.SizePx},
                             {"tolerantOverlap", size.TolerantOverlap},
                             {"tolerantOverlapDirection", MatchDirection(size.TolerantOverlapDirection)},
                             {"overlap", size.Overlap},
                             {"overlapDirection", MatchDirection(size.OverlapDirection)},
                             {"luminance", size.Luminance},
                             {"luminanceDirection", MatchDirection(size.LuminanceDirection)},
                             {"unscored", size.Unscored},
                             {"density", size.Density},
                             {"densityDirection", MatchDirection(size.DensityDirection)},
                             {"thinPartsKept", size.ThinPartsKept},
                             {"thinPartsKeptDirection", MatchDirection(size.ThinPartsKeptDirection)}});
    json presets = json::object();
    for (const FarMatchPreset preset : {FarMatchPreset::Strict, FarMatchPreset::Default, FarMatchPreset::Loose})
    {
        const FarMatch match = Engine::Renderer::EvaluateFarMatch(record, Engine::Renderer::FarMatchThresholdsOf(preset));
        presets[std::string(Engine::Renderer::ToString(preset))] =
            json{{"result", MatchResultName(match.Result)}, {"matchSizePx", match.SizePx}};
    }
    return json{{"switchSizePx", record.SwitchSizePx},
                {"floorPx", record.FloorPx},
                {"stepsPerOctave", record.StepsPerOctave},
                {"normalResponse", record.NormalResponse},
                {"normalResponseDirection", MatchDirection(record.NormalResponseDirection)},
                {"sizes", sizes},
                {"presets", presets}};
}

// The density budget that the first Scene View's slices spend; 0 when no Scene View is registered.
float SceneViewDensityBudget(const Engine::Renderer::RenderServices& services)
{
    for (const Rendering::ViewDesc& view : services.Views().GetViews())
        if (view.purpose == Rendering::ViewPurpose::EditorScene)
            return services.ComputeViewSseScales(view.id).DensityBudget;
    return 0.0f;
}

// The far form as the renderer holds it: the project's impostor match, whether the far form is resident, and, while
// it is, where its rows switch to its quad in the Scene View at an LOD bias of 0, in pixels of radius: the budget
// edge, the match edge (half its match size under that preset), the smaller of the two and which edge that is. The
// switch is where a near tree goes far: a far tree goes near again only at (1 + the dwell band) times it. A
// change of preset can make "resident" false on purpose: under a preset at which the far form matches at no size, its
// levels are released; under a preset that shows it at larger sizes than its levels can, it reads its file again,
// and it is not resident until its far material is ready, some frames later.
json RendererState(const Engine::Renderer::RenderServices& services, const GUID& model,
                   const FarCombination& combination)
{
    const auto* farForms = services.GetFeature<Engine::Renderer::FarFormRenderFeature>();
    const std::optional<Engine::Renderer::FarSwitchRadius> radius =
        farForms ? farForms->SwitchRadiusPx(ComputeFarIdentityHash(model, combination), SceneViewDensityBudget(services))
                 : std::nullopt;
    json state{{"farMatch", std::string(Engine::Renderer::ToString(services.GetViewLodPolicy().GetFarMatchPreset()))},
               {"resident", radius.has_value()}};
    if (!radius)
        return state;
    state["matchRadiusPx"] = radius->MatchRadiusPx;
    state["budgetRadiusPx"] = radius->BudgetRadiusPx;
    state["switchRadiusPx"] = radius->RadiusPx;
    state["switchEdge"] = radius->BudgetRules ? "budget" : "match";
    return state;
}

// The editor's bake service; null while the editor has no renderer.
Editor::FarRepresentationBakeService* FindBakeService()
{
    Editor::FarRepresentationEditorService* service = Editor::FarRepresentationEditorService::Find();
    return service ? &service->Bake() : nullptr;
}

// bake_far_form: asks for one far form by model and combination; the bake runs over the next frames.
json BakeFarForm(const EditorDebugServer::RequestContext& ctx)
{
    GUID model;
    std::vector<GUID> materials;
    std::string error;
    if (!ReadRequest(ctx.params, model, materials, error))
        return Editor::RefuseRequest(error);
    Editor::FarRepresentationBakeService* bake = FindBakeService();
    if (!bake)
        return Editor::RefuseRequest("No renderer to bake with");
    const Editor::FarFormFrameSizeRequest frameSize(ctx.params);
    if (!frameSize.Error().empty())
        return Editor::RefuseRequest(frameSize.Error());
    const auto result = bake->RequestBake(model, materials, frameSize.FrameSize());
    if (!result.Accepted)
        return Editor::RefuseRequest(result.Error);
    json combination = json::array();
    for (const GUID& material : result.Combination.Materials)
        combination.push_back(material.IsNull() ? json(nullptr) : json(material.ToString()));
    return json{{"cached", result.Cached},
                {"file", result.File.generic_string()},
                {"materials", combination},
                {"triangles", result.Switch.Triangles},
                {"switchSizePx", result.Switch.SizePx},
                {"switchFrameSize", result.Switch.FrameSize}};
}

// get_far_form: the far form's state, the records of its bake and match check, the renderer's state of it (read
// "resident" again some frames after a preset change), and with "file" and "dumpDirectory" its maps as PNG files and
// the file's match record. Times are FarBakeTimings': totalMs runs from the latest acceptance; phases add up to it.
json GetFarForm(const EditorDebugServer::RequestContext& ctx)
{
    GUID model;
    std::vector<GUID> materials;
    std::string error;
    if (!ReadRequest(ctx.params, model, materials, error))
        return Editor::RefuseRequest(error);
    Editor::FarRepresentationBakeService* bake = FindBakeService();
    if (!bake || !bake->Baker())
        return Editor::RefuseRequest("No renderer to bake with");
    const FarCombination combination = bake->CombinationFor(model, materials);
    const Engine::Renderer::FarRepresentationBaker& baker = *bake->Baker();
    const Engine::Renderer::FarBakeTimings timings = baker.GetTimings(model, combination);
    json reply{{"state", StateName(baker.GetState(model, combination))},
               {"failure", baker.GetFailure(model, combination)},
               {"frames", timings.Frames},
               {"checkPasses", timings.CheckPasses},
               {"queueMs", timings.QueueMs},
               {"gateMs", timings.GateMs},
               {"stripsMs", timings.StripsMs},
               {"readbackMs", timings.ReadbackMs},
               {"resolveMs", timings.ResolveMs},
               {"finishMs", timings.FinishMs},
               {"assembleMs", timings.AssembleMs},
               {"encodeMs", timings.EncodeMs},
               {"checkMs", timings.CheckMs},
               {"writeMs", timings.WriteMs},
               {"handOffMs", timings.HandOffMs},
               {"totalMs", timings.TotalMs},
               {"fileBytes", timings.FileBytes}};
    // The record of the bake that the other fields describe comes first. A far form that the cache serves has no
    // bake: its record is the one that the bake service read from the cached file's header.
    if (baker.GetState(model, combination) == Engine::Renderer::FarBakeState::Baked)
        reply["match"] = MatchRecord(baker.GetMatch(model, combination));
    else if (const Editor::FarFormSummary summary = bake->Summary(model, combination);
             summary.State == Engine::Renderer::FarBakeState::Baked)
        reply["match"] = MatchRecord(summary.Match);
    if (const Engine::Renderer::RenderServices* services = EngineCore::GetInstance().GetRenderServices())
        reply["renderer"] = RendererState(*services, model, combination);
    if (!ctx.params.contains("file") || !ctx.params["file"].is_string() || !ctx.params.contains("dumpDirectory") ||
        !ctx.params["dumpDirectory"].is_string())
        return reply;
    FarFormFile file;
    const FarFormStatus status =
        ReadFarFormFile(ctx.params["file"].get<std::string>(), model, combination, nullptr, file);
    reply["read"] = status == FarFormStatus::Hit;
    if (status != FarFormStatus::Hit)
        return reply;
    reply["dumped"] = DumpMaps(file, ctx.params["dumpDirectory"].get<std::string>());
    reply["sphereRadius"] = file.Layout.SphereRadius;
    reply["frameCount"] = file.Layout.FrameCount;
    reply["frameSize"] = file.Layout.FrameSize;
    reply["match"] = MatchRecord(file.Match);
    return reply;
}

} // namespace

void RegisterFarRepresentationDebugHandlers(EditorDebugServer& server)
{
    server.RegisterHandler("bake_far_form", &BakeFarForm);
    server.RegisterHandler("get_far_form", &GetFarForm);
}

} // namespace GameEngine

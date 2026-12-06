#include "Engine/Rendering/Pipeline/Nodes/LightUploadNode.h"

#include "Engine/Rendering/Pipeline/RenderPipeline.h"
#include "Engine/Rendering/RenderOrigin.h"
#include "Engine/Rendering/RenderServices.h"
#include "Logger/Logger.h"
#include "Mathematics/Interpolation.h"
#include "Types/StringUtils.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <span>
#include <string>

#include <nlohmann/json.hpp>

namespace GameEngine::Engine::Renderer::Pipeline::Nodes
{
using namespace ::GameEngine::Rendering;
namespace
{
// std430 GPU upload struct for LightBuffer; raw float[3] fields pin the layout matching light_packed_fields.glsl.
struct GPULightPacked
{
    uint32_t type = 0;
    uint32_t castsShadows = 0;
    uint32_t areaShape = 0;
    uint32_t castsLight = 1;
    float position[3] = {}; // relative to the view's render origin (ViewRelativePoint)
    float range = 0.0f;
    float directionWS[3] = {};
    float intensity = 0.0f;
    float color[3] = {};
    float areaWidth = 1.0f;
    float areaHeight = 1.0f;
    float areaRadius = 0.5f;
    float decay = 2.0f;
    float spotCosInner = 1.0f;
    float spotCosOuter = 1.0f;
    float fogContribution = 1.0f;
    float fogDensityBoost = 0.0f;
    float fogOriginFade = 0.2f;
    float areaRightWS[3] = {1.0f, 0.0f, 0.0f};
    float fogAnisotropy = 0.25f;
    float areaUpWS[3] = {0.0f, 1.0f, 0.0f};
    float falloffMode = 0.0f;
    // M1: point-shadow atlas slot (-1 = unshadowed) the receiver indexes into
    // ge_pointShadowSlots; the three reserved ints keep the std430 stride 16-aligned
    // and hold future spot/area slots. Mirrors the ivec4 shadowSlots lane in
    // light_packed_fields.glsl — any change here changes that file in the same commit.
    int32_t shadowSlot = -1;
    int32_t shadowSlotReserved[3] = {-1, -1, -1};
};
static_assert(sizeof(GPULightPacked) == 144, "GPULightPacked must be 144 bytes");

void LogClusteredLightOverflow(const ViewDesc& view, uint32_t droppedCount, uint32_t totalCount)
{
    const std::string viewId = "view " + std::to_string(static_cast<uint32_t>(view.id));
    const std::string label = (view.debugName != nullptr && view.debugName[0] != '\0')
                                  ? (std::string("\"") + view.debugName + "\" (" + viewId + ")")
                                  : viewId;
    const std::string limitText = FormatGroupedInteger(kMaxClusteredLights);
    Logger::Log::Warning(
        "Clustered lighting: {} dropped {} of {} (limit {} per view), keeping the strongest {}. "
        "Reduce active point, spot, or area lights or cull distant lights to stay within {} per view. "
        "Debug statistics report the dropped count (droppedClusteredLights).",
        label, FormatCount(droppedCount, "clustered light", "clustered lights"), FormatGroupedInteger(totalCount),
        limitText, limitText, limitText);
}
} // namespace

bool LightUploadNode::Initialize(std::string nodeId, std::string nodeJson, std::string* outError)
{
    m_Id = std::move(nodeId);
    m_Json = std::move(nodeJson);

    try
    {
        auto parsedJson = nlohmann::json::parse(m_Json);
        if (parsedJson.is_object())
        {
            if (parsedJson.contains("buffer") && parsedJson["buffer"].is_string())
            {
                m_BufferRef = parsedJson["buffer"].get<std::string>();
            }
        }
    }
    catch (const std::exception& exception)
    {
        if (outError)
            *outError = std::string("JSON parse failed: ") + exception.what();
        return false;
    }

    return true;
}

void LightUploadNode::DeclareForView(ViewDeclare& declare)
{
    // Pack exact-size clustered lights into the upload ring. Directional and ambient lights stay in LightUBO.
    const auto* viewDesc = declare.Services.Views().FindViewDesc(declare.View.id);
    const uint64_t worldId = viewDesc ? viewDesc->worldId : 0u;
    // FinalizeWorldLights orders lights strongest-first so truncation at kMaxClusteredLights is deterministic.
    const auto lights = declare.Services.GetWorldLights(worldId);

    constexpr size_t kHeaderBytes = sizeof(uint32_t) * 4u;

    uint32_t totalClusterable = 0;
    for (const auto& light : lights)
    {
        if (light.type == GameEngine::Components::LightType::Directional ||
            light.type == GameEngine::Components::LightType::Ambient)
            continue;
        ++totalClusterable;
    }

    const uint32_t uploadedCount = std::min(totalClusterable, kMaxClusteredLights);
    const uint32_t droppedCount = totalClusterable - uploadedCount;

    // Reserve at least one zeroed record because WebGPU validates storage bindings against one array element.
    const size_t bytes =
        kHeaderBytes + size_t(std::max(uploadedCount, 1u)) * sizeof(GPULightPacked);
    const auto alloc = declare.Frame.AllocUpload(bytes, 256);
    if (!alloc.Ptr)
        return;

    auto& perView = declare.Services.Views().PerView(declare.View.id);
    perView.DroppedClusteredLights = droppedCount;
    if (droppedCount > 0u)
    {
        if (!perView.ClusteredLightOverflowWarned)
        {
            perView.ClusteredLightOverflowWarned = true;
            LogClusteredLightOverflow(declare.View, droppedCount, totalClusterable);
        }
    }
    else
    {
        perView.ClusteredLightOverflowWarned = false;
    }

    uint8_t* destination = static_cast<uint8_t*>(alloc.Ptr);
    std::memset(destination, 0, bytes);
    std::memcpy(destination, &uploadedCount, sizeof(uint32_t));

    // Per-light point-shadow atlas slot indexed by writeIndex; -1 when unshadowed.
    const auto cameraData = declare.Services.Views().ResolveCameraData(declare.View.id);
    const std::span<const int32_t> shadowSlotOfCluster =
        declare.Services.PointShadowSlotOfCluster(declare.View.id, worldId, cameraData);

    auto* outLights = reinterpret_cast<GPULightPacked*>(destination + kHeaderBytes);
    uint32_t writeIndex = 0;
    for (const auto& light : lights)
    {
        if (light.type == GameEngine::Components::LightType::Directional ||
            light.type == GameEngine::Components::LightType::Ambient)
            continue;
        if (writeIndex >= uploadedCount)
            break;
        GPULightPacked packed{};
        packed.type = static_cast<uint32_t>(light.type);
        packed.castsShadows = light.castsShadows;
        packed.areaShape = static_cast<uint32_t>(light.areaShape);
        packed.castsLight = light.castsLight;
        const float inner = std::clamp(light.innerAngle, 0.0f, 3.1415926f);
        const float outer = std::clamp(light.outerAngle, 0.0f, 3.1415926f);
        packed.spotCosInner = std::cos(std::min(inner, outer));
        packed.spotCosOuter = std::cos(std::max(inner, outer));
        const Mathematics::Vector3 position = ViewRelativePoint(cameraData, light.positionWS);
        packed.position[0] = position.x;
        packed.position[1] = position.y;
        packed.position[2] = position.z;
        packed.range = light.range;
        packed.directionWS[0] = light.directionWS[0];
        packed.directionWS[1] = light.directionWS[1];
        packed.directionWS[2] = light.directionWS[2];
        packed.areaRightWS[0] = light.rightWS[0];
        packed.areaRightWS[1] = light.rightWS[1];
        packed.areaRightWS[2] = light.rightWS[2];
        packed.areaUpWS[0] = light.upWS[0];
        packed.areaUpWS[1] = light.upWS[1];
        packed.areaUpWS[2] = light.upWS[2];
        packed.intensity = light.intensity;
        packed.color[0] = light.color[0];
        packed.color[1] = light.color[1];
        packed.color[2] = light.color[2];
        packed.areaWidth = std::max(light.areaWidth, 0.001f);
        packed.areaHeight = std::max(light.areaHeight, 0.001f);
        packed.areaRadius = std::max(light.areaRadius, 0.001f);
        packed.falloffMode = static_cast<float>(static_cast<uint32_t>(light.falloff));
        packed.decay = std::max(light.decay, 0.0f);
        packed.fogContribution = std::max(light.fogContribution, 0.0f);
        packed.fogDensityBoost = std::max(light.fogDensityBoost, 0.0f);
        packed.fogOriginFade = Math::Clamp01(light.fogOriginFade);
        packed.fogAnisotropy = std::clamp(light.fogAnisotropy, -0.95f, 0.95f);
        packed.shadowSlot = writeIndex < shadowSlotOfCluster.size()
                                ? shadowSlotOfCluster[writeIndex]
                                : -1;
        outLights[writeIndex++] = packed;
    }

    declare.PublishBuffer(m_BufferRef, {alloc.Buffer, alloc.Offset, bytes, /*Graph*/ {}});
}

} // namespace GameEngine::Engine::Renderer::Pipeline::Nodes

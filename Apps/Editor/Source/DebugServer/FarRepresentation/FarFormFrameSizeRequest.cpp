#include "DebugServer/FarRepresentation/FarFormFrameSizeRequest.h"

#include "Assets/FarRepresentationCache.h"

#include <format>

namespace GameEngine::Editor
{

FarFormFrameSizeRequest::FarFormFrameSizeRequest(const nlohmann::json& params)
{
    if (!params.contains("frameSize"))
        return;
    const nlohmann::json& frameSize = params["frameSize"];
    if (!frameSize.is_number_unsigned() || frameSize.get<uint64>() > kFarFormLargestFrameSize)
    {
        m_Error = std::format("frameSize must be a power of two from {} to {}, or absent for the frame size of the far "
                              "form's switch",
                              kFarFormSmallestFrameSize, kFarFormLargestFrameSize);
        return;
    }
    m_FrameSize = static_cast<uint32>(frameSize.get<uint64>());
}

} // namespace GameEngine::Editor

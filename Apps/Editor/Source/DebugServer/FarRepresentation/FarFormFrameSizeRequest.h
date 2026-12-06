#pragma once

#include "Types/Types.h"

#include <nlohmann/json.hpp>

#include <optional>
#include <string>

namespace GameEngine::Editor
{

// The `frameSize` parameter of the `bake_far_form` debug command. Absent, the bake takes the frame size of the far
// form's switch. The value is read as 64 bits and refused above kFarFormLargestFrameSize before it is narrowed, so a
// wide value never wraps into a size that the request did not name. The bake service refuses the other bad sizes.
class FarFormFrameSizeRequest
{
  public:
    // Check Error() first.
    explicit FarFormFrameSizeRequest(const nlohmann::json& params);

    // Empty when the parameter was understood; otherwise the sizes it takes.
    const std::string& Error() const { return m_Error; }

    // The frame size that the request names; empty when it names none. Only meaningful while Error() is empty.
    std::optional<uint32> FrameSize() const { return m_FrameSize; }

  private:
    std::optional<uint32> m_FrameSize;
    std::string m_Error;
};

} // namespace GameEngine::Editor

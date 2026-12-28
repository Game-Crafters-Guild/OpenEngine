#pragma once

#include "Video/VideoWriter.h"

#include <string>
#include <string_view>

namespace GameEngine::Video
{

/// The error text for a video encoder that did not open. `openResult` is the media library's
/// error code from the open. A Media Foundation encoder that must use hardware fails in two ways:
/// the machine has no hardware encoder, or a hardware encoder refuses this recording.
std::string DescribeVideoEncoderOpenFailure(std::string_view encoderName,
                                            VideoCodec codec,
                                            int openResult,
                                            bool requireHardwareAcceleration);

} // namespace GameEngine::Video

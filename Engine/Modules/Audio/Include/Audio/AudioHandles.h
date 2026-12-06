#pragma once

#include "Types/Handle.h"

namespace GameEngine::Audio
{

struct AudioEmitterTag
{
};
struct AudioClipTag
{
};

/// A playing voice. A default handle is none. The handle of a voice that ended names no later voice in its slot
/// until 4,294,967,295 more sounds play there.
using AudioEmitterHandle = Handle<AudioEmitterTag>;
/// A clip that the audio system resolved from an asset. A default handle is none.
using AudioClipHandle = Handle<AudioClipTag>;

} // namespace GameEngine::Audio

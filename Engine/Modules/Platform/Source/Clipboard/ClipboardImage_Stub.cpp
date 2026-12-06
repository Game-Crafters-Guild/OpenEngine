#include "Platform/Clipboard.h"

namespace GameEngine::Platform
{

// Every platform but Windows: their clipboard sources carry text only.
ClipboardImage ReadClipboardImage(std::size_t /*maxBytes*/)
{
    return {ClipboardImageStatus::NotSupported, {}};
}

} // namespace GameEngine::Platform

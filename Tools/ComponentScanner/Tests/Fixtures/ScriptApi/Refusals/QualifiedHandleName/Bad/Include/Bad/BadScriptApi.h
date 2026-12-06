#pragma once

// A refused declaration. Never compiled: the scanner reads it.

namespace GameEngine::Bad
{

/// A sound voice.
// @ge-script-handle
using Audio::Voice = StrongHandle<VoiceTag>;

} // namespace GameEngine::Bad

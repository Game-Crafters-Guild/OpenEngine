#pragma once

#include "AgentCallPieces.h"

#include <cstdint>

namespace GameEngine
{
class UIElement;

/// Where a call's pieces are drawn.
enum class AgentCallPieceSurface : uint8_t
{
    /// A row's summary: the row's words, entity links in its face.
    Summary,
    /// A Details line: the script face, keys muted, values a step brighter.
    Details,
};

/// Replaces `row`'s children with `pieces`: an entity is the editor's entity link (a missing one is
/// its muted text), a vector its components with muted axis labels. Pieces that read together
/// (a "," with the piece before it, a "·" with the piece after it, a key with its vector) stay on one line.
void ShowAgentCallPieces(UIElement& row, const AgentCallPieces& pieces, AgentCallPieceSurface surface);
} // namespace GameEngine

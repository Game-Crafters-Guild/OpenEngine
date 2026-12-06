#pragma once

#include "WebComponentModel.h"

#include <string>

namespace GameEngine::ComponentScanner
{

// Writes the web library's components.d.ts: per component that is not engine-internal, an
// interface with camelCase fields and a token `ComponentType<Name>`, with `& NoAdd` when
// WebComponent::NoAdd is set; one string union per enum a field uses.
namespace DtsEmitter
{
// ComponentType, NoAdd and the view types are imported from opengine.d.ts, only those used. An
// entity field is `Entity | null`, a 64-bit integer bigint, a float array of extent 2, 3, 4, 9
// or 16 a tuple, any other array T[].
std::string Emit(const WebComponentModel& model);
}

} // namespace GameEngine::ComponentScanner

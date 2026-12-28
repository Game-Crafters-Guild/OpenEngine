#pragma once

#include "Particles/Assets/ParticleSheet/ParticleSheetDocument.h"

#include <string>
#include <string_view>

namespace GameEngine::Particles
{

/// Reads the JSON form of a Particle Sheet. Refuses an unknown key, a missing light map, a value out of
/// range and a source this engine does not know; `error` then states the fix and `output` is untouched.
bool ParseParticleSheet(std::string_view text, ParticleSheetDocument& output, std::string& error);

/// Writes the JSON form of `document`, two spaces per level, with this engine's version.
std::string SerializeParticleSheet(const ParticleSheetDocument& document);

/// The name a document uses for `packing`.
std::string_view ParticleSheetPackingName(ParticleSheetPacking packing);

/// The words a user reads for `packing`, in the Editor and in the detection's reasons.
std::string_view ParticleSheetPackingLabel(ParticleSheetPacking packing);

} // namespace GameEngine::Particles

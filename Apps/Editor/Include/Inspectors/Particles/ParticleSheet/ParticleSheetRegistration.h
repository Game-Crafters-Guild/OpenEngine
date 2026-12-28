#pragma once

#include <string_view>

namespace GameEngine::ParticleInspectors
{
/// The create item's place in the Assets panel's context menu; the notices that ask for a sheet name it.
inline constexpr std::string_view kCreateParticleSheetItemPath = "Create/Particle Sheet from Textures";

/// Registers the Particle Sheet's asset inspector: its textures, the packing of its light maps, its grid and its
/// contrast, each edit one undo step that rewrites the file.
void RegisterParticleSheetInspector();

/// Registers the asset menu item Create > Particle Sheet from Textures. On two or three selected textures it writes a
/// Particle Sheet next to them as one undo step; the names and the alpha of the textures give the roles and channels.
void RegisterParticleSheetCreation();
} // namespace GameEngine::ParticleInspectors

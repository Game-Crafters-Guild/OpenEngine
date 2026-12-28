#pragma once

// One skeleton serves every skinned mesh of a model file. When a mesh binds a joint otherwise than that skeleton
// does, the glTF and FBX loaders use these to move the mesh into the skeleton's bind, where one move explains it.
// The glTF loader also moves a skin's meshes to where its rest pose draws them, where one placement explains it.

#include "Mathematics/Matrix4x4.h"
#include "Types/Types.h"

#include <span>

namespace GameEngine
{

struct Mesh;

// Folded into a file's parse-options hash when its import moves a skinned mesh into the skeleton's bind, so the
// cooked LODs and far forms of the old vertices are not read for it.
inline constexpr uint8 kSkinBindsRebasedSalt = 2u;

// Folded into a file's parse-options hash when its import moves the skinned meshes to their rest placement. Its
// value differs from every other salt of the glTF loader.
inline constexpr uint8 kSkinPlacedAtRestSalt = 5u;

// One joint that both the skeleton and a mesh bind: the two inverse bind matrices, in engine axes.
struct SkinBindPair
{
    Mathematics::Matrix4x4 Skeleton;
    Mathematics::Matrix4x4 Mesh;
};

enum class SkinBindFit : uint8
{
    Same,        // every mesh bind is within 1e-4 of the skeleton's (relative to the matrix's largest entry)
    Rebased,     // one rigid or uniformly scaled move D, the same for every pair, gives Skeleton * D = Mesh
    Unexplained, // no such move
};

struct SkinBindMatch
{
    SkinBindFit Fit = SkinBindFit::Same;
    Mathematics::Matrix4x4 Rebase; // D on Rebased, else the identity
};

// How the mesh binds of `pairs` meet the skeleton's.
SkinBindMatch MatchSkinBinds(std::span<const SkinBindPair> pairs);

// How the rest palette of a skin (World * InverseBind of each joint, column-major, 16 floats a joint) places its
// meshes: Same when every joint agrees with the identity, Rebased with P when every joint agrees with one finite,
// invertible affine P (the first joint's), else Unexplained. "Agree" is the bind tolerance of MatchSkinBinds.
SkinBindMatch MatchRestPlacement(std::span<const float> restPalette);

// Moves the bind-pose geometry of `mesh` by `rebase` (an invertible affine move): positions, position deltas and
// bounds by the whole move. A rotation times a positive uniform scale turns normals, tangents and their deltas by
// its rotation. Any other move takes normals by its inverse transpose and tangents by itself, back to unit length
// with their deltas; a mirror also turns the winding of every level and the tangents' handedness.
void RebaseSkinnedMesh(Mesh& mesh, const Mathematics::Matrix4x4& rebase);

} // namespace GameEngine

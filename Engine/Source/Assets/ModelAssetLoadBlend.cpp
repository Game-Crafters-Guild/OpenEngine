// .blend file importer.
//
// Mirrors `ModelAssetLoadFbx.cpp` in shape:
//   - One unnamed-namespace block of converters at the top (they take an
//     AxisConversion from MakeEngineConversion).
//   - `ModelAsset::LoadFromBlendData` walks the parsed fbtBlend scene graph,
//     classifies Object datablocks (Mesh / Armature), builds engine
//     `SkeletonData` from the Armature hierarchy, and emits a `Mesh` per
//     material slot.
//
// Coordinate conversion is ModelImport::MakeEngineConversion(
// BlendImport::SourceConversion(), opts.Axis). Blend source is +X right, +Y
// forward, +Z up; default Mirror X is the B_to_E map (x,y,z)->(-x,z,y).
// Bake/mirrors are inspector kv, same as FBX/glTF. All axis fixups go
// through the helpers below.

#include "Assets/ModelAsset.h"
#include "Assets/AnimationClip.h"
#include "Assets/FbxLoaderOptions.h"
#include "ModelAxisConversion.h"
#include "BlendAxisConversion.h"
#include "Logger/Logger.h"

#include "ECSModules/Rendering/SkeletonStore.h"
#include "Animation/Skeleton/SkeletonData.h"
#include "Mathematics/Interpolation.h"
#include "Mathematics/Matrix4x4.h"
#include "Mathematics/MatrixOps.h"
#include "Mathematics/Quaternion.h"
#include "Mathematics/Vector3.h"
#include "Types/FlatMap.h"
#include "Types/PathUtils.h"
#include "Types/StringId.h"
#include "Types/Types.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <limits>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <vector>

#if defined(GE_HAVE_FBTBLEND)
// Keep the vendored header's narrowing warnings at the include boundary.
#  if defined(_MSC_VER)
#    pragma warning(push)
#    pragma warning(disable: 4244)
#    pragma warning(disable: 4267)
#    pragma warning(disable: 4305)
#    pragma warning(disable: 4309)
#    pragma warning(disable: 4838)
#    pragma warning(disable: 4996)
#  elif defined(__clang__)
#    pragma clang diagnostic push
#    pragma clang diagnostic ignored "-Wshorten-64-to-32"
#  endif
#  include "fbtBlend.h"
#  if defined(_MSC_VER)
#    pragma warning(pop)
#  elif defined(__clang__)
#    pragma clang diagnostic pop
#  endif
#endif

namespace GameEngine
{

#if defined(GE_HAVE_FBTBLEND)

// Defined in Engine/Source/ThirdParty/fbtBlend/fbtBlend.cpp, where fbtBinTables is complete.
FBTtype FindBlendMemoryTypeId(fbtFile& file, const char* name);

namespace
{

// Blender Object.type DNA enum values (stable across versions).
// See `source/blender/makesdna/DNA_object_types.h` upstream.
constexpr short kOB_EMPTY    = 0;
constexpr short kOB_MESH     = 1;
constexpr short kOB_ARMATURE = 25;

// Blender Material DNA enum values from `DNA_material_types.h`.
constexpr char kBlendMethodClip = 3;
constexpr char kBlendMethodBlend = 5;
constexpr char kSurfaceRenderMethodForward = 1;
constexpr int kBlender280Version = 280;

constexpr float kDefaultDiffuseChannel = 0.8f;
constexpr float kDefaultSpecularChannel = 0.2f;
constexpr float kDefaultShininess = 32.0f;
constexpr float kDefaultRoughness = 0.5f;
constexpr float kDefaultAlphaCutoff = 0.5f;

// Blender's linear unit is metres natively (no cm->m conversion like FBX).
constexpr float kBlenderUnitScale = 1.0f;

// ---------------------------------------------------------------
// The four canonical converters: one helper per conversion kind, no variants.
// ---------------------------------------------------------------

Mathematics::Vector3 ConvertBlendVec3Position(const Mathematics::Vector3& source, float unitScale,
                                              const ModelImport::AxisConversion& conversion)
{
    const ModelImport::Vec3 converted =
        ModelImport::ConvertVec3({source.x, source.y, source.z}, conversion, unitScale);
    return Mathematics::Vector3(converted.x, converted.y, converted.z);
}

// Convert a Blender-space quaternion into engine space through ModelImport::ConvertQuat.
Mathematics::Quaternion ConvertBlendQuat(const Mathematics::Quaternion& source,
                                         const ModelImport::AxisConversion& conversion)
{
    const glm::quat& raw = source.GetGLM();
    const ModelImport::Quat converted = ModelImport::ConvertQuat({raw.x, raw.y, raw.z, raw.w}, conversion);
    return Mathematics::Quaternion(converted.w, converted.x, converted.y, converted.z);
}

Mathematics::Vector3 ConvertBlendVec3Scale(const Mathematics::Vector3& source,
                                           const ModelImport::AxisConversion& conversion)
{
    const ModelImport::Vec3 converted = ModelImport::ConvertScale({source.x, source.y, source.z}, conversion);
    return Mathematics::Vector3(converted.x, converted.y, converted.z);
}

// Boundary: write engine vectors and quaternions into raw float fields on Vertex and AnimKeyframe.
void StoreVec3(const Mathematics::Vector3& value, std::span<float, 3> outXYZ)
{
    outXYZ[0] = value.x;
    outXYZ[1] = value.y;
    outXYZ[2] = value.z;
}

void StoreQuatXYZW(const Mathematics::Quaternion& value, std::span<float, 4> outXYZW)
{
    const glm::quat& raw = value.GetGLM();
    outXYZW[0] = raw.x;
    outXYZW[1] = raw.y;
    outXYZW[2] = raw.z;
    outXYZW[3] = raw.w;
}

Mathematics::Quaternion NormalizeQuatOrKeep(const Mathematics::Quaternion& quat)
{
    constexpr float kMinQuatLengthSquared = 1e-12f;
    const glm::quat& raw = quat.GetGLM();
    if (glm::dot(raw, raw) > kMinQuatLengthSquared)
        return quat.Normalized();
    return quat;
}

// Boundary: Blender DNA stores Bone::arm_mat as row-major float[4][4] with translation in row 3;
// ModelImport::ConvertAffine takes row-major float[3][3] and writes column-major float[16].
Mathematics::Matrix4x4 ConvertBlendMatrixToTargetSpace(const float source[4][4], float unitScale,
                                                       const ModelImport::AxisConversion& conversion)
{
    const float source3x3[3][3] = {
        {source[0][0], source[0][1], source[0][2]},
        {source[1][0], source[1][1], source[1][2]},
        {source[2][0], source[2][1], source[2][2]},
    };
    Mathematics::Matrix4x4 converted;
    ModelImport::ConvertAffine(source3x3, source[3][0], source[3][1], source[3][2],
                               conversion, unitScale, converted.Data());
    return converted;
}

Mathematics::Matrix4x4 InvertOrIdentity(const Mathematics::Matrix4x4& matrix)
{
    constexpr float kMinDeterminant = 1e-20f;
    const float determinant = glm::determinant(matrix.GetGLM());
    if (!std::isfinite(determinant) || std::fabs(determinant) < kMinDeterminant)
        return Mathematics::Matrix4x4::Identity();
    return Mathematics::Inverse(matrix);
}

struct RestTransformTRS
{
    Mathematics::Vector3 Translation;
    Mathematics::Quaternion Rotation = Mathematics::Quaternion::Identity();
    Mathematics::Vector3 Scale{1.0f, 1.0f, 1.0f};
};

// Decompose a column-major affine rest matrix into translation, unit rotation, and per-axis scale.
RestTransformTRS DecomposeRestTRS(const Mathematics::Matrix4x4& matrix)
{
    constexpr float kMinScale = 1e-8f;
    RestTransformTRS result;
    result.Translation = Mathematics::Vector3(matrix[3].x, matrix[3].y, matrix[3].z);

    const Mathematics::Vector3 axisX(matrix[0].x, matrix[0].y, matrix[0].z);
    const Mathematics::Vector3 axisY(matrix[1].x, matrix[1].y, matrix[1].z);
    const Mathematics::Vector3 axisZ(matrix[2].x, matrix[2].y, matrix[2].z);

    const float rawScaleX = axisX.Length();
    const float rawScaleY = axisY.Length();
    const float rawScaleZ = axisZ.Length();
    const float scaleX = rawScaleX < kMinScale ? 1.0f : rawScaleX;
    const float scaleY = rawScaleY < kMinScale ? 1.0f : rawScaleY;
    const float scaleZ = rawScaleZ < kMinScale ? 1.0f : rawScaleZ;
    result.Scale = Mathematics::Vector3(scaleX, scaleY, scaleZ);

    if (rawScaleX < kMinScale || rawScaleY < kMinScale || rawScaleZ < kMinScale)
    {
        result.Rotation = Mathematics::Quaternion::Identity();
        return result;
    }

    const glm::mat3 rotationMatrix(
        glm::vec3(axisX / scaleX),
        glm::vec3(axisY / scaleY),
        glm::vec3(axisZ / scaleZ));
    result.Rotation = Mathematics::Quaternion(glm::quat_cast(rotationMatrix)).Normalized();
    return result;
}

// Strip Blender's two-character ID name prefix ("OB", "ME", "AR", "MA", ...).
// DNA ID.name holds `<TT><name>\0` in a fixed `sizeof(Blender::ID::name)` buffer.
std::string StripIdPrefix(const char* idName)
{
    if (!idName) return {};
    const size_t length = strnlen(idName, sizeof(Blender::ID::name));
    if (length < 2) return std::string(idName, length);
    return std::string(idName + 2, length - 2);
}

float FiniteOr(float value, float fallback)
{
    return std::isfinite(value) ? value : fallback;
}

ImportedMaterialData MakeDefaultBlendMaterial()
{
    ImportedMaterialData material{};
    material.Name = "DefaultMaterial";
    material.DiffuseColor[0] = kDefaultDiffuseChannel;
    material.DiffuseColor[1] = kDefaultDiffuseChannel;
    material.DiffuseColor[2] = kDefaultDiffuseChannel;
    material.DiffuseColor[3] = 1.0f;
    material.SpecularColor[0] = kDefaultSpecularChannel;
    material.SpecularColor[1] = kDefaultSpecularChannel;
    material.SpecularColor[2] = kDefaultSpecularChannel;
    material.Shininess = kDefaultShininess;
    material.Metallic = 0.0f;
    material.Roughness = kDefaultRoughness;
    material.AlphaMode = AlphaMode::Opaque;
    material.AlphaCutoff = kDefaultAlphaCutoff;
    return material;
}

// Convert a Blender Material datablock into ImportedMaterialData.
// Blender 4.2+ stores surface_render_method; Blender 2.8-4.1 stores blend_method.
ImportedMaterialData ConvertBlendMaterial(const Blender::Material& source,
                                          int fileVersion,
                                          uint32 fallbackIndex)
{
    ImportedMaterialData material = MakeDefaultBlendMaterial();
    const std::string strippedName = StripIdPrefix(source.id.name);
    material.Name = strippedName.empty()
        ? ("Material_" + std::to_string(fallbackIndex))
        : strippedName;

    material.DiffuseColor[0] = std::max(0.0f, FiniteOr(source.r, kDefaultDiffuseChannel));
    material.DiffuseColor[1] = std::max(0.0f, FiniteOr(source.g, kDefaultDiffuseChannel));
    material.DiffuseColor[2] = std::max(0.0f, FiniteOr(source.b, kDefaultDiffuseChannel));
    const float rawAlpha = fileVersion < kBlender280Version ? source.alpha : source.a;
    material.DiffuseColor[3] = Math::Clamp01(FiniteOr(rawAlpha, 1.0f));

    material.Metallic = Math::Clamp01(FiniteOr(source.metallic, 0.0f));
    material.Roughness = Math::Clamp01(FiniteOr(source.roughness, kDefaultRoughness));

    if (source.surface_render_method == kSurfaceRenderMethodForward ||
        source.blend_method == kBlendMethodBlend)
    {
        material.AlphaMode = AlphaMode::Blend;
    }
    else if (source.blend_method == kBlendMethodClip)
    {
        material.AlphaMode = AlphaMode::Mask;
        material.AlphaCutoff = Math::Clamp01(FiniteOr(source.alpha_threshold, kDefaultAlphaCutoff));
    }
    else
    {
        material.AlphaMode = AlphaMode::Opaque;
    }

    return material;
}

struct BlendChunkLengthEntry
{
    const void* Block = nullptr;
    size_t Bytes = 0;
};

using BlendChunkLengthList = std::vector<BlendChunkLengthEntry>;
using BlendMaterialAddressList = std::vector<const Blender::Material*>;

// Index parsed fbtBlend chunks by linked memory address so array and datablock reads stay in bounds.
BlendChunkLengthList BuildBlendChunkLengthList(const fbtList& chunks)
{
    BlendChunkLengthList chunkLengths;
    for (const fbtFile::MemoryChunk* node = reinterpret_cast<const fbtFile::MemoryChunk*>(chunks.first);
         node != nullptr;
         node = node->m_next)
    {
        if (node->m_newBlock != nullptr)
            chunkLengths.push_back({node->m_newBlock, static_cast<size_t>(node->m_chunk.m_len)});
    }
    std::sort(chunkLengths.begin(), chunkLengths.end(),
              [](const BlendChunkLengthEntry& lhs, const BlendChunkLengthEntry& rhs)
              {
                  return std::less<const void*>{}(lhs.Block, rhs.Block);
              });
    return chunkLengths;
}

size_t FindChunkBytes(const BlendChunkLengthList& chunkLengths, const void* block)
{
    if (block == nullptr)
        return 0;
    const auto it = std::lower_bound(
        chunkLengths.begin(), chunkLengths.end(), block,
        [](const BlendChunkLengthEntry& entry, const void* key)
        {
            return std::less<const void*>{}(entry.Block, key);
        });
    if (it == chunkLengths.end() || it->Block != block)
        return 0;
    return it->Bytes;
}

constexpr FBTtype kInvalidBlendTypeId = static_cast<FBTtype>(-1);

// Collect converted Material datablock addresses from the parser chunk list
// whose block code is MA, whose memory struct type is Material, and whose
// linked length holds a full Blender::Material.
BlendMaterialAddressList BuildValidBlendMaterials(const fbtList& chunks, FBTtype materialTypeId)
{
    constexpr FBTuint32 kMaterialChunkCode = static_cast<FBTuint32>(FBT_ID2('M', 'A'));
    BlendMaterialAddressList validMaterials;
    if (materialTypeId == kInvalidBlendTypeId)
        return validMaterials;
    for (const fbtFile::MemoryChunk* node =
             reinterpret_cast<const fbtFile::MemoryChunk*>(chunks.first);
         node != nullptr;
         node = node->m_next)
    {
        if (node->m_newBlock != nullptr &&
            (node->m_flag & fbtFile::MemoryChunk::BLK_CONVERTED) != 0 &&
            node->m_chunk.m_code == kMaterialChunkCode &&
            node->m_newTypeId == materialTypeId &&
            static_cast<size_t>(node->m_chunk.m_len) >= sizeof(Blender::Material))
        {
            validMaterials.push_back(reinterpret_cast<const Blender::Material*>(node->m_newBlock));
        }
    }
    std::sort(validMaterials.begin(), validMaterials.end(), std::less<const Blender::Material*>{});
    return validMaterials;
}

bool IsValidBlendMaterial(const BlendMaterialAddressList& validMaterials,
                          const Blender::Material* material)
{
    return material != nullptr &&
           std::binary_search(validMaterials.begin(), validMaterials.end(),
                              material, std::less<const Blender::Material*>{});
}

// Resolve a material slot from the owning Object when linked to object data,
// otherwise from the Mesh datablock. Returns null for empty, out-of-range, or invalid targets.
const Blender::Material* ResolveSlotMaterial(const Blender::Mesh* meshData,
                                             const Blender::Object* meshOwner,
                                             int slot,
                                             const BlendChunkLengthList& chunkLengths,
                                             const BlendMaterialAddressList& validMaterials)
{
    if (slot < 0)
        return nullptr;

    const size_t slotIndex = static_cast<size_t>(slot);
    if (meshOwner != nullptr && slot < meshOwner->totcol && meshOwner->matbits != nullptr)
    {
        const size_t matbitsBytes = FindChunkBytes(chunkLengths, meshOwner->matbits);
        if (slotIndex < matbitsBytes && meshOwner->matbits[slotIndex] != 0)
        {
            const size_t ownerSlots = FindChunkBytes(chunkLengths, meshOwner->mat) / sizeof(Blender::Material*);
            if (meshOwner->mat != nullptr && slotIndex < ownerSlots)
            {
                const Blender::Material* candidate = meshOwner->mat[slotIndex];
                return IsValidBlendMaterial(validMaterials, candidate) ? candidate : nullptr;
            }
            return nullptr;
        }
    }

    if (meshData == nullptr || slot >= meshData->totcol || meshData->mat == nullptr)
        return nullptr;

    const size_t meshSlots = FindChunkBytes(chunkLengths, meshData->mat) / sizeof(Blender::Material*);
    if (slotIndex >= meshSlots)
        return nullptr;
    const Blender::Material* candidate = meshData->mat[slotIndex];
    return IsValidBlendMaterial(validMaterials, candidate) ? candidate : nullptr;
}

// Deduplicates imported Blender materials by datablock address and creates one
// shared default opaque material when a mesh has no material or an empty/invalid slot.
struct BlendMaterialTable
{
    Vector<ImportedMaterialData>& Materials;
    const BlendMaterialAddressList& ValidMaterials;
    FlatMap<const Blender::Material*, uint32> MaterialIndices;
    std::optional<uint32> DefaultMaterialIndex;
    int FileVersion = 0;

    uint32 Resolve(const Blender::Material* source)
    {
        if (!IsValidBlendMaterial(ValidMaterials, source))
        {
            if (!DefaultMaterialIndex.has_value())
            {
                DefaultMaterialIndex = static_cast<uint32>(Materials.size());
                Materials.push_back(MakeDefaultBlendMaterial());
            }
            return *DefaultMaterialIndex;
        }
        if (const uint32* existing = MaterialIndices.Find(source))
            return *existing;
        const uint32 index = static_cast<uint32>(Materials.size());
        Materials.push_back(ConvertBlendMaterial(*source, FileVersion, index));
        MaterialIndices.InsertOrAssign(source, index);
        return index;
    }
};

// Walk a fbtList of Bone* and recursively flatten into a parent-indexed
// SkeletonData. Returns the number of bones added to the output arrays.
struct BoneAccumulator
{
    std::vector<int32>& Parent;
    std::vector<float>& RestTranslation;
    std::vector<float>& RestRotation;
    std::vector<float>& RestScale;
    std::vector<float>& RestLocalMatrix;
    std::vector<float>& InverseBind;
    std::vector<float>& BindPose;
    std::vector<std::string>& BoneNames;
    FlatMap<const Blender::Bone*, uint32>& BoneToIndex;
    float UnitScale;
    const ModelImport::AxisConversion* Conv = nullptr;
};

void AccumulateBoneSubtree(BoneAccumulator& acc,
                           const Blender::Bone* bone,
                           int32 parentIndex)
{
    if (!bone) return;

    const uint32 index = static_cast<uint32>(acc.Parent.size());
    acc.BoneToIndex.InsertOrAssign(bone, index);
    acc.Parent.push_back(parentIndex);

    // Bone::arm_mat is the bone's armature-space rest transform as row-major float[4][4].
    const Mathematics::Matrix4x4 armMatrix =
        ConvertBlendMatrixToTargetSpace(bone->arm_mat, acc.UnitScale, *acc.Conv);

    // InverseBind maps mesh-local vertices into bone-local space: inverse(armWorld).
    const Mathematics::Matrix4x4 inverseBindMatrix = InvertOrIdentity(armMatrix);

    // SkeletonData stores BindPose and InverseBind as flat column-major float[16] runs.
    acc.BindPose.insert(acc.BindPose.end(), armMatrix.Data(), armMatrix.Data() + 16);
    acc.InverseBind.insert(acc.InverseBind.end(), inverseBindMatrix.Data(), inverseBindMatrix.Data() + 16);

    // Local rest matrix relative to parent: local = inverse(parent.armWorld) * armWorld.
    Mathematics::Matrix4x4 localMatrix = armMatrix;
    if (parentIndex >= 0)
    {
        const Mathematics::Matrix4x4 parentInverseBind =
            Mathematics::Matrix4x4::FromColumnMajor(acc.InverseBind.data() + static_cast<size_t>(parentIndex) * 16u);
        localMatrix = parentInverseBind * armMatrix;
    }
    acc.RestLocalMatrix.insert(acc.RestLocalMatrix.end(), localMatrix.Data(), localMatrix.Data() + 16);

    // Decompose local matrix to TRS for sample-time channel application.
    const RestTransformTRS restTrs = DecomposeRestTRS(localMatrix);
    const glm::quat& restQuat = restTrs.Rotation.GetGLM();
    acc.RestTranslation.push_back(restTrs.Translation.x);
    acc.RestTranslation.push_back(restTrs.Translation.y);
    acc.RestTranslation.push_back(restTrs.Translation.z);
    acc.RestRotation.push_back(restQuat.x);
    acc.RestRotation.push_back(restQuat.y);
    acc.RestRotation.push_back(restQuat.z);
    acc.RestRotation.push_back(restQuat.w);
    acc.RestScale.push_back(restTrs.Scale.x);
    acc.RestScale.push_back(restTrs.Scale.y);
    acc.RestScale.push_back(restTrs.Scale.z);

    acc.BoneNames.emplace_back(bone->name);

    // Recurse children.
    for (const Blender::Bone* child = static_cast<const Blender::Bone*>(bone->childbase.first);
         child != nullptr;
         child = child->next)
    {
        AccumulateBoneSubtree(acc, child, static_cast<int32>(index));
    }
}

// Find the Object that hosts a given Mesh datablock (the mesh-Object that
// has `Object.data == mesh`). Used to resolve mesh -> armature link via the
// mesh-Object's parent.
const Blender::Object* FindMeshOwnerObject(const fbtList& objectList, const Blender::Mesh* mesh)
{
    for (const Blender::Object* obj = reinterpret_cast<const Blender::Object*>(objectList.first);
         obj != nullptr;
         obj = reinterpret_cast<const Blender::Object*>(obj->id.next))
    {
        if (obj->type == kOB_MESH && obj->data == mesh)
            return obj;
    }
    return nullptr;
}

// Boundary: read a vertex position from Blender DNA MVert::co or flat float3 attribute storage.
Mathematics::Vector3 ReadBlendVertexPosition(const Blender::MVert* meshVerts,
                                             std::span<const float> attributePositions,
                                             int vertexIndex)
{
    if (meshVerts != nullptr)
    {
        return Mathematics::Vector3(meshVerts[vertexIndex].co[0],
                                    meshVerts[vertexIndex].co[1],
                                    meshVerts[vertexIndex].co[2]);
    }
    const size_t base = static_cast<size_t>(vertexIndex) * 3u;
    if (base + 2u < attributePositions.size())
    {
        return Mathematics::Vector3(attributePositions[base + 0u],
                                    attributePositions[base + 1u],
                                    attributePositions[base + 2u]);
    }
    return Mathematics::Vector3(0.0f, 0.0f, 0.0f);
}

void AddVertexInfluence(uint16_t* jointOut, float* weightOut, uint32 boneIndex, float w)
{
    if (w <= 1e-8f) return;

    int smallest = 0;
    for (int k = 1; k < 4; ++k)
    {
        if (weightOut[k] < weightOut[smallest])
            smallest = k;
    }
    const float sum = weightOut[0] + weightOut[1] + weightOut[2] + weightOut[3];
    if (sum < 1e-6f)
    {
        for (int k = 0; k < 4; ++k)
        {
            if (weightOut[k] < 1e-6f)
            {
                jointOut[k] = static_cast<uint16_t>(boneIndex);
                weightOut[k] = w;
                return;
            }
        }
    }
    if (w > weightOut[smallest])
    {
        jointOut[smallest] = static_cast<uint16_t>(boneIndex);
        weightOut[smallest] = w;
    }
}

void NormalizeWeights(float* w)
{
    const float sum = w[0] + w[1] + w[2] + w[3];
    if (sum > 1e-6f)
    {
        const float inv = 1.0f / sum;
        w[0] *= inv;
        w[1] *= inv;
        w[2] *= inv;
        w[3] *= inv;
    }
    else
    {
        w[0] = 1.0f;
        w[1] = w[2] = w[3] = 0.0f;
    }
}

// ---------------------------------------------------------------
// Action extraction (Phase B3).
//
// Blender stores per-bone animation as a list of `FCurve` records on a
// `bAction` datablock. Each FCurve has an `rna_path` like
// `pose.bones["Hips"].location`, an `array_index` (which channel of the
// vector), and a `bezt[]` array of Bezier triples. The job of this section
// is to walk the FCurves, group them by (boneName, propertyKind), bake the
// keyframe samples to engine-space TRS keys, and emit one AnimChannel per
// (bone, path) tuple.
// ---------------------------------------------------------------

// Blender rotation_mode values from `DNA_action_types.h`. Stable across
// versions; we mirror the canonical enum here so we don't have to drag in
// extra fbtBlend headers.
//
//   ROT_MODE_QUAT      = 0
//   ROT_MODE_XYZ       = 1
//   ROT_MODE_XZY       = 2
//   ROT_MODE_YXZ       = 3
//   ROT_MODE_YZX       = 4
//   ROT_MODE_ZXY       = 5
//   ROT_MODE_ZYX       = 6
//   ROT_MODE_AXISANGLE = -1
constexpr short kRotModeQuat       = 0;
constexpr short kRotModeAxisAngle  = -1;

// What kind of property this FCurve drives.
enum class BlendFCurveProp
{
    Location,
    RotationQuaternion,
    RotationEuler,
    RotationAxisAngle,
    Scale,
    Unsupported,
};

struct BlendFCurveBinding
{
    std::string BoneName;
    BlendFCurveProp Prop = BlendFCurveProp::Unsupported;
};

// Parse `pose.bones["BoneName"].location` and friends. We accept either
// double-quoted or single-quoted bone names (Blender writes double quotes;
// being permissive here costs nothing).
//
// Returns Unsupported when the path doesn't target a pose-bone property
// we know how to handle.
BlendFCurveBinding ParseRnaPath(const char* rnaPath)
{
    BlendFCurveBinding out;
    if (!rnaPath) return out;

    constexpr const char* kPrefix = "pose.bones[";
    constexpr size_t kPrefixLen = 11; // strlen("pose.bones[")
    if (std::strncmp(rnaPath, kPrefix, kPrefixLen) != 0)
        return out;

    const char* cursor = rnaPath + kPrefixLen;
    if (*cursor != '"' && *cursor != '\'')
        return out;
    const char quote = *cursor++;
    const char* nameBegin = cursor;
    while (*cursor && *cursor != quote)
        ++cursor;
    if (*cursor != quote)
        return out;
    out.BoneName.assign(nameBegin, static_cast<size_t>(cursor - nameBegin));
    ++cursor; // consume closing quote
    if (*cursor != ']') return out;
    ++cursor; // consume ']'
    if (*cursor != '.') return out;
    ++cursor; // consume '.'

    if (std::strcmp(cursor, "location") == 0)
        out.Prop = BlendFCurveProp::Location;
    else if (std::strcmp(cursor, "rotation_quaternion") == 0)
        out.Prop = BlendFCurveProp::RotationQuaternion;
    else if (std::strcmp(cursor, "rotation_euler") == 0)
        out.Prop = BlendFCurveProp::RotationEuler;
    else if (std::strcmp(cursor, "rotation_axis_angle") == 0)
        out.Prop = BlendFCurveProp::RotationAxisAngle;
    else if (std::strcmp(cursor, "scale") == 0)
        out.Prop = BlendFCurveProp::Scale;
    else
        out.Prop = BlendFCurveProp::Unsupported;

    return out;
}

// Sample an FCurve at the given frame value. v1 (per plan-blender §3) does
// "baked Bezier" — sample at each existing knot using the knot's stored
// value, with linear interpolation between knots. Proper Bezier handle
// evaluation is a B3.1 follow-up; this avoids inventing a curve solver
// while keeping the imported clip indistinguishable from a CYCLES-baked
// clip on linear segments (the common case in artist files).
struct BezKey
{
    float Time;   // seconds (frame / fps)
    float Value;
};

// Extract the (time, value) of every knot of an FCurve. BezTriple stores
// the knot at vec[1] (vec[0] is the left handle, vec[2] is the right).
void ExtractFCurveKnots(const Blender::FCurve* fc, float fps, std::vector<BezKey>& outKnots)
{
    outKnots.clear();
    if (!fc || !fc->bezt || fc->totvert <= 0 || fps <= 0.0f) return;
    outKnots.reserve(static_cast<size_t>(fc->totvert));
    const float invFps = 1.0f / fps;
    for (int i = 0; i < fc->totvert; ++i)
    {
        const Blender::BezTriple& bt = fc->bezt[i];
        BezKey k;
        k.Time  = bt.vec[1][0] * invFps;
        k.Value = bt.vec[1][1];
        outKnots.push_back(k);
    }
    std::sort(outKnots.begin(), outKnots.end(),
              [](const BezKey& a, const BezKey& b) { return a.Time < b.Time; });
}

float SampleKnotsLinear(const std::vector<BezKey>& knots, float t)
{
    if (knots.empty()) return 0.0f;
    if (t <= knots.front().Time) return knots.front().Value;
    if (t >= knots.back().Time)  return knots.back().Value;
    // Binary search for the segment.
    size_t lo = 0;
    size_t hi = knots.size() - 1;
    while (lo + 1 < hi)
    {
        const size_t mid = (lo + hi) / 2;
        if (knots[mid].Time <= t) lo = mid;
        else hi = mid;
    }
    const float t0 = knots[lo].Time;
    const float t1 = knots[lo + 1].Time;
    const float v0 = knots[lo].Value;
    const float v1 = knots[lo + 1].Value;
    if (t1 <= t0) return v0;
    const float u = (t - t0) / (t1 - t0);
    return v0 + (v1 - v0) * u;
}

// Convert Blender Euler angles (radians) in the bone's rotation_mode order to a quaternion.
// ROT_MODE_<ABC> applies A, then B, then C (qC * qB * qA).
Mathematics::Quaternion EulerToQuatBlender(const Mathematics::Vector3& euler, short rotMode)
{
    const Mathematics::Quaternion rotX =
        Mathematics::Quaternion::FromAxisAngle(Mathematics::Vector3(1.0f, 0.0f, 0.0f), euler.x);
    const Mathematics::Quaternion rotY =
        Mathematics::Quaternion::FromAxisAngle(Mathematics::Vector3(0.0f, 1.0f, 0.0f), euler.y);
    const Mathematics::Quaternion rotZ =
        Mathematics::Quaternion::FromAxisAngle(Mathematics::Vector3(0.0f, 0.0f, 1.0f), euler.z);

    switch (rotMode)
    {
    default:
    case 1: return rotZ * rotY * rotX; // XYZ
    case 2: return rotY * rotZ * rotX; // XZY
    case 3: return rotZ * rotX * rotY; // YXZ
    case 4: return rotX * rotZ * rotY; // YZX
    case 5: return rotY * rotX * rotZ; // ZXY
    case 6: return rotX * rotY * rotZ; // ZYX
    }
}

// Group key used while bucketing FCurves. Bone-name is hashed once for
// fast equality + flat lookup; collisions are vanishingly rare (StringId
// is FNV-1a 64-bit) and bone-name uniqueness is enforced by Blender.
struct BoneChannelKey
{
    StringId BoneNameHash;
    GameEngine::Animation::AnimPath Path;

    bool operator==(const BoneChannelKey& other) const
    {
        return BoneNameHash == other.BoneNameHash && Path == other.Path;
    }
};

struct BoneChannelKeyHash
{
    size_t operator()(const BoneChannelKey& k) const noexcept
    {
        return static_cast<size_t>(k.BoneNameHash) * 3u + static_cast<size_t>(k.Path);
    }
};

// Per-(bone, prop) bucket while we collect FCurves before flattening.
// `Curves` is indexed by array_index (0..3); empty entries stay at default.
struct BlendChannelBucket
{
    std::string BoneName;
    BlendFCurveProp Prop = BlendFCurveProp::Unsupported;
    short RotMode = 1; // bone rotmode lookup result; default XYZ
    // For Translation / Euler / Scale: 3 slots; Quaternion: 4 slots.
    std::vector<BezKey> Curves[4];
    bool HasComponent[4] = { false, false, false, false };
};

// Walk the action's pose channels and build a name -> rotmode lookup.
// (Pose channels live on the Object that owns this Action via AnimData,
// not on the action itself; we accept an optional override map as the
// authoritative source. Default rotmode = XYZ when the pchan is absent —
// matches Blender's UI default for new bones and is the documented
// fallback in the FCurve code.)
//
// Note: the action object itself doesn't carry pose-channel info; the
// Object that the action is attached to does. For B3 we synthesize the
// rotmode from the FCurves themselves: if the action has a rotation_euler
// FCurve for a bone, that bone's pchan must have been Euler at authoring
// time; if rotation_quaternion is present, the pchan is Quat. This avoids
// the cross-reference walk (Object::pose::chanbase) at extraction time.
//
// Helpers below use the per-bucket `RotMode` field, which we set to:
//   - kRotModeQuat (0)        when the bucket is RotationQuaternion
//   - X..Z explicit Euler     when the bucket is RotationEuler — the
//                             Euler order isn't recoverable from the
//                             FCurve alone, so we ALSO consult the
//                             optional `boneRotModeMap` argument; default
//                             to ROT_MODE_XYZ (1) when absent. v1 ships
//                             with the default; v2 walks Object pose to
//                             pick up custom orders.
//   - kRotModeAxisAngle (-1)  when the bucket is RotationAxisAngle (warned
//                             and skipped at flatten time)

// Collect every keyframe time across an array of curves into a sorted+
// deduplicated time set. This becomes the AnimChannel sample times.
void CollectUnionTimes(const std::vector<BezKey>* curves, int curveCount,
                       std::vector<float>& outTimes)
{
    outTimes.clear();
    for (int i = 0; i < curveCount; ++i)
    {
        for (const auto& k : curves[i])
            outTimes.push_back(k.Time);
    }
    std::sort(outTimes.begin(), outTimes.end());
    outTimes.erase(std::unique(outTimes.begin(), outTimes.end(),
                              [](float a, float b) { return std::fabs(a - b) < 1e-7f; }),
                  outTimes.end());
}

// Flatten one bucket into 1 AnimChannel (translation/scale) or 1
// AnimChannel (rotation, regardless of euler vs quat input). Coord
// conversion is applied component-wise here.
void FlattenBucketToChannel(const BlendChannelBucket& b,
                            float unitScale,
                            uint32 boneIndex,
                            const ModelImport::AxisConversion& axisConversion,
                            std::vector<GameEngine::Animation::AnimChannel>& outChannels)
{
    using namespace GameEngine::Animation;

    if (b.Prop == BlendFCurveProp::RotationAxisAngle)
        return; // skipped at extraction; rare

    AnimChannel chan{};
    chan.boneIndex = boneIndex;
    chan.targetName = b.BoneName;
    chan.targetNameId = b.BoneName.empty() ? 0u : HashStringId(b.BoneName);
    chan.interp = AnimInterp::Linear;

    int curveCount = 0;
    AnimPath path = AnimPath::Translation;
    switch (b.Prop)
    {
    case BlendFCurveProp::Location:           path = AnimPath::Translation; curveCount = 3; break;
    case BlendFCurveProp::RotationEuler:      path = AnimPath::Rotation;    curveCount = 3; break;
    case BlendFCurveProp::RotationQuaternion: path = AnimPath::Rotation;    curveCount = 4; break;
    case BlendFCurveProp::Scale:              path = AnimPath::Scale;       curveCount = 3; break;
    default: return;
    }
    chan.path = path;

    std::vector<float> times;
    CollectUnionTimes(b.Curves, curveCount, times);
    if (times.empty()) return;

    chan.keys.reserve(times.size());
    for (const float sampleTime : times)
    {
        AnimKeyframe keyframe{};
        keyframe.rotation[3] = 1.0f;
        keyframe.scale[0] = 1.0f;
        keyframe.scale[1] = 1.0f;
        keyframe.scale[2] = 1.0f;
        keyframe.time = sampleTime;

        switch (b.Prop)
        {
        case BlendFCurveProp::Location:
        {
            const Mathematics::Vector3 sourceTranslation(
                b.HasComponent[0] ? SampleKnotsLinear(b.Curves[0], sampleTime) : 0.0f,
                b.HasComponent[1] ? SampleKnotsLinear(b.Curves[1], sampleTime) : 0.0f,
                b.HasComponent[2] ? SampleKnotsLinear(b.Curves[2], sampleTime) : 0.0f);
            StoreVec3(ConvertBlendVec3Position(sourceTranslation, unitScale, axisConversion), keyframe.translation);
            break;
        }
        case BlendFCurveProp::Scale:
        {
            const Mathematics::Vector3 sourceScale(
                b.HasComponent[0] ? SampleKnotsLinear(b.Curves[0], sampleTime) : 1.0f,
                b.HasComponent[1] ? SampleKnotsLinear(b.Curves[1], sampleTime) : 1.0f,
                b.HasComponent[2] ? SampleKnotsLinear(b.Curves[2], sampleTime) : 1.0f);
            StoreVec3(ConvertBlendVec3Scale(sourceScale, axisConversion), keyframe.scale);
            break;
        }
        case BlendFCurveProp::RotationQuaternion:
        {
            // Blender FCurve array_index stores (W, X, Y, Z) at 0..3.
            const float quatW = b.HasComponent[0] ? SampleKnotsLinear(b.Curves[0], sampleTime) : 1.0f;
            const float quatX = b.HasComponent[1] ? SampleKnotsLinear(b.Curves[1], sampleTime) : 0.0f;
            const float quatY = b.HasComponent[2] ? SampleKnotsLinear(b.Curves[2], sampleTime) : 0.0f;
            const float quatZ = b.HasComponent[3] ? SampleKnotsLinear(b.Curves[3], sampleTime) : 0.0f;
            const Mathematics::Quaternion converted =
                ConvertBlendQuat(Mathematics::Quaternion(quatW, quatX, quatY, quatZ), axisConversion);
            StoreQuatXYZW(NormalizeQuatOrKeep(converted), keyframe.rotation);
            break;
        }
        case BlendFCurveProp::RotationEuler:
        {
            const Mathematics::Vector3 sourceEuler(
                b.HasComponent[0] ? SampleKnotsLinear(b.Curves[0], sampleTime) : 0.0f,
                b.HasComponent[1] ? SampleKnotsLinear(b.Curves[1], sampleTime) : 0.0f,
                b.HasComponent[2] ? SampleKnotsLinear(b.Curves[2], sampleTime) : 0.0f);
            const Mathematics::Quaternion sourceQuat = EulerToQuatBlender(sourceEuler, b.RotMode);
            const Mathematics::Quaternion converted = ConvertBlendQuat(sourceQuat, axisConversion);
            StoreQuatXYZW(NormalizeQuatOrKeep(converted), keyframe.rotation);
            break;
        }
        default:
            break;
        }

        chan.keys.push_back(keyframe);
    }

    if (!chan.keys.empty())
        outChannels.push_back(std::move(chan));
}

// Walk all FCurves in the Action (which can hang off either `groups`
// or the top-level `curves` ListBase, depending on file age) and bucket
// them by (bone, prop). Returns the bucket map keyed for fast lookup.
//
// Bone-name -> rotmode is provided externally when available (e.g. via
// `boneRotModeMap` populated from the Object's bPose). When absent, Euler
// FCurves use the Blender UI default of XYZ (kRotModeXYZ = 1).
//
// Two storage layouts coexist in real .blend files:
//   - Legacy (pre-4.4): FCurves live on action->curves with grouping
//     metadata on action->groups. Each FCurve carries an rna_path string.
//   - Slotted (4.4+):   FCurves live under bAction.layer_array[i] ->
//     ActionStrip[j] -> ActionStripKeyframeData[data_index] ->
//     channelbag_array[k] -> fcurve_array[m].
// In addition, fbtBlend's name-based DNA remap can drop the rna_path
// pointer on real Blender 4.0 files (observed: ellie). When that
// happens, we infer (bone, property) from group context: bActionGroup
// owns a contiguous range of FCurves whose order is location (3 curves
// at array_index 0..2), then rotation (4 curves quaternion or 3 curves
// euler), then scale (3 curves). The order is enforced by Blender's
// keyframing code (see `keyframing.cc::insert_keyframe_action`).
using BlendBucketMap = FastHashMap<BoneChannelKey, BlendChannelBucket, BoneChannelKeyHash>;

void AddFCurveToBucket(const Blender::FCurve* fc,
                       const std::string& boneName,
                       BlendFCurveProp prop,
                       const FlatMap<std::string, short>* boneRotModeMap,
                       float fps,
                       BlendBucketMap& outBuckets)
{
    if (boneName.empty() || prop == BlendFCurveProp::Unsupported
        || prop == BlendFCurveProp::RotationAxisAngle)
        return;

    BoneChannelKey key;
    key.BoneNameHash = HashStringId(boneName);
    switch (prop)
    {
    case BlendFCurveProp::Location:           key.Path = GameEngine::Animation::AnimPath::Translation; break;
    case BlendFCurveProp::RotationEuler:
    case BlendFCurveProp::RotationQuaternion: key.Path = GameEngine::Animation::AnimPath::Rotation; break;
    case BlendFCurveProp::Scale:              key.Path = GameEngine::Animation::AnimPath::Scale; break;
    default: return;
    }

    BlendChannelBucket& bucket = outBuckets[key];
    if (bucket.BoneName.empty())
    {
        bucket.BoneName = boneName;
        bucket.Prop = prop;
        if (prop == BlendFCurveProp::RotationQuaternion)
            bucket.RotMode = kRotModeQuat;
        else if (prop == BlendFCurveProp::RotationEuler)
        {
            bucket.RotMode = 1;
            if (boneRotModeMap)
            {
                const short* rotMode = boneRotModeMap->Find(boneName);
                if (rotMode != nullptr && *rotMode > 0)
                    bucket.RotMode = *rotMode;
            }
        }
    }
    else if (bucket.Prop == BlendFCurveProp::RotationEuler &&
             prop == BlendFCurveProp::RotationQuaternion)
    {
        bucket.Prop = BlendFCurveProp::RotationQuaternion;
        bucket.RotMode = kRotModeQuat;
    }

    const int idx = fc->array_index;
    if (idx < 0 || idx > 3) return;
    ExtractFCurveKnots(fc, fps, bucket.Curves[idx]);
    bucket.HasComponent[idx] = !bucket.Curves[idx].empty();
}

// Infer (bone, prop) from a group of FCurves when rna_path is null.
// Blender writes per-bone groups in this canonical order:
//   location.x/y/z, rotation_(euler|quaternion).{0..2|0..3}, scale.x/y/z.
// The boundaries are detectable from the array_index sequence:
//   - "location": 3 curves at indices 0,1,2
//   - "rotation_quaternion": 4 curves at indices 0,1,2,3 (W,X,Y,Z)
//   - "rotation_euler": 3 curves at indices 0,1,2
//   - "scale": 3 curves at indices 0,1,2
// We detect a fresh property when array_index resets back to 0 after
// a previous non-zero index, OR after consuming the documented count
// for the current property. Mixed-property authoring (rare) → falls
// back to the index-reset heuristic.
void ProcessGroupedFCurvesNoRnaPath(const Blender::bActionGroup* group,
                                    const FlatMap<std::string, short>* boneRotModeMap,
                                    float fps,
                                    BlendBucketMap& outBuckets)
{
    if (!group) return;
    const std::string boneName = group->name;
    const Blender::FCurve* first = static_cast<const Blender::FCurve*>(group->channels.first);
    const Blender::FCurve* last  = static_cast<const Blender::FCurve*>(group->channels.last);
    if (!first) return;

    // Snapshot the group's FCurves as a flat array first so we can walk
    // them deterministically (the linked-list walk respects the
    // [first, last] boundary).
    std::vector<const Blender::FCurve*> fcurves;
    fcurves.reserve(16);
    for (const Blender::FCurve* fc = first; fc != nullptr; fc = fc->next)
    {
        fcurves.push_back(fc);
        if (fc == last) break;
    }
    if (fcurves.empty()) return;

    // Walk the array using the index-reset heuristic.
    size_t i = 0;
    int phase = 0; // 0 = expect location, 1 = expect rotation, 2 = expect scale, 3+ = exhausted
    while (i < fcurves.size() && phase <= 2)
    {
        // Collect the consecutive run starting at i with monotonically
        // non-decreasing array_index. The run ends when array_index
        // resets to a value <= the previous one OR we've consumed
        // 3 (location/scale/euler) or 4 (quaternion) curves and the
        // index reset.
        const size_t runStart = i;
        int prevIdx = -1;
        while (i < fcurves.size())
        {
            const int idx = fcurves[i]->array_index;
            if (idx <= prevIdx) break;
            prevIdx = idx;
            ++i;
        }
        const size_t runLen = i - runStart;
        if (runLen == 0) { ++i; continue; }

        BlendFCurveProp prop = BlendFCurveProp::Unsupported;
        if (phase == 0 && runLen >= 3)
        {
            prop = BlendFCurveProp::Location;
            phase = 1;
        }
        else if (phase == 1)
        {
            // Rotation: 4 curves = quaternion (W,X,Y,Z), 3 curves = euler.
            if (runLen >= 4)
                prop = BlendFCurveProp::RotationQuaternion;
            else if (runLen >= 3)
                prop = BlendFCurveProp::RotationEuler;
            phase = 2;
        }
        else if (phase == 2 && runLen >= 3)
        {
            prop = BlendFCurveProp::Scale;
            phase = 3;
        }

        if (prop == BlendFCurveProp::Unsupported)
            continue; // Non-canonical run; ignore.

        // Emit the FCurves of this run into the bucket.
        for (size_t k = runStart; k < i; ++k)
            AddFCurveToBucket(fcurves[k], boneName, prop, boneRotModeMap, fps, outBuckets);
    }
}

void CollectActionFCurves(const Blender::bAction* action,
                          const FlatMap<std::string, short>* boneRotModeMap,
                          float fps,
                          BlendBucketMap& outBuckets)
{
    if (!action) return;

    // Whether ANY FCurve has a non-null rna_path in this Action. fbtBlend's
    // DNA remap on Blender 4.0 files drops rna_path uniformly across all
    // FCurves; if the first one's path is null, the whole Action falls
    // back to group-based inference.
    bool anyRnaPath = false;
    for (const Blender::FCurve* fc = static_cast<const Blender::FCurve*>(action->curves.first);
         fc != nullptr; fc = fc->next)
    {
        if (fc->rna_path) { anyRnaPath = true; break; }
    }

    auto processFCurveWithPath = [&](const Blender::FCurve* fc) {
        if (!fc || !fc->rna_path) return;
        const auto bind = ParseRnaPath(fc->rna_path);
        if (bind.Prop == BlendFCurveProp::Unsupported || bind.BoneName.empty()) return;
        AddFCurveToBucket(fc, bind.BoneName, bind.Prop, boneRotModeMap, fps, outBuckets);
    };

    if (anyRnaPath)
    {
        // Legacy path: walk action->curves directly.
        for (const Blender::FCurve* fc = static_cast<const Blender::FCurve*>(action->curves.first);
             fc != nullptr; fc = fc->next)
        {
            processFCurveWithPath(fc);
        }
    }
    else
    {
        // Fallback path: rna_path got dropped by DNA remap; group-based
        // inference. Each bActionGroup has `name` = bone name, and a
        // (first, last) FCurve range whose array_index sequence tells
        // us the property.
        for (const Blender::bActionGroup* g = static_cast<const Blender::bActionGroup*>(action->groups.first);
             g != nullptr;
             g = g->next)
        {
            ProcessGroupedFCurvesNoRnaPath(g, boneRotModeMap, fps, outBuckets);
        }
    }

    // New path (Blender 4.4+ "Slotted Actions"): FCurves live in
    //   bAction.layer_array[i] -> strip_array[j] -> data_index ->
    //   bAction.strip_keyframe_data_array[data_index] ->
    //   channelbag_array[k] -> fcurve_array[m].
    // Most recent rigs (e.g. ellie 4.0+) ship on this layout exclusively;
    // legacy `curves` ListBase is empty. Walk both paths to remain
    // version-agnostic.
    for (int li = 0; li < action->layer_array_num; ++li)
    {
        const Blender::ActionLayer* layer = action->layer_array ? action->layer_array[li] : nullptr;
        if (!layer || !layer->strip_array) continue;
        for (int si = 0; si < layer->strip_array_num; ++si)
        {
            const Blender::ActionStrip* strip = layer->strip_array[si];
            if (!strip) continue;
            const int dataIdx = strip->data_index;
            if (dataIdx < 0 || dataIdx >= action->strip_keyframe_data_array_num) continue;
            const Blender::ActionStripKeyframeData* skd =
                action->strip_keyframe_data_array
                    ? action->strip_keyframe_data_array[dataIdx]
                    : nullptr;
            if (!skd || !skd->channelbag_array) continue;
            for (int ci = 0; ci < skd->channelbag_array_num; ++ci)
            {
                const Blender::ActionChannelBag* bag = skd->channelbag_array[ci];
                if (!bag || !bag->fcurve_array) continue;
                for (int fi = 0; fi < bag->fcurve_array_num; ++fi)
                {
                    const Blender::FCurve* fc = bag->fcurve_array[fi];
                    if (fc) processFCurveWithPath(fc);
                }
            }
        }
    }
}

// Build the bone-name -> rotmode map by walking every Object's pose
// channels in the .blend. Multiple objects may share the same armature,
// but rotmode is per-pose-channel which is per-Object — we take the first
// pchan we see for each bone-name. This is good enough for v1 (rigs in
// the wild use a consistent rotmode across the whole armature).
void BuildBoneRotModeMap(const fbtList& objectList,
                         FlatMap<std::string, short>& outMap)
{
    for (const Blender::Object* obj = reinterpret_cast<const Blender::Object*>(objectList.first);
         obj != nullptr;
         obj = reinterpret_cast<const Blender::Object*>(obj->id.next))
    {
        if (!obj->pose) continue;
        for (const Blender::bPoseChannel* pc = static_cast<const Blender::bPoseChannel*>(obj->pose->chanbase.first);
             pc != nullptr;
             pc = pc->next)
        {
            if (!pc->name[0]) continue;
            if (!outMap.Contains(pc->name))
                outMap.InsertOrAssign(pc->name, pc->rotmode);
        }
    }
}

bool IsHeaderDigit(char character)
{
    return character >= '0' && character <= '9';
}

// fbtBlend reads the files of Blender 4.5 and earlier ("BLENDER-v405"). Blender 5.0 and
// later write "BLENDER17-01v0500" by default and "BLENDER-v500" or later with the legacy
// file format option; fbtBlend reads neither.
bool IsSavedByBlender5(const fbtFixedString<12>& header)
{
    const char* text = header.c_str();
    if (header.size() < 12 || std::memcmp(text, "BLENDER", 7) != 0) return false;
    if (IsHeaderDigit(text[7]) && IsHeaderDigit(text[8])) return true;
    // The legacy form's version is three digits: the major version is the first.
    return IsHeaderDigit(text[9]) && IsHeaderDigit(text[10]) && IsHeaderDigit(text[11]) && text[9] >= '5';
}

// Why fbtFile::parse rejected a .blend, and what the user can do, for every
// status it returns: a FileStatus, or a positive byte count when the block scan
// reaches the end of the data without an ENDB block.
const char* DescribeBlendParseFailure(int status, bool isUncompressed, const fbtFixedString<12>& header)
{
    if (IsSavedByBlender5(header))
    {
        return "it was saved by Blender 5.0 or later, which the model loader does not read; "
               "export it from Blender as FBX or glTF instead";
    }
    switch (status)
    {
        case fbtFile::FS_FAILED:
            // Uncompressed data always opens, so there only the built-in SDNA
            // tables, which do not depend on the file, can fail; on compressed
            // data the cause that depends on the file is that neither decoder
            // produced bytes.
            return isUncompressed
                ? "the .blend parser's built-in type tables failed to load"
                : "it neither starts with a Blender header nor decompresses as gzip or zstd";
        case fbtFile::FS_INV_HEADER_STR:
            // Uncompressed data carries the "BLENDER" magic and passes the
            // header check, so only decompressed data gets here.
            return "it decompresses as gzip or zstd but does not hold Blender data";
        case fbtFile::FS_BAD_ALLOC:
            // The block scan and fbtFile::link return FS_BAD_ALLOC only when an
            // allocation fails; corrupt data is FS_INV_READ.
            return "a block is too large to allocate, so it is corrupt or larger than the available memory; "
                   "save it again from Blender, or export it as FBX or glTF";
        default:
            return "its Blender data is truncated or corrupt; save it again from Blender, "
                   "or export it as FBX or glTF";
    }
}

} // unnamed namespace

bool ModelAsset::LoadFromBlendData(std::span<const uint8> data,
                                   const std::filesystem::path& modelPathForExternalTextures,
                                   const FbxLoaderOptions& loaderOptions)
{
    if (data.empty())
    {
        Logger::Log::Error("ModelAsset::LoadFromBlendData '{}': empty buffer", GetName());
        return false;
    }

    m_ParseOptionsHash = HashFbxLoaderOptions(loaderOptions);
    const ModelImport::AxisConversion axisConversion =
        ModelImport::MakeEngineConversion(BlendImport::SourceConversion(), loaderOptions.Axis);

    fbtBlend blend;
    // Detect compression by sniffing the "BLENDER" magic prefix. When present
    // the buffer is uncompressed; otherwise it's gzip (Blender < 3.0) or zstd
    // (Blender >= 3.0) and fbtBlend dispatches to the matching codec.
    const bool isUncompressed =
        data.size() >= 7 && std::memcmp(data.data(), "BLENDER", 7) == 0;
    const int mode = isUncompressed ? fbtFile::PM_UNCOMPRESSED : fbtFile::PM_COMPRESSED;
    const int parseStatus = blend.parse(data.data(), data.size(), mode, /*suppressHeaderWarning=*/false);
    if (parseStatus != fbtFile::FS_OK)
    {
        m_LoadFailure = "not a readable .blend file: " +
                        std::string(DescribeBlendParseFailure(parseStatus, isUncompressed, blend.getHeader()));
        Logger::Log::Error("ModelAsset::LoadFromBlendData '{}': {} (fbtBlend status {})", PathToUtf8(GetPath()),
                           m_LoadFailure, parseStatus);
        return false;
    }

    // ---------------------------------------------------------------
    // Pass 1: pick the first Armature datablock (if any) and build skeleton.
    // .blend files can technically carry multiple armatures; v1 takes the
    // first non-empty one — same convention as the FBX path's "first skin
    // deformer wins" rule. Plan-blender §6 R3 captures multi-armature as a
    // B6+ follow-up.
    // ---------------------------------------------------------------
    const Blender::bArmature* armature = nullptr;
    for (const Blender::bArmature* arm = reinterpret_cast<const Blender::bArmature*>(blend.m_armature.first);
         arm != nullptr;
         arm = reinterpret_cast<const Blender::bArmature*>(arm->id.next))
    {
        if (arm->bonebase.first != nullptr)
        {
            armature = arm;
            break;
        }
    }

    std::vector<int32> parentIdx;
    std::vector<float> restT;
    std::vector<float> restR;
    std::vector<float> restS;
    std::vector<float> restLocalRM;
    std::vector<float> bindPose;
    std::vector<float> inverseBind;
    std::vector<std::string> boneNames;
    FlatMap<const Blender::Bone*, uint32> boneToIndex;
    // Map bone name -> index for vertex-group resolution.
    FlatMap<std::string, uint32> boneNameToIndex;

    if (armature != nullptr)
    {
        BoneAccumulator acc{
            parentIdx, restT, restR, restS, restLocalRM,
            inverseBind, bindPose, boneNames, boneToIndex,
            kBlenderUnitScale, &axisConversion
        };
        for (const Blender::Bone* root = static_cast<const Blender::Bone*>(armature->bonebase.first);
             root != nullptr;
             root = root->next)
        {
            AccumulateBoneSubtree(acc, root, -1);
        }
        for (const auto& [bone, idx] : boneToIndex)
        {
            if (bone && bone->name[0] != '\0' && !boneNameToIndex.Contains(bone->name))
                boneNameToIndex.InsertOrAssign(bone->name, idx);
        }
    }

    const uint32 boneCount = static_cast<uint32>(parentIdx.size());

    if (boneCount > 0)
    {
        Animation::SkeletonData* skeleton = RetainOrCreateSkeleton(boneCount);
        if (!skeleton)
        {
            Logger::Log::Error("ModelAsset::LoadFromBlendData '{}': SkeletonStore::Get returned null", GetName());
            return false;
        }

        skeleton->Parent = std::move(parentIdx);
        skeleton->RestTranslation = std::move(restT);
        skeleton->RestRotation = std::move(restR);
        skeleton->RestScale = std::move(restS);
        skeleton->RestLocalMatrix = std::move(restLocalRM);
        skeleton->BindPose = std::move(bindPose);
        skeleton->InverseBind = std::move(inverseBind);
        skeleton->BoneNames = std::move(boneNames);
        skeleton->BoneCount = boneCount;
        skeleton->SourceModelPath = GetPath();

        skeleton->BuildBoneNameLookup();

        // For .blend, every bone is a skinning joint by construction (the
        // armature owns only deform-and-control bones; control rigs are
        // discoverable via the BONE_NO_DEFORM flag, but Phase B2 includes all
        // bones and lets retargeting filter at the chain level — Phase B4
        // closes the deform-only filter as part of HumanoidNameMatcher).
        skeleton->SkinJointCount = boneCount;
        skeleton->JointNodes.resize(boneCount);
        for (uint32 i = 0; i < boneCount; ++i)
            skeleton->JointNodes[i] = i;
        skeleton->ComputeTopologicalSort();

        skeleton->MeshRootNode = -1;
        skeleton->MeshRootWorld = Mathematics::Matrix4x4::Identity();
        skeleton->SkeletonRootWorld = Mathematics::Matrix4x4::Identity();
    }

    // ---------------------------------------------------------------
    // Pass 2: Material lookup state. Materials are resolved per mesh slot
    // in Pass 3 and deduplicated by Blender Material datablock address.
    // ---------------------------------------------------------------
    m_EmbeddedImages.clear();
    m_Materials.clear();
    const BlendChunkLengthList chunkLengths = BuildBlendChunkLengthList(blend.getChunks());
    const BlendMaterialAddressList validMaterials =
        BuildValidBlendMaterials(blend.getChunks(), FindBlendMemoryTypeId(blend, "Material"));
    BlendMaterialTable materialTable{m_Materials, validMaterials, {}, std::nullopt, blend.getVersion()};

    // ---------------------------------------------------------------
    // Pass 3: Meshes. Walk Mesh datablocks and emit one engine Mesh per
    // material part (mirrors FBX path; per-material splitting keeps each
    // draw call single-material per the batch-compactor contract).
    // ---------------------------------------------------------------
    size_t totalVerts = 0;
    size_t totalIndices = 0;
    size_t meshesSkippedAttributeStorage = 0;
    size_t meshesProcessed = 0;
    size_t meshesEnumerated = 0;
    size_t meshesEarlySkipZeroCounts = 0;

    for (const Blender::Mesh* meshDb = reinterpret_cast<const Blender::Mesh*>(blend.m_mesh.first);
         meshDb != nullptr;
         meshDb = reinterpret_cast<const Blender::Mesh*>(meshDb->id.next))
    {
        ++meshesEnumerated;
        if (!meshDb || meshDb->totvert <= 0 || meshDb->totloop <= 0 || meshDb->totpoly <= 0)
        {
            ++meshesEarlySkipZeroCounts;
            continue;
        }
        ++meshesProcessed;

        // Blender 3.x onwards moved vertex positions / corner indices into
        // CustomData attribute layers; the legacy `mvert/mloop/mpoly`
        // pointers are populated only on older files (or files re-saved with
        // the legacy compat option). Detect that case and use the attribute
        // path instead. The attribute layout the importer reads:
        //   - vdata layer named "position" with type CD_PROP_FLOAT3 (id 50).
        //     We fall back to scanning by type if name match fails.
        //   - corner_vert (loop->v) lives in ldata as CD_PROP_INT32 (id 11)
        //     under name ".corner_vert". Fallback layer type also accepted.
        //   - poly_offset_indices on the Mesh itself (replaces MPoly.loopstart
        //     / .totloop). totpoly is still the count.
        //   - material index per face: pdata layer "material_index" CD_PROP_INT32.
        const Blender::MVert* mvert = meshDb->mvert;
        const Blender::MLoop* mloop = meshDb->mloop;
        const Blender::MPoly* mpoly = meshDb->mpoly;

        // Attribute-storage fallback pointers.
        const float* attrPositions = nullptr;        // float3 per vertex (3 * totvert floats)
        const int*   attrCornerVert = nullptr;       // int per loop (totloop ints)
        const int*   polyOffsets = meshDb->poly_offset_indices;
        const int*   attrMaterialIndex = nullptr;    // int per poly (totpoly ints)

        // Blender DNA CustomData type IDs (probed from real 4.0.x files).
        // Type IDs have shifted over Blender versions, so we accept multiple
        // candidates. The actually-encountered values on our 4.0.x sample
        // bundles are FLOAT3=48, FLOAT2=49, INT32=11, MLOOPUV=16; we keep 47
        // for older 3.x files that may sneak in.
        constexpr int kCD_PROP_FLOAT3_A = 47;
        constexpr int kCD_PROP_FLOAT3_B = 48;
        constexpr int kCD_PROP_INT32    = 11;
        constexpr int kCD_MLOOPUV       = 16;
        constexpr int kCD_PROP_FLOAT2   = 49;

        auto findLayer = [](const Blender::CustomData& cd, int type, const char* name) -> const void*
        {
            if (!cd.layers || cd.totlayer <= 0) return nullptr;
            // Prefer a name match.
            if (name)
            {
                for (int i = 0; i < cd.totlayer; ++i)
                {
                    const Blender::CustomDataLayer& L = cd.layers[i];
                    if (L.type == type && L.data && L.name[0] != '\0'
                        && std::strcmp(L.name, name) == 0)
                        return L.data;
                }
            }
            // Fall back to first layer of the matching type.
            for (int i = 0; i < cd.totlayer; ++i)
            {
                const Blender::CustomDataLayer& L = cd.layers[i];
                if (L.type == type && L.data) return L.data;
            }
            return nullptr;
        };

        // Search attribute_storage by attribute name (4.5+ "all attributes
        // are equal" model). Returns the data pointer for the first matching
        // attribute name (stops on the first hit; storage_type is opaque to
        // us but the data array is a flat float/int buffer regardless).
        auto findAttributeByName = [](const Blender::AttributeStorage& storage,
                                       const char* name) -> const void*
        {
            if (!storage.dna_attributes || storage.dna_attributes_num <= 0)
                return nullptr;
            for (int i = 0; i < storage.dna_attributes_num; ++i)
            {
                const Blender::Attribute& a = storage.dna_attributes[i];
                if (a.name && a.data && std::strcmp(a.name, name) == 0)
                    return a.data;
            }
            return nullptr;
        };

        if (!mvert)
        {
            attrPositions = static_cast<const float*>(findLayer(meshDb->vdata, kCD_PROP_FLOAT3_A, "position"));
            if (!attrPositions)
                attrPositions = static_cast<const float*>(findLayer(meshDb->vdata, kCD_PROP_FLOAT3_B, "position"));
            if (!attrPositions)
                attrPositions = static_cast<const float*>(findAttributeByName(meshDb->attribute_storage, "position"));
        }
        if (!mloop)
        {
            attrCornerVert = static_cast<const int*>(findLayer(meshDb->ldata, kCD_PROP_INT32, ".corner_vert"));
            if (!attrCornerVert)
                attrCornerVert = static_cast<const int*>(findAttributeByName(meshDb->attribute_storage, ".corner_vert"));
        }
        attrMaterialIndex = static_cast<const int*>(findLayer(meshDb->pdata, kCD_PROP_INT32, "material_index"));
        if (!attrMaterialIndex)
            attrMaterialIndex = static_cast<const int*>(findAttributeByName(meshDb->attribute_storage, "material_index"));

        // We need either the legacy mvert+mloop+mpoly trio, or the new
        // attrPositions+attrCornerVert+polyOffsets trio. Modern Blender
        // 4.0+ files (saved with the SDNA rename `poly_offset_indices ->
        // face_offset_indices`) leak the offsets through fbtBlend's
        // name-based field remap as a null pointer, which kills attribute
        // extraction on those files. Fall back to a uniform-face-size
        // heuristic when totloop divides evenly into totpoly and we have
        // valid attrPositions+attrCornerVert; this catches quad-only and
        // tri-only meshes (the common cases) but can't handle mixed n-gons
        // — those produce wrong geometry, which the visual gate at B5 will
        // catch.
        const bool legacyOk = mvert && mloop && mpoly;
        const bool attrOk   = attrPositions && attrCornerVert && polyOffsets;
        bool uniformFaceFallback = false;
        int uniformCornersPerFace = 0;
        if (!legacyOk && !attrOk
            && attrPositions && attrCornerVert
            && meshDb->totpoly > 0
            && (meshDb->totloop % meshDb->totpoly) == 0)
        {
            uniformFaceFallback = true;
            uniformCornersPerFace = meshDb->totloop / meshDb->totpoly;
        }
        if (!legacyOk && !attrOk && !uniformFaceFallback)
        {
            ++meshesSkippedAttributeStorage;
            continue;
        }

        // Resolve the owning Object so we can find the Armature parent and
        // (later, B5) any modifiers driving deformation.
        const Blender::Object* meshOwner = FindMeshOwnerObject(blend.m_object, meshDb);
        const bool isSkinnedToOurArmature = (armature != nullptr)
            && (meshOwner != nullptr)
            && (meshOwner->parent != nullptr)
            && (meshOwner->parent->type == kOB_ARMATURE);

        // Per-material parts: mat_nr index on each polygon determines the slot.
        const int materialSlotCount = std::max<int>(1, static_cast<int>(meshDb->totcol));
        std::vector<std::vector<int32>> polysBySlot(static_cast<size_t>(materialSlotCount));
        for (int polyIdx = 0; polyIdx < meshDb->totpoly; ++polyIdx)
        {
            int slot = 0;
            if (mpoly)
                slot = mpoly[polyIdx].mat_nr;
            else if (attrMaterialIndex)
                slot = attrMaterialIndex[polyIdx];
            slot = std::clamp<int>(slot, 0, materialSlotCount - 1);
            polysBySlot[static_cast<size_t>(slot)].push_back(polyIdx);
        }

        // Resolve vertex-group index -> bone index map. MDeformVert::dw[].def_nr
        // indexes into Mesh.vertex_group_names (a ListBase of bDeformGroup).
        std::vector<int32> vgroupToBone;
        if (isSkinnedToOurArmature)
        {
            int vgroupCount = 0;
            for (const Blender::bDeformGroup* g = static_cast<const Blender::bDeformGroup*>(meshDb->vertex_group_names.first);
                 g != nullptr;
                 g = g->next)
            {
                ++vgroupCount;
            }
            vgroupToBone.assign(static_cast<size_t>(vgroupCount), -1);
            int gi = 0;
            for (const Blender::bDeformGroup* g = static_cast<const Blender::bDeformGroup*>(meshDb->vertex_group_names.first);
                 g != nullptr;
                 g = g->next, ++gi)
            {
                if (const uint32* boneIndex = boneNameToIndex.Find(g->name))
                    vgroupToBone[static_cast<size_t>(gi)] = static_cast<int32>(*boneIndex);
            }
        }

        const std::string baseName = StripIdPrefix(meshDb->id.name);

        for (int slot = 0; slot < materialSlotCount; ++slot)
        {
            if (polysBySlot[static_cast<size_t>(slot)].empty())
                continue;

            Mesh mesh;
            mesh.Name = materialSlotCount > 1
                ? (baseName + "_" + std::to_string(slot))
                : baseName;
            mesh.MinBounds[0] = mesh.MinBounds[1] = mesh.MinBounds[2] = std::numeric_limits<float>::max();
            mesh.MaxBounds[0] = mesh.MaxBounds[1] = mesh.MaxBounds[2] = std::numeric_limits<float>::lowest();

            // Vertex dedup: split positions by (positionIndex, uv, mat_nr) so
            // material seams produce distinct vertices. We don't have separate
            // normal/tangent indices in MLoop; normals are computed per loop
            // below from face geometry when not present in CustomData layers.
            // For Phase B2 we emit per-corner unique vertices keyed on
            // (vertIndex, uvX, uvY) so material splits and UV seams produce
            // separate vertices.
            // A hash map: it grows to one entry per corner, and a sorted insert moves O(n) entries.
            FastHashMap<uint64_t, uint32> vertCache;
            std::vector<uint32_t> vertSourceVertex; // parallel to mesh.Vertices

            // UV sources: legacy MLoopUV (CD_MLOOPUV) or attribute-storage
            // FLOAT2 layer (commonly named "UVMap"). UV is purely cosmetic at
            // the B2 mesh-level — null-safe in addLoopVertex.
            const Blender::MLoopUV* mloopuv = static_cast<const Blender::MLoopUV*>(
                findLayer(meshDb->ldata, kCD_MLOOPUV, nullptr));
            const float* attrUV = nullptr;
            if (!mloopuv)
            {
                attrUV = static_cast<const float*>(findLayer(meshDb->ldata, kCD_PROP_FLOAT2, nullptr));
                if (!attrUV)
                    attrUV = static_cast<const float*>(findAttributeByName(meshDb->attribute_storage, "UVMap"));
            }

            // Per-loop -> vertex index resolver.
            auto loopToVert = [&](int loopIdx) -> int
            {
                if (mloop) return mloop[loopIdx].v;
                if (attrCornerVert) return attrCornerVert[loopIdx];
                return -1;
            };

            const std::span<const float> attrPositionSpan =
                attrPositions != nullptr
                    ? std::span<const float>(
                          attrPositions,
                          FindChunkBytes(chunkLengths, attrPositions) / sizeof(float))
                    : std::span<const float>{};

            // Lambdas closed over mesh + caches.
            auto addLoopVertex = [&](int loopIdx) -> uint32
            {
                const int vertIdx = loopToVert(loopIdx);
                if (vertIdx < 0 || vertIdx >= meshDb->totvert)
                    return 0u;
                const Mathematics::Vector3 sourcePosition =
                    ReadBlendVertexPosition(mvert, attrPositionSpan, vertIdx);
                float uv[2] = { 0.0f, 0.0f };
                if (mloopuv)
                {
                    uv[0] = mloopuv[loopIdx].uv[0];
                    uv[1] = mloopuv[loopIdx].uv[1];
                }
                else if (attrUV)
                {
                    uv[0] = attrUV[loopIdx * 2 + 0];
                    uv[1] = attrUV[loopIdx * 2 + 1];
                }
                // Quantize UV for dedup key (8 decimal places). Avoids
                // tiny FP differences inflating cache size, while preserving
                // genuine seam splits.
                const uint32_t uvKeyX = static_cast<uint32_t>(static_cast<int32_t>(uv[0] * 1e6f));
                const uint32_t uvKeyY = static_cast<uint32_t>(static_cast<int32_t>(uv[1] * 1e6f));
                const uint64_t key =
                    (static_cast<uint64_t>(static_cast<uint32_t>(vertIdx)) << 32) ^
                    (static_cast<uint64_t>(uvKeyX) << 16) ^
                    static_cast<uint64_t>(uvKeyY);
                if (auto it = vertCache.find(key); it != vertCache.end())
                    return it->second;

                Vertex v{};
                StoreVec3(ConvertBlendVec3Position(sourcePosition, kBlenderUnitScale, axisConversion), v.Position);
                v.TexCoords[0] = uv[0];
                // Blender V origin is at the bottom; flip to match Vulkan
                // textures (row 0 at top).
                v.TexCoords[1] = 1.0f - uv[1];
                // Normals: MVert.no isn't reliable in modern Blender (often
                // computed lazily); we accumulate from face geometry below.
                v.Normal[0] = v.Normal[1] = v.Normal[2] = 0.0f;

                for (int c = 0; c < 3; ++c)
                {
                    mesh.MinBounds[c] = std::min(mesh.MinBounds[c], v.Position[c]);
                    mesh.MaxBounds[c] = std::max(mesh.MaxBounds[c], v.Position[c]);
                }

                const uint32 newIndex = static_cast<uint32>(mesh.Vertices.size());
                mesh.Vertices.push_back(v);
                vertSourceVertex.push_back(static_cast<uint32_t>(vertIdx));
                vertCache.emplace(key, newIndex);
                return newIndex;
            };

            // Triangulate each polygon via fan triangulation and emit indices.
            // Polygon range source:
            //   legacy: mpoly[polyIdx].loopstart, mpoly[polyIdx].totloop.
            //   attribute: poly_offset_indices is a prefix-sum of length
            //              totpoly+1; loopStart = polyOffsets[polyIdx],
            //              totLoop = polyOffsets[polyIdx+1] - polyOffsets[polyIdx].
            //   uniform fallback: totLoop = totloop/totpoly for every poly
            //              (correct only for tri-only / quad-only / fixed-N-gon
            //              meshes; mixed topology produces malformed geometry —
            //              flagged for B5).
            for (int polyIdx : polysBySlot[static_cast<size_t>(slot)])
            {
                int loopStart = 0;
                int totLoop = 0;
                if (mpoly)
                {
                    loopStart = mpoly[polyIdx].loopstart;
                    totLoop = mpoly[polyIdx].totloop;
                }
                else if (polyOffsets)
                {
                    loopStart = polyOffsets[polyIdx];
                    totLoop = polyOffsets[polyIdx + 1] - polyOffsets[polyIdx];
                }
                else if (uniformFaceFallback)
                {
                    loopStart = polyIdx * uniformCornersPerFace;
                    totLoop = uniformCornersPerFace;
                }
                if (totLoop < 3) continue;
                if (loopStart < 0 || loopStart + totLoop > meshDb->totloop) continue;

                const uint32 v0 = addLoopVertex(loopStart);
                for (int t = 1; t + 1 < totLoop; ++t)
                {
                    const uint32 v1 = addLoopVertex(loopStart + t);
                    const uint32 v2 = addLoopVertex(loopStart + t + 1);
                    // Blender face loops are already reversed vs engine.
                    // XOR with reverseWinding: default B_to_E is even det
                    // (false) so we keep the old v0,v2,v1 swap. FBX swaps
                    // when reverseWinding is true; here the extra swap is
                    // already applied, so we swap when it is false.
                    mesh.Indices.push_back(v0);
                    if (!axisConversion.reverseWinding)
                    {
                        mesh.Indices.push_back(v2);
                        mesh.Indices.push_back(v1);
                    }
                    else
                    {
                        mesh.Indices.push_back(v1);
                        mesh.Indices.push_back(v2);
                    }
                }
            }

            // Compute smooth per-vertex normals from face geometry; positions are
            // already in target space so face cross products lie in target space.
            if (!mesh.Vertices.empty() && !mesh.Indices.empty())
            {
                for (size_t index = 0; index + 2 < mesh.Indices.size(); index += 3)
                {
                    const uint32 index0 = mesh.Indices[index + 0];
                    const uint32 index1 = mesh.Indices[index + 1];
                    const uint32 index2 = mesh.Indices[index + 2];
                    const Vertex& vertex0 = mesh.Vertices[index0];
                    const Vertex& vertex1 = mesh.Vertices[index1];
                    const Vertex& vertex2 = mesh.Vertices[index2];
                    const Mathematics::Vector3 pos0(vertex0.Position[0], vertex0.Position[1], vertex0.Position[2]);
                    const Mathematics::Vector3 pos1(vertex1.Position[0], vertex1.Position[1], vertex1.Position[2]);
                    const Mathematics::Vector3 pos2(vertex2.Position[0], vertex2.Position[1], vertex2.Position[2]);
                    const Mathematics::Vector3 faceNormal = Mathematics::Vector3::Cross(pos1 - pos0, pos2 - pos0);
                    for (const uint32 cornerIndex : {index0, index1, index2})
                    {
                        mesh.Vertices[cornerIndex].Normal[0] += faceNormal.x;
                        mesh.Vertices[cornerIndex].Normal[1] += faceNormal.y;
                        mesh.Vertices[cornerIndex].Normal[2] += faceNormal.z;
                    }
                }
                for (Vertex& vertex : mesh.Vertices)
                {
                    const Mathematics::Vector3 normal(vertex.Normal[0], vertex.Normal[1], vertex.Normal[2]);
                    StoreVec3(normal.NormalizeOr(Mathematics::Vector3(0.0f, 1.0f, 0.0f)), vertex.Normal);
                }
            }

            // Skinning weights: walk MDeformVert per source vertex and emit
            // per-engine-vertex (joint, weight) pairs. v1 caps at 4 influences
            // per the engine palette layout; AddVertexInfluence picks the
            // top-4 by magnitude.
            if (isSkinnedToOurArmature && meshDb->dvert)
            {
                const size_t vcount = mesh.Vertices.size();
                mesh.Joints0.assign(vcount * 4u, 0u);
                mesh.Weights0.assign(vcount * 4u, 0.0f);

                for (size_t vi = 0; vi < vcount; ++vi)
                {
                    const uint32_t srcVert = vertSourceVertex[vi];
                    if (static_cast<int>(srcVert) >= meshDb->totvert)
                        continue;
                    const Blender::MDeformVert& dv = meshDb->dvert[srcVert];
                    uint16_t* j4 = mesh.Joints0.data() + vi * 4u;
                    float*    w4 = mesh.Weights0.data() + vi * 4u;
                    for (int wi = 0; wi < dv.totweight; ++wi)
                    {
                        const Blender::MDeformWeight& dw = dv.dw[wi];
                        const int gi = dw.def_nr;
                        if (gi < 0 || gi >= static_cast<int>(vgroupToBone.size()))
                            continue;
                        const int32 boneIdx = vgroupToBone[static_cast<size_t>(gi)];
                        if (boneIdx < 0)
                            continue;
                        AddVertexInfluence(j4, w4, static_cast<uint32>(boneIdx), dw.weight);
                    }
                    NormalizeWeights(w4);
                }
                mesh.Skinned = !mesh.Vertices.empty()
                            && mesh.Joints0.size() == mesh.Vertices.size() * 4u
                            && mesh.Weights0.size() == mesh.Vertices.size() * 4u;
            }

            if (!mesh.Vertices.empty() && !mesh.Indices.empty())
            {
                const Blender::Material* slotMaterial =
                    ResolveSlotMaterial(meshDb, meshOwner, slot, chunkLengths, validMaterials);
                mesh.MaterialIndex = materialTable.Resolve(slotMaterial);
                totalVerts += mesh.Vertices.size();
                totalIndices += mesh.Indices.size();
                m_Meshes.push_back(std::move(mesh));
            }
        }
    }

    if (m_Materials.empty())
        m_Materials.push_back(MakeDefaultBlendMaterial());

    // ---------------------------------------------------------------
    // Animation: bake the FCurves of each Action to engine-space channels and
    // register one AnimationClip per Action in ClipStore under the model's
    // embedded clip GUID, as the FBX and glTF loaders do. No clip file is written.
    // ---------------------------------------------------------------

    // Scene framerate. Defaults to 24 fps (Blender's default) when the
    // scene block doesn't expose a custom rate. RenderData stores a
    // numerator (frs_sec, short) and denominator (frs_sec_base, float);
    // effective fps = frs_sec / frs_sec_base.
    float scenefps = 24.0f;
    if (const Blender::Scene* scene = reinterpret_cast<const Blender::Scene*>(blend.m_scene.first);
        scene != nullptr && scene->r.frs_sec > 0)
    {
        const float baseDen = scene->r.frs_sec_base > 0.0f ? scene->r.frs_sec_base : 1.0f;
        scenefps = static_cast<float>(scene->r.frs_sec) / baseDen;
        if (scenefps <= 0.0f) scenefps = 24.0f;
    }

    // Per-bone rotmode map for Euler FCurve evaluation order.
    FlatMap<std::string, short> boneRotModeMap;
    BuildBoneRotModeMap(blend.m_object, boneRotModeMap);

    // Walk Actions in source-file order. Only an action with channels is a clip of the model;
    // its animation index is its place in the clip list, so an action with no channels does
    // not move the GUID of a later clip.
    using namespace GameEngine::Animation;

    size_t actionCount = 0;
    size_t clipsRegistered = 0;
    size_t totalChannels = 0;
    size_t axisAngleSkipped = 0;
    for (const Blender::bAction* action = reinterpret_cast<const Blender::bAction*>(blend.m_action.first);
         action != nullptr;
         action = reinterpret_cast<const Blender::bAction*>(action->id.next))
    {
        const std::string actionName = StripIdPrefix(action->id.name);
        ++actionCount;

        // Bucket this Action's FCurves.
        BlendBucketMap buckets;
        CollectActionFCurves(action, &boneRotModeMap, scenefps, buckets);

        // Detect axis-angle FCurves before flattening (warn-once per Action).
        for (const Blender::FCurve* fc = static_cast<const Blender::FCurve*>(action->curves.first);
             fc != nullptr;
             fc = fc->next)
        {
            if (fc->rna_path && std::strstr(fc->rna_path, "rotation_axis_angle"))
            {
                ++axisAngleSkipped;
                break;
            }
        }

        // Flatten to AnimChannels. boneIndex is resolved from the
        // skeleton's name lookup when available; channels for unknown
        // bones still emit (with boneIndex==UINT32_MAX) so that the
        // retarget pipeline can resolve via targetNameId.
        std::vector<AnimChannel> channels;
        channels.reserve(buckets.size());
        for (auto& [key, bucket] : buckets)
        {
            uint32 boneIndex = std::numeric_limits<uint32>::max();
            if (const uint32* found = boneNameToIndex.Find(bucket.BoneName))
                boneIndex = *found;
            FlattenBucketToChannel(bucket, kBlenderUnitScale, boneIndex, axisConversion, channels);
        }

        if (channels.empty())
        {
            Logger::Log::Warning("ModelAsset::LoadFromBlendData '{}': action '{}' is not imported as a clip: "
                                 "it has no channels for this model",
                                 GetName(), actionName);
            continue;
        }

        // Compute clip duration from the action's frame_range when set;
        // otherwise from the max key time across channels.
        float duration = 0.0f;
        for (const auto& ch : channels)
        {
            for (const auto& k : ch.keys)
                duration = std::max(duration, k.time);
        }
        if (action->frame_end > action->frame_start && scenefps > 0.0f)
        {
            const float durFromAction =
                (action->frame_end - action->frame_start) / scenefps;
            // Prefer whichever is bigger — frame_end may be set but the
            // FCurves might extend beyond it (rare but possible).
            duration = std::max(duration, durFromAction);
        }

        const uint32 animationIndex = static_cast<uint32>(clipsRegistered);
        m_AnimationNames.emplace_back(actionName);
        const GUID clipGuid = MintEmbeddedClipGuid(animationIndex);
        auto clip = std::make_shared<AnimationClip>(clipGuid, GetPath());
        clip->SetSelectedAnimationIndex(animationIndex);
        clip->SetSource(AssetReference(GetGUID(), AssetType::Model, PathToUtf8(GetPath())), animationIndex);
        clip->SetChannelsAndDurationForTest(channels, duration);
        StageOrPublishRuntimeClip(clipGuid, std::move(clip));
        ++clipsRegistered;
        totalChannels += channels.size();
    }
    m_HasAnimations = clipsRegistered > 0;

    Logger::Log::Info("ModelAsset::LoadFromBlendData '{}' -> meshes={}, verts={}, indices={}, bones={}, actions={}, clips={}, channels={} (enumerated={}, earlySkip={}, attrSkip={}, fps={:.2f}, axisAngleSkipped={})",
                      GetName(),
                      m_Meshes.size(),
                      totalVerts,
                      totalIndices,
                      boneCount,
                      actionCount,
                      clipsRegistered,
                      totalChannels,
                      meshesEnumerated,
                      meshesEarlySkipZeroCounts,
                      meshesSkippedAttributeStorage,
                      scenefps,
                      axisAngleSkipped);
    if (meshesSkippedAttributeStorage > 0)
    {
        Logger::Log::Warning("ModelAsset::LoadFromBlendData '{}': {} mesh(es) skipped — Blender 4.0+ "
                             "renamed `poly_offset_indices` to `face_offset_indices` and fbtBlend's "
                             "name-based remap drops the field. Tracked as Phase B5 follow-up; "
                             "uniform-face heuristic covered quad/tri-only meshes.",
                             GetName(),
                             meshesSkippedAttributeStorage);
    }

    (void)modelPathForExternalTextures; // Phase B5 wires external-texture resolution.

    return !m_Meshes.empty() || m_HasAnimations || boneCount > 0;
}

#else  // !GE_HAVE_FBTBLEND

bool ModelAsset::LoadFromBlendData(std::span<const uint8>, const std::filesystem::path&, const FbxLoaderOptions&)
{
    m_LoadFailure = "this build reads no .blend file (built without GE_HAVE_FBTBLEND)";
    Logger::Log::Error("ModelAsset::LoadFromBlendData '{}': built without GE_HAVE_FBTBLEND, .blend support disabled",
                       GetName());
    return false;
}

#endif // GE_HAVE_FBTBLEND

} // namespace GameEngine

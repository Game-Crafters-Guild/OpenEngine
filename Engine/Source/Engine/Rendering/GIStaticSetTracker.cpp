#include "Engine/Rendering/GIStaticSetTracker.h"

#include "Engine/Rendering/DDGIEmissive.h"
#include "Engine/Rendering/DDGISceneService.h"
#include "Engine/Rendering/Material.h"
#include "Engine/Rendering/MaterialRegistry.h"
#include "Engine/Rendering/MaterialSystem.h"
#include "Rendering/Materials/MaterialAlphaMode.h"
#include "Types/Color.h"
#include "Types/Fnv1a.h"
#include "Types/StringId.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>

namespace GameEngine::Engine::Renderer
{

namespace
{

constexpr uint32_t kGenerationHalfMask = 0xFFFFu;

constexpr StringId kEmissiveColorName = HashStringId("emissive");
constexpr StringId kEmissionLuminanceName = HashStringId("emissionLuminance");

uint64_t HashCanonicalFloat(uint64_t hash, float value)
{
    // Collapse -0.0f to +0.0f so equivalent transforms never trigger spurious moves.
    const float normalized = (value == 0.0f) ? 0.0f : value;
    uint32_t bits = 0;
    std::memcpy(&bits, &normalized, sizeof(bits));
    return Hashing::Fnv1a64Value(hash, bits);
}

uint64_t ComputeInstanceTransformHash(const Rendering::GPUInstance& instance)
{
    uint64_t hash = Hashing::kFnv1a64OffsetBasis;
    const float* elements = instance.transform.Data();
    for (int i = 0; i < 16; ++i)
        hash = HashCanonicalFloat(hash, elements[i]);
    hash = Hashing::Fnv1a64(instance.sectorPacked, sizeof(instance.sectorPacked), hash);
    hash = HashCanonicalFloat(hash, instance.boundingCenter.x);
    hash = HashCanonicalFloat(hash, instance.boundingCenter.y);
    hash = HashCanonicalFloat(hash, instance.boundingCenter.z);
    hash = HashCanonicalFloat(hash, instance.boundingRadius);
    return hash;
}

uint64_t ComputeEmissiveColorHash(const DDGIEmissive& emissive)
{
    if (!(emissive.Color.r > 0.0f || emissive.Color.g > 0.0f || emissive.Color.b > 0.0f))
        return 0ull;
    uint64_t hash = Hashing::kFnv1a64OffsetBasis;
    hash = HashCanonicalFloat(hash, emissive.Color.r);
    hash = HashCanonicalFloat(hash, emissive.Color.g);
    hash = HashCanonicalFloat(hash, emissive.Color.b);
    return hash == 0ull ? 1ull : hash;
}

Mathematics::WorldPosition ComputeWorldCenter(const Mathematics::Vector3& localCenter, uint32_t sectorP0,
                                              uint32_t sectorP1)
{
    Mathematics::Vector3Int sector;
    Rendering::UnpackSector(sectorP0, sectorP1, sector.x, sector.y, sector.z);
    return Mathematics::WorldPosition::FromSector(sector, localCenter);
}

bool IsFinitePosition(const Mathematics::WorldPosition& p)
{
    return std::isfinite(p.X) && std::isfinite(p.Y) && std::isfinite(p.Z);
}

bool SpheresOverlap(const Mathematics::WorldPosition& c0, float r0, const Mathematics::WorldPosition& c1, float r1)
{
    if (!IsFinitePosition(c0) || !IsFinitePosition(c1))
        return false;
    const double rad0 = (std::isfinite(r0) && r0 > 0.0f) ? static_cast<double>(r0) : 0.0;
    const double rad1 = (std::isfinite(r1) && r1 > 0.0f) ? static_cast<double>(r1) : 0.0;
    const Mathematics::Vector3F64 delta = c1.ExactOffsetFrom(c0);
    const double distSq = delta.X * delta.X + delta.Y * delta.Y + delta.Z * delta.Z;
    const double sumR = rad0 + rad1;
    return std::isfinite(distSq) && distSq <= sumR * sumR;
}

void IncrementHalfGeneration(uint32_t& generation)
{
    const uint32_t next = (generation & kGenerationHalfMask) + 1u;
    generation = (next > kGenerationHalfMask) ? 1u : next;
}

int32_t FloorToClampedCell(double meters)
{
    if (!std::isfinite(meters))
        return 0;
    const double cell = std::floor(meters / static_cast<double>(GIStaticSetTracker::kGenerationGridCellMeters));
    const double clamped = std::clamp(cell, static_cast<double>(std::numeric_limits<int32_t>::min() + 1),
                                      static_cast<double>(std::numeric_limits<int32_t>::max() - 1));
    return static_cast<int32_t>(clamped);
}

uint64_t CountAffectedProbesOnAxis(double boxMin, double boxMax, double origin, double spacing, int32_t probeCount)
{
    if (!std::isfinite(boxMin) || !std::isfinite(boxMax) || boxMax < boxMin)
        return 0u;
    const double loFloat = std::ceil(((boxMin - spacing) - origin) / spacing);
    const double hiFloat = std::floor(((boxMax + spacing) - origin) / spacing);
    const double maxIndex = static_cast<double>(probeCount - 1);
    if (hiFloat < 0.0 || loFloat > maxIndex)
        return 0u;
    const int64_t lo = static_cast<int64_t>(std::clamp(loFloat, 0.0, maxIndex));
    const int64_t hi = static_cast<int64_t>(std::clamp(hiFloat, 0.0, maxIndex));
    return hi >= lo ? static_cast<uint64_t>(hi - lo + 1) : 0u;
}

bool ClipSegmentAxis(double origin, double delta, double boxMin, double boxMax, double& tMin, double& tMax)
{
    if (std::fabs(delta) < 1.0e-12)
        return origin >= boxMin && origin <= boxMax;
    const double invDelta = 1.0 / delta;
    double t0 = (boxMin - origin) * invDelta;
    double t1 = (boxMax - origin) * invDelta;
    if (!std::isfinite(t0) || !std::isfinite(t1))
        return false;
    if (t0 > t1)
        std::swap(t0, t1);
    tMin = std::max(tMin, t0);
    tMax = std::min(tMax, t1);
    return tMax >= tMin;
}

}  // namespace

GIChangeBox GIChangeBox::FromSphere(const Mathematics::WorldPosition& centerWS, float radius, uint64_t frameIndex)
{
    const double r = (std::isfinite(radius) && radius > 0.0f) ? static_cast<double>(radius) : 0.0;
    return GIChangeBox{
        Mathematics::WorldPosition{centerWS.X - r, centerWS.Y - r, centerWS.Z - r},
        Mathematics::WorldPosition{centerWS.X + r, centerWS.Y + r, centerWS.Z + r},
        frameIndex,
    };
}

GIChangeBox GIChangeBox::Union(const GIChangeBox& a, const GIChangeBox& b, uint64_t frameIndex)
{
    return GIChangeBox{
        Mathematics::WorldPosition::Min(a.MinWS, b.MinWS),
        Mathematics::WorldPosition::Max(a.MaxWS, b.MaxWS),
        frameIndex,
    };
}

bool GIChangeBox::ContainsPoint(const Mathematics::WorldPosition& pointWS) const
{
    if (!IsFinitePosition(pointWS) || !IsFinitePosition(MinWS) || !IsFinitePosition(MaxWS))
        return false;
    return pointWS.X >= MinWS.X && pointWS.X <= MaxWS.X && pointWS.Y >= MinWS.Y && pointWS.Y <= MaxWS.Y &&
           pointWS.Z >= MinWS.Z && pointWS.Z <= MaxWS.Z;
}

bool GIChangeBox::IntersectsBox(const Mathematics::WorldPosition& boxMinWS,
                                const Mathematics::WorldPosition& boxMaxWS) const
{
    if (!IsFinitePosition(boxMinWS) || !IsFinitePosition(boxMaxWS) || !IsFinitePosition(MinWS) ||
        !IsFinitePosition(MaxWS))
    {
        return false;
    }
    if (MinWS.X > MaxWS.X || MinWS.Y > MaxWS.Y || MinWS.Z > MaxWS.Z || boxMinWS.X > boxMaxWS.X ||
        boxMinWS.Y > boxMaxWS.Y || boxMinWS.Z > boxMaxWS.Z)
    {
        return false;
    }
    return MinWS.X <= boxMaxWS.X && MaxWS.X >= boxMinWS.X && MinWS.Y <= boxMaxWS.Y && MaxWS.Y >= boxMinWS.Y &&
           MinWS.Z <= boxMaxWS.Z && MaxWS.Z >= boxMinWS.Z;
}

bool GIChangeBox::IntersectsSegment(const Mathematics::WorldPosition& p0, const Mathematics::WorldPosition& p1) const
{
    if (!IsFinitePosition(p0) || !IsFinitePosition(p1) || !IsFinitePosition(MinWS) || !IsFinitePosition(MaxWS))
        return false;
    if (MinWS.X > MaxWS.X || MinWS.Y > MaxWS.Y || MinWS.Z > MaxWS.Z)
        return false;

    const Mathematics::Vector3F64 dir = p1.ExactOffsetFrom(p0);
    double tMin = 0.0;
    double tMax = 1.0;

    return ClipSegmentAxis(p0.X, dir.X, MinWS.X, MaxWS.X, tMin, tMax) &&
           ClipSegmentAxis(p0.Y, dir.Y, MinWS.Y, MaxWS.Y, tMin, tMax) &&
           ClipSegmentAxis(p0.Z, dir.Z, MinWS.Z, MaxWS.Z, tMin, tMax) && tMax >= 0.0 && tMin <= 1.0;
}

void GIStaticSetTracker::Reset()
{
    m_Slots.clear();
    m_NonStaticBitset.clear();
    m_ActiveMovers.clear();
    m_ChangedSlotScratch.clear();
    m_ReleasedSlotScratch.clear();
    m_ReleasedInstanceScratch.clear();
    m_ChangeBoxes.clear();
    m_GenerationGrid.Clear();
    m_GlobalGeneration = 0;
    m_EmissiveHashByMaterialSlot.clear();
    m_IsFoliageByMaterialSlot.clear();
    m_LastMaterialStamp = {};
    m_HaveMaterialStamp = false;
    m_ChangeCursor = 0;
    m_ReleaseCursor = 0;
    m_LastUpdatedFrameIndex = 0;
    m_LastFinestProbeSpacingMeters = 0.0f;
    m_VisitSerial = 0;
    m_HasUpdated = false;
    m_MaskEpoch = 0;
    m_TotalChangeBoxesEmitted = 0;
    m_FrameChangeBoxCount = 0;
    m_StreamingGridBumps = 0;
    m_FastPathTickCount = 0;
    m_LastTickVisitedSlotCount = 0;
    m_StaticCount = 0;
    m_MoverCount = 0;
    m_SkinnedCount = 0;
    m_SubProbeMoverCount = 0;
    m_FoliageCount = 0;
}

GIStaticSetTracker::Class GIStaticSetTracker::GetSlotClass(uint32_t slotIndex) const
{
    if (slotIndex >= m_Slots.size() || !m_Slots[slotIndex].Live)
        return Class::Unknown;
    return m_Slots[slotIndex].MobilityClass;
}

bool GIStaticSetTracker::IsMoverSlot(uint32_t slotIndex) const
{
    const Class mobility = GetSlotClass(slotIndex);
    return mobility == Class::Mover || mobility == Class::SubProbeMover;
}

bool GIStaticSetTracker::IsFoliageMaterial(uint32_t gpuSceneMaterialIndex) const
{
    return gpuSceneMaterialIndex < m_IsFoliageByMaterialSlot.size() &&
           m_IsFoliageByMaterialSlot[gpuSceneMaterialIndex] != 0u;
}

uint64_t GIStaticSetTracker::EmissiveHashForMaterial(uint32_t gpuSceneMaterialIndex) const
{
    if (gpuSceneMaterialIndex >= m_EmissiveHashByMaterialSlot.size())
        return 0ull;
    return m_EmissiveHashByMaterialSlot[gpuSceneMaterialIndex];
}

bool GIStaticSetTracker::RefreshMaterialMetadata(const MaterialSystem* materials)
{
    if (!materials)
        return false;
    const MaterialRegistryStamp stamp = materials->GetRegistryStamp();
    if (m_HaveMaterialStamp && stamp == m_LastMaterialStamp)
        return false;
    m_LastMaterialStamp = stamp;
    m_HaveMaterialStamp = true;

    std::vector<uint64_t> nextEmissive(m_EmissiveHashByMaterialSlot.size(), 0ull);
    std::vector<uint8_t> nextFoliage(m_IsFoliageByMaterialSlot.size(), 0u);
    materials->Registry().ForEach(
        [&nextEmissive, &nextFoliage](const GUID&, const Material& material)
        {
            const uint32_t slotIndex = material.GetGpuSceneMaterialIndex();
            if (slotIndex == Material::kInvalidSSBOIndex)
                return;
            if (slotIndex >= nextEmissive.size())
            {
                nextEmissive.resize(slotIndex + 1u, 0ull);
                nextFoliage.resize(slotIndex + 1u, 0u);
            }
            Mathematics::Vector3 tintLanes(0.0f, 0.0f, 0.0f);
            material.GetVector(kEmissiveColorName, tintLanes.v, 3);
            const ColorLinear tint(tintLanes.x, tintLanes.y, tintLanes.z);
            const float nits = material.GetFloat(kEmissionLuminanceName, 0.0f);
            nextEmissive[slotIndex] = ComputeEmissiveColorHash(ComputeDDGIEmissive(tint, nits));
            nextFoliage[slotIndex] = (material.GetAlphaMode() == MaterialAlphaMode::Mask) ? 1u : 0u;
        });

    const bool emissiveChanged = (nextEmissive != m_EmissiveHashByMaterialSlot);
    const bool foliageChanged = (nextFoliage != m_IsFoliageByMaterialSlot);
    m_EmissiveHashByMaterialSlot = std::move(nextEmissive);
    m_IsFoliageByMaterialSlot = std::move(nextFoliage);
    if (foliageChanged)
    {
        ++m_MaskEpoch;
        m_FoliageCount = 0u;
        for (SlotState& slot : m_Slots)
        {
            if (!slot.Live)
                continue;
            slot.IsFoliage = IsFoliageMaterial(slot.LastMaterialIndex);
            if (slot.IsFoliage)
                ++m_FoliageCount;
        }
    }
    return emissiveChanged;
}

void GIStaticSetTracker::AddToClassCount(Class mobilityClass)
{
    switch (mobilityClass)
    {
    case Class::Static:
        ++m_StaticCount;
        break;
    case Class::Mover:
        ++m_MoverCount;
        break;
    case Class::Skinned:
        ++m_SkinnedCount;
        break;
    case Class::SubProbeMover:
        ++m_SubProbeMoverCount;
        break;
    case Class::Unknown:
        break;
    }
}

void GIStaticSetTracker::RemoveFromClassCount(Class mobilityClass)
{
    switch (mobilityClass)
    {
    case Class::Static:
        if (m_StaticCount > 0u)
            --m_StaticCount;
        break;
    case Class::Mover:
        if (m_MoverCount > 0u)
            --m_MoverCount;
        break;
    case Class::Skinned:
        if (m_SkinnedCount > 0u)
            --m_SkinnedCount;
        break;
    case Class::SubProbeMover:
        if (m_SubProbeMoverCount > 0u)
            --m_SubProbeMoverCount;
        break;
    case Class::Unknown:
        break;
    }
}

void GIStaticSetTracker::ResizeNonStaticBitset(size_t slotCount)
{
    const size_t wordCount = (slotCount + 31u) / 32u;
    m_NonStaticBitset.resize(wordCount, 0u);
    const size_t remBits = slotCount & 31u;
    if (remBits != 0u && !m_NonStaticBitset.empty())
        m_NonStaticBitset.back() &= (1u << remBits) - 1u;
}

void GIStaticSetTracker::SetNonStaticBit(uint32_t slotIndex, bool nonStatic)
{
    const size_t wordIndex = static_cast<size_t>(slotIndex >> 5u);
    if (wordIndex >= m_NonStaticBitset.size())
        return;
    const uint32_t bit = 1u << (slotIndex & 31u);
    if (nonStatic)
        m_NonStaticBitset[wordIndex] |= bit;
    else
        m_NonStaticBitset[wordIndex] &= ~bit;
}

void GIStaticSetTracker::UpdateSlotFoliage(SlotState& slot, uint32_t materialIndex)
{
    const bool nowFoliage = IsFoliageMaterial(materialIndex);
    if (slot.IsFoliage != nowFoliage)
    {
        if (nowFoliage)
            ++m_FoliageCount;
        else if (m_FoliageCount > 0u)
            --m_FoliageCount;
        slot.IsFoliage = nowFoliage;
    }
    slot.LastMaterialIndex = materialIndex;
}

void GIStaticSetTracker::AddActiveMover(uint32_t slotIndex)
{
    if (slotIndex >= m_Slots.size() || m_Slots[slotIndex].InActiveMovers)
        return;
    m_Slots[slotIndex].InActiveMovers = true;
    m_ActiveMovers.push_back(slotIndex);
}

void GIStaticSetTracker::EmitChangeBox(const GIChangeBox& box, uint64_t frameIndex)
{
    if (!IsFinitePosition(box.MinWS) || !IsFinitePosition(box.MaxWS))
        return;
    if (m_FrameChangeBoxCount < kMaxChangeBoxesPerFrame)
    {
        GIChangeBox stamped = box;
        stamped.FrameIndex = frameIndex;
        m_ChangeBoxes.push_back(stamped);
        ++m_FrameChangeBoxCount;
        ++m_TotalChangeBoxesEmitted;
        return;
    }
    BumpRegion(box);
}

void GIStaticSetTracker::ClearSlot(uint32_t slotIndex, bool emitStaticDepartureBox, bool escalateToGrid,
                                   uint64_t frameIndex, const GIChangeBox* overrideDepartureBounds)
{
    if (slotIndex >= m_Slots.size() || !m_Slots[slotIndex].Live)
        return;
    SlotState& slot = m_Slots[slotIndex];
    if (emitStaticDepartureBox && slot.MobilityClass == Class::Static)
    {
        const GIChangeBox bounds =
            overrideDepartureBounds ? *overrideDepartureBounds
                                    : GIChangeBox::FromSphere(slot.LastCenterWS, slot.LastRadius, frameIndex);
        if (escalateToGrid)
            BumpRegion(bounds);
        else
            EmitChangeBox(bounds, frameIndex);
    }
    if (slot.MobilityClass == Class::Mover || slot.MobilityClass == Class::SubProbeMover)
        ++m_MaskEpoch;
    RemoveFromClassCount(slot.MobilityClass);
    if (slot.IsFoliage)
    {
        if (m_FoliageCount > 0u)
            --m_FoliageCount;
        slot.IsFoliage = false;
    }
    slot.LastMaterialIndex = 0u;
    slot.Live = false;
    slot.MobilityClass = Class::Unknown;
    SetNonStaticBit(slotIndex, false);
    slot.LastTransformHash = 0;
    slot.LastEmissiveHash = 0;
    slot.LastRadius = 0.0f;
}

void GIStaticSetTracker::CompactActiveMovers()
{
    std::erase_if(m_ActiveMovers,
                  [this](uint32_t slotIndex)
                  {
                      if (slotIndex >= m_Slots.size())
                          return true;
                      SlotState& slot = m_Slots[slotIndex];
                      if (!slot.Live || slot.MobilityClass != Class::Mover)
                      {
                          slot.InActiveMovers = false;
                          return true;
                      }
                      return false;
                  });
}

void GIStaticSetTracker::ProcessSlot(uint32_t slotIndex, const Rendering::GPUInstance& inst,
                                     const Rendering::GPUScene& scene, uint64_t frameIndex, float subProbeThreshold,
                                     bool isInitialBaseline, bool releaseLogOverflowed)
{
    SlotState& slot = m_Slots[slotIndex];
    const bool nowLive = (inst.meshIndex != Rendering::GPUScene::kTombstoneMeshIndex) && DDGITracesInstance(inst);

    if (!nowLive)
    {
        if (slot.Live)
        {
            ClearSlot(slotIndex, /*emitStaticDepartureBox=*/!isInitialBaseline,
                      /*escalateToGrid=*/releaseLogOverflowed, frameIndex);
        }
        return;
    }

    const uint32_t continuityStamp = scene.GetInstanceContinuityStamp(slotIndex);
    const uint64_t transformHash = ComputeInstanceTransformHash(inst);
    const uint64_t emissiveHash = EmissiveHashForMaterial(inst.materialIndex);
    const Mathematics::WorldPosition centerWS =
        ComputeWorldCenter(inst.boundingCenter, inst.sectorPacked[0], inst.sectorPacked[1]);
    const GIChangeBox currentBounds = GIChangeBox::FromSphere(centerWS, inst.boundingRadius, frameIndex);
    const bool isSkinned = inst.skinPaletteOffset != 0u;
    const bool isSubProbe = !isSkinned && (subProbeThreshold > 0.0f) && (inst.boundingRadius < subProbeThreshold);

    const bool isNewTenant = !slot.Live || slot.LastContinuityStamp != continuityStamp;
    if (isNewTenant)
    {
        if (slot.Live)
        {
            ClearSlot(slotIndex, /*emitStaticDepartureBox=*/!isInitialBaseline,
                      /*escalateToGrid=*/releaseLogOverflowed, frameIndex);
        }

        Class initialClass = Class::Static;
        if (isSkinned)
            initialClass = Class::Skinned;
        else if (isSubProbe)
            initialClass = Class::SubProbeMover;

        slot.Live = true;
        slot.MobilityClass = initialClass;
        SetNonStaticBit(slotIndex, initialClass != Class::Static);
        slot.LastContinuityStamp = continuityStamp;
        slot.LastTransformHash = transformHash;
        slot.LastEmissiveHash = emissiveHash;
        slot.LastMovedFrame = frameIndex;
        slot.LastCenterWS = centerWS;
        slot.LastRadius = inst.boundingRadius;
        AddToClassCount(initialClass);
        UpdateSlotFoliage(slot, inst.materialIndex);
        if (!isInitialBaseline)
        {
            if (initialClass == Class::Static)
                EmitChangeBox(currentBounds, frameIndex);
            ++m_MaskEpoch;
        }
        return;
    }

    if (isSkinned)
    {
        if (slot.MobilityClass != Class::Skinned)
        {
            if (slot.MobilityClass == Class::Static && !isInitialBaseline)
            {
                EmitChangeBox(GIChangeBox::FromSphere(slot.LastCenterWS, slot.LastRadius, frameIndex), frameIndex);
            }
            RemoveFromClassCount(slot.MobilityClass);
            slot.MobilityClass = Class::Skinned;
            SetNonStaticBit(slotIndex, true);
            AddToClassCount(Class::Skinned);
            ++m_MaskEpoch;
        }
        slot.LastTransformHash = transformHash;
        slot.LastEmissiveHash = emissiveHash;
        slot.LastCenterWS = centerWS;
        slot.LastRadius = inst.boundingRadius;
        UpdateSlotFoliage(slot, inst.materialIndex);
        return;
    }

    if (isSubProbe)
    {
        if (slot.MobilityClass != Class::SubProbeMover)
        {
            if (slot.MobilityClass == Class::Static && !isInitialBaseline)
            {
                EmitChangeBox(GIChangeBox::FromSphere(slot.LastCenterWS, slot.LastRadius, frameIndex), frameIndex);
            }
            RemoveFromClassCount(slot.MobilityClass);
            slot.MobilityClass = Class::SubProbeMover;
            SetNonStaticBit(slotIndex, true);
            AddToClassCount(Class::SubProbeMover);
            ++m_MaskEpoch;
        }
        slot.LastTransformHash = transformHash;
        slot.LastEmissiveHash = emissiveHash;
        slot.LastCenterWS = centerWS;
        slot.LastRadius = inst.boundingRadius;
        UpdateSlotFoliage(slot, inst.materialIndex);
        return;
    }

    if (slot.MobilityClass == Class::Skinned || slot.MobilityClass == Class::SubProbeMover)
    {
        RemoveFromClassCount(slot.MobilityClass);
        slot.MobilityClass = Class::Static;
        SetNonStaticBit(slotIndex, false);
        AddToClassCount(Class::Static);
        ++m_MaskEpoch;
        if (!isInitialBaseline)
            EmitChangeBox(currentBounds, frameIndex);
        slot.LastTransformHash = transformHash;
        slot.LastEmissiveHash = emissiveHash;
        slot.LastMovedFrame = frameIndex;
        slot.LastCenterWS = centerWS;
        slot.LastRadius = inst.boundingRadius;
        UpdateSlotFoliage(slot, inst.materialIndex);
        return;
    }

    const bool moved = (transformHash != slot.LastTransformHash);
    if (slot.MobilityClass == Class::Static)
    {
        if (moved)
        {
            const GIChangeBox oldBounds = GIChangeBox::FromSphere(slot.LastCenterWS, slot.LastRadius, frameIndex);
            const bool overlap = SpheresOverlap(slot.LastCenterWS, slot.LastRadius, centerWS, inst.boundingRadius);
            RemoveFromClassCount(Class::Static);
            slot.MobilityClass = Class::Mover;
            SetNonStaticBit(slotIndex, true);
            AddToClassCount(Class::Mover);
            slot.LastMovedFrame = frameIndex;
            AddActiveMover(slotIndex);
            ++m_MaskEpoch;
            if (overlap)
            {
                EmitChangeBox(GIChangeBox::Union(oldBounds, currentBounds, frameIndex), frameIndex);
            }
            else
            {
                EmitChangeBox(oldBounds, frameIndex);
                EmitChangeBox(currentBounds, frameIndex);
            }
        }
        else if (emissiveHash != slot.LastEmissiveHash)
        {
            EmitChangeBox(currentBounds, frameIndex);
        }
    }
    else if (slot.MobilityClass == Class::Mover)
    {
        if (moved)
        {
            slot.LastMovedFrame = frameIndex;
            AddActiveMover(slotIndex);
        }
        else if (frameIndex >= slot.LastMovedFrame && (frameIndex - slot.LastMovedFrame) >= kMoverStillFrames)
        {
            RemoveFromClassCount(Class::Mover);
            slot.MobilityClass = Class::Static;
            SetNonStaticBit(slotIndex, false);
            AddToClassCount(Class::Static);
            ++m_MaskEpoch;
            EmitChangeBox(currentBounds, frameIndex);
        }
    }

    slot.LastTransformHash = transformHash;
    slot.LastEmissiveHash = emissiveHash;
    slot.LastCenterWS = centerWS;
    slot.LastRadius = inst.boundingRadius;
    UpdateSlotFoliage(slot, inst.materialIndex);
}

void GIStaticSetTracker::Update(uint64_t frameIndex, const Rendering::GPUScene& scene, float finestProbeSpacingMeters,
                                const MaterialSystem* materials)
{
    ++m_UpdateCount;
    m_LastTickVisitedSlotCount = 0u;
    m_FrameChangeBoxCount = 0u;
    std::erase_if(m_ChangeBoxes,
                  [frameIndex](const GIChangeBox& box)
                  { return frameIndex >= box.FrameIndex && (frameIndex - box.FrameIndex) >= kChangeBoxRetentionFrames; });

    const bool emissiveChanged = RefreshMaterialMetadata(materials);
    const uint64_t changeCount = scene.GetChangedInstanceSlotCount();
    const uint64_t releaseCount = scene.GetReleasedSlotCount();
    const std::vector<Rendering::GPUInstance>& instances = scene.GetInstances();
    const float clampedSpacing = (std::isfinite(finestProbeSpacingMeters) && finestProbeSpacingMeters > 0.0f)
                                     ? finestProbeSpacingMeters
                                     : 0.0f;
    const bool spacingChanged = m_HasUpdated && (clampedSpacing != m_LastFinestProbeSpacingMeters);

    // Quiet-scene fast path: when GPUScene recorded no CPU-side mutations or releases and neither
    // emissive metadata nor probe spacing changed, visit only active rigid movers (O(movers)).
    if (m_HasUpdated && scene.IsChangedSlotLogEnabled() && changeCount == m_ChangeCursor &&
        releaseCount == m_ReleaseCursor && !emissiveChanged && !spacingChanged && instances.size() == m_Slots.size())
    {
        ++m_FastPathTickCount;
        bool anyPromoted = false;
        for (uint32_t slotIndex : m_ActiveMovers)
        {
            if (slotIndex >= m_Slots.size())
                continue;
            ++m_LastTickVisitedSlotCount;
            SlotState& slot = m_Slots[slotIndex];
            if (!slot.Live || slot.MobilityClass != Class::Mover)
                continue;
            if (frameIndex >= slot.LastMovedFrame && (frameIndex - slot.LastMovedFrame) >= kMoverStillFrames)
            {
                RemoveFromClassCount(Class::Mover);
                slot.MobilityClass = Class::Static;
                SetNonStaticBit(slotIndex, false);
                AddToClassCount(Class::Static);
                ++m_MaskEpoch;
                EmitChangeBox(GIChangeBox::FromSphere(slot.LastCenterWS, slot.LastRadius, frameIndex), frameIndex);
                anyPromoted = true;
            }
        }
        if (anyPromoted)
            CompactActiveMovers();
        m_LastUpdatedFrameIndex = frameIndex;
        return;
    }

    const bool isInitialBaseline = !m_HasUpdated;
    m_LastFinestProbeSpacingMeters = clampedSpacing;

    // Drain GPUScene's release log using ReadReleasedSlotsSince so bulk releases (> 1,024 slots)
    // and same-frame update-then-remove departures preserve prior Static bounds.
    bool releaseLogOverflowed = false;
    if (m_HasUpdated && releaseCount > m_ReleaseCursor)
    {
        m_ReleasedSlotScratch.clear();
        m_ReleasedInstanceScratch.clear();
        const bool slotsOk = scene.ReadReleasedSlotsSince(m_ReleaseCursor, m_ReleasedSlotScratch);
        std::vector<Rendering::GPUInstance>& releasedInstances = m_ReleasedInstanceScratch;
        const bool instancesOk = scene.ForEachReleasedInstanceSince(
            m_ReleaseCursor,
            [&releasedInstances](const Rendering::GPUInstance& released) { releasedInstances.push_back(released); });

        if (slotsOk)
        {
            const bool bulkRelease = m_ReleasedSlotScratch.size() > kMaxChangeBoxesPerFrame;
            const bool haveReleasedBounds = instancesOk && releasedInstances.size() == m_ReleasedSlotScratch.size();
            for (size_t i = 0; i < m_ReleasedSlotScratch.size(); ++i)
            {
                const uint32_t slotIndex = m_ReleasedSlotScratch[i];
                if (slotIndex >= m_Slots.size() || !m_Slots[slotIndex].Live)
                    continue;
                const SlotState& slot = m_Slots[slotIndex];
                GIChangeBox departureBox = GIChangeBox::FromSphere(slot.LastCenterWS, slot.LastRadius, frameIndex);
                if (haveReleasedBounds)
                {
                    // The row's own bounds: the static set traces the mesh, with no caster reach.
                    const Rendering::GPUInstance& released = releasedInstances[i];
                    const Mathematics::WorldPosition center = ComputeWorldCenter(
                        released.boundingCenter, released.sectorPacked[0], released.sectorPacked[1]);
                    const float radius = (released.boundingRadius > 0.0f) ? released.boundingRadius : slot.LastRadius;
                    const GIChangeBox releasedBox = GIChangeBox::FromSphere(center, radius, frameIndex);
                    departureBox = GIChangeBox::Union(departureBox, releasedBox, frameIndex);
                }
                ClearSlot(slotIndex, /*emitStaticDepartureBox=*/true, /*escalateToGrid=*/bulkRelease, frameIndex,
                          &departureBox);
            }
        }
        else
        {
            releaseLogOverflowed = true;
        }
    }
    m_ReleaseCursor = releaseCount;

    // Resize slot state to match GPUScene, emitting departure boxes for trimmed tail slots.
    if (instances.size() < m_Slots.size())
    {
        for (size_t i = instances.size(); i < m_Slots.size(); ++i)
        {
            ClearSlot(static_cast<uint32_t>(i), /*emitStaticDepartureBox=*/!isInitialBaseline,
                      /*escalateToGrid=*/releaseLogOverflowed, frameIndex);
        }
        m_Slots.resize(instances.size());
        ResizeNonStaticBitset(instances.size());
    }
    else if (instances.size() > m_Slots.size())
    {
        m_Slots.resize(instances.size());
        ResizeNonStaticBitset(instances.size());
    }

    const float subProbeThreshold = 0.5f * clampedSpacing;

    // Incremental O(changed + movers) path: visit only slots mutated in GPUScene since m_ChangeCursor
    // plus active rigid movers so resting movers still promote on moving frames.
    const bool useIncremental = !isInitialBaseline && !emissiveChanged && !spacingChanged && !releaseLogOverflowed &&
                                scene.ReadChangedInstanceSlotsSince(m_ChangeCursor, m_ChangedSlotScratch);
    m_ChangeCursor = changeCount;

    if (useIncremental)
    {
        if (++m_VisitSerial == 0u)
        {
            for (SlotState& slot : m_Slots)
                slot.LastVisitSerial = 0u;
            m_VisitSerial = 1u;
        }
        const uint32_t visitSerial = m_VisitSerial;
        const uint32_t instanceCount = static_cast<uint32_t>(instances.size());

        for (uint32_t slotIndex : m_ChangedSlotScratch)
        {
            if (slotIndex >= instanceCount || m_Slots[slotIndex].LastVisitSerial == visitSerial)
                continue;
            m_Slots[slotIndex].LastVisitSerial = visitSerial;
            ++m_LastTickVisitedSlotCount;
            ProcessSlot(slotIndex, instances[slotIndex], scene, frameIndex, subProbeThreshold, isInitialBaseline,
                        releaseLogOverflowed);
        }
        for (uint32_t slotIndex : m_ActiveMovers)
        {
            if (slotIndex >= instanceCount || m_Slots[slotIndex].LastVisitSerial == visitSerial)
                continue;
            m_Slots[slotIndex].LastVisitSerial = visitSerial;
            ++m_LastTickVisitedSlotCount;
            ProcessSlot(slotIndex, instances[slotIndex], scene, frameIndex, subProbeThreshold, isInitialBaseline,
                        releaseLogOverflowed);
        }
    }
    else
    {
        for (uint32_t slotIndex = 0; slotIndex < static_cast<uint32_t>(instances.size()); ++slotIndex)
        {
            ++m_LastTickVisitedSlotCount;
            ProcessSlot(slotIndex, instances[slotIndex], scene, frameIndex, subProbeThreshold, isInitialBaseline,
                        releaseLogOverflowed);
        }
    }

    CompactActiveMovers();
    m_LastUpdatedFrameIndex = frameIndex;
    m_HasUpdated = true;
}

bool GIStaticSetTracker::HasChangeBoxIntersecting(const Mathematics::WorldPosition& boxMinWS,
                                                  const Mathematics::WorldPosition& boxMaxWS,
                                                  uint64_t sinceFrame) const
{
    for (const GIChangeBox& box : m_ChangeBoxes)
    {
        if (box.FrameIndex > sinceFrame && box.IntersectsBox(boxMinWS, boxMaxWS))
            return true;
    }
    return false;
}

std::vector<GIChangeBox> GIStaticSetTracker::GetRecentChangeBoxes(uint64_t sinceFrame) const
{
    std::vector<GIChangeBox> out;
    out.reserve(m_ChangeBoxes.size());
    for (const GIChangeBox& box : m_ChangeBoxes)
    {
        if (box.FrameIndex > sinceFrame)
            out.push_back(box);
    }
    return out;
}

bool GIStaticSetTracker::SegmentCrossesNewerBox(const Mathematics::WorldPosition& p0,
                                                const Mathematics::WorldPosition& p1, uint64_t sinceFrame) const
{
    for (const GIChangeBox& box : m_ChangeBoxes)
    {
        if (box.FrameIndex > sinceFrame && box.IntersectsSegment(p0, p1))
            return true;
    }
    return false;
}

bool GIStaticSetTracker::PointInsideNewerBox(const Mathematics::WorldPosition& pointWS, uint64_t sinceFrame) const
{
    for (const GIChangeBox& box : m_ChangeBoxes)
    {
        if (box.FrameIndex > sinceFrame && box.ContainsPoint(pointWS))
            return true;
    }
    return false;
}

Mathematics::Vector3Int GIStaticSetTracker::WorldToGenerationCell(const Mathematics::WorldPosition& posWS)
{
    return Mathematics::Vector3Int(FloorToClampedCell(posWS.X), FloorToClampedCell(posWS.Y),
                                   FloorToClampedCell(posWS.Z));
}

void GIStaticSetTracker::BumpRegion(const GIChangeBox& boundsWS)
{
    if (!IsFinitePosition(boundsWS.MinWS) || !IsFinitePosition(boundsWS.MaxWS))
        return;
    if (boundsWS.MaxWS.X < boundsWS.MinWS.X || boundsWS.MaxWS.Y < boundsWS.MinWS.Y ||
        boundsWS.MaxWS.Z < boundsWS.MinWS.Z)
    {
        return;
    }

    const Mathematics::Vector3Int minCell = WorldToGenerationCell(boundsWS.MinWS);
    const Mathematics::Vector3Int maxCell = WorldToGenerationCell(boundsWS.MaxWS);

    // Compute cell spans in int64_t to prevent signed int32_t overflow at extreme coordinates.
    const int64_t spanX = static_cast<int64_t>(maxCell.x) - static_cast<int64_t>(minCell.x) + 1;
    const int64_t spanY = static_cast<int64_t>(maxCell.y) - static_cast<int64_t>(minCell.y) + 1;
    const int64_t spanZ = static_cast<int64_t>(maxCell.z) - static_cast<int64_t>(minCell.z) + 1;
    if (spanX <= 0 || spanY <= 0 || spanZ <= 0)
        return;

    constexpr int64_t kMaxBump = static_cast<int64_t>(kMaxGenerationCellsPerBump);
    const bool oversized = (spanX > kMaxBump) || (spanY > kMaxBump) || (spanZ > kMaxBump) ||
                           (spanX * spanY > kMaxBump) || (spanX * spanY * spanZ > kMaxBump);
    if (oversized)
    {
        IncrementHalfGeneration(m_GlobalGeneration);
        ++m_StreamingGridBumps;
        return;
    }

    const size_t bumpVolume = static_cast<size_t>(spanX * spanY * spanZ);
    if (m_GenerationGrid.Size() + bumpVolume > kMaxGenerationGridCells)
    {
        m_GenerationGrid.Clear();
        IncrementHalfGeneration(m_GlobalGeneration);
        ++m_StreamingGridBumps;
        return;
    }

    // Iterate in GIGenerationCellLess order (x outer, y middle, z inner) for sorted FlatMap inserts.
    for (int32_t x = minCell.x; x <= maxCell.x; ++x)
    {
        for (int32_t y = minCell.y; y <= maxCell.y; ++y)
        {
            for (int32_t z = minCell.z; z <= maxCell.z; ++z)
            {
                uint32_t& generation = m_GenerationGrid.GetOrInsert(Mathematics::Vector3Int{x, y, z});
                IncrementHalfGeneration(generation);
            }
        }
    }
    ++m_StreamingGridBumps;
}

void GIStaticSetTracker::OnHeightPageArrived(const GIChangeBox& pageBoundsWS)
{
    BumpRegion(pageBoundsWS);
}

uint64_t GIStaticSetTracker::ComputeRegionGenerationSignature(const Mathematics::WorldPosition& boxMinWS,
                                                              const Mathematics::WorldPosition& boxMaxWS) const
{
    uint64_t hash = Hashing::Fnv1a64Value(Hashing::kFnv1a64OffsetBasis, m_GlobalGeneration & kGenerationHalfMask);
    if (m_GenerationGrid.Empty() || !IsFinitePosition(boxMinWS) || !IsFinitePosition(boxMaxWS))
        return hash;
    if (boxMaxWS.X < boxMinWS.X || boxMaxWS.Y < boxMinWS.Y || boxMaxWS.Z < boxMinWS.Z)
        return hash;

    const Mathematics::Vector3Int minCell = WorldToGenerationCell(boxMinWS);
    const Mathematics::Vector3Int maxCell = WorldToGenerationCell(boxMaxWS);
    const int64_t spanX = static_cast<int64_t>(maxCell.x) - static_cast<int64_t>(minCell.x) + 1;
    const int64_t spanY = static_cast<int64_t>(maxCell.y) - static_cast<int64_t>(minCell.y) + 1;
    const int64_t spanZ = static_cast<int64_t>(maxCell.z) - static_cast<int64_t>(minCell.z) + 1;
    if (spanX <= 0 || spanY <= 0 || spanZ <= 0)
        return hash;

    const bool lookupByCell = (spanX <= 16 && spanY <= 16 && spanZ <= 16) &&
                              (static_cast<size_t>(spanX * spanY * spanZ) <= m_GenerationGrid.Size());
    if (lookupByCell)
    {
        for (int32_t x = minCell.x; x <= maxCell.x; ++x)
        {
            for (int32_t y = minCell.y; y <= maxCell.y; ++y)
            {
                for (int32_t z = minCell.z; z <= maxCell.z; ++z)
                {
                    if (const uint32_t* found = m_GenerationGrid.Find(Mathematics::Vector3Int{x, y, z}))
                    {
                        hash = Hashing::Fnv1a64Value(hash, x);
                        hash = Hashing::Fnv1a64Value(hash, y);
                        hash = Hashing::Fnv1a64Value(hash, z);
                        hash = Hashing::Fnv1a64Value(hash, *found & kGenerationHalfMask);
                    }
                }
            }
        }
        return hash;
    }

    for (const auto& entry : m_GenerationGrid)
    {
        const Mathematics::Vector3Int& cell = entry.first;
        if (cell.x < minCell.x || cell.x > maxCell.x || cell.y < minCell.y || cell.y > maxCell.y ||
            cell.z < minCell.z || cell.z > maxCell.z)
        {
            continue;
        }
        hash = Hashing::Fnv1a64Value(hash, cell.x);
        hash = Hashing::Fnv1a64Value(hash, cell.y);
        hash = Hashing::Fnv1a64Value(hash, cell.z);
        hash = Hashing::Fnv1a64Value(hash, entry.second & kGenerationHalfMask);
    }
    return hash;
}

uint32_t GIStaticSetTracker::GetCellGeneration(const Mathematics::WorldPosition& posWS) const
{
    const uint32_t* found = m_GenerationGrid.Find(WorldToGenerationCell(posWS));
    const uint32_t cellGen = found ? (*found & kGenerationHalfMask) : 0u;
    return ((m_GlobalGeneration & kGenerationHalfMask) << 16) | cellGen;
}

bool GIStaticSetTracker::IsRegionStale(const Mathematics::WorldPosition& posWS, uint32_t recordedGeneration) const
{
    return GetCellGeneration(posWS) != recordedGeneration;
}

uint32_t GIStaticSetTracker::CountAffectedProbes(const GIChangeBox& changeBox,
                                                 const Mathematics::WorldPosition& gridMinWS,
                                                 const Mathematics::Vector3& gridSpacing,
                                                 const Mathematics::Vector3Int& probeCount)
{
    if (probeCount.x <= 0 || probeCount.y <= 0 || probeCount.z <= 0)
        return 0u;
    if (!(gridSpacing.x > 0.0f) || !(gridSpacing.y > 0.0f) || !(gridSpacing.z > 0.0f))
        return 0u;

    const uint64_t nx = CountAffectedProbesOnAxis(changeBox.MinWS.X, changeBox.MaxWS.X, gridMinWS.X,
                                                  static_cast<double>(gridSpacing.x), probeCount.x);
    const uint64_t ny = CountAffectedProbesOnAxis(changeBox.MinWS.Y, changeBox.MaxWS.Y, gridMinWS.Y,
                                                  static_cast<double>(gridSpacing.y), probeCount.y);
    const uint64_t nz = CountAffectedProbesOnAxis(changeBox.MinWS.Z, changeBox.MaxWS.Z, gridMinWS.Z,
                                                  static_cast<double>(gridSpacing.z), probeCount.z);
    const uint64_t total = nx * ny * nz;
    return static_cast<uint32_t>(std::min<uint64_t>(total, std::numeric_limits<uint32_t>::max()));
}

}  // namespace GameEngine::Engine::Renderer

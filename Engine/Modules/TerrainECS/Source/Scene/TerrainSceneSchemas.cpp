#include "Scene/SceneSchemaRegistry.h"
#include "Scene/SceneValue.h"
#include "Scene/RenderLayerMaskText.h"

#include "Components/Terrain/Terrain.h"
#include "Components/Terrain/TerrainGrass.h"
#include "Components/Terrain/TerrainModifierEffects.h"
#include "Components/Terrain/TerrainModifierVolume.h"
#include "Components/Terrain/TerrainModifiers.h"
#include "Components/Terrain/TerrainPlanetRelief.h"

#include "TerrainECS/Scene/TerrainSceneSchemas.h"
#include "TerrainECS/TerrainDefaultSurfaceRules.h"
#include "TerrainECS/TerrainHandleHygiene.h"
#include "ECS/ECSTemplates.h"
#include "TerrainECS/TerrainModifierComponents.h"
#include "TerrainECS/TerrainService.h"
#include "Terrain/TerrainMaterialRecord.h" // kMaxTerrainMaterials — the slot ID domain
#include "Core/Engine.h"
#include "Assets/AssetManager.h"
#include "AssetCore/GUID.h"
#include "Logger/Logger.h"
#include "Types/FlatSet.h"
#include "Types/PathUtils.h"

#include <algorithm>
#include <format>
#include <limits>
#include <cstddef>
#include <cstring>
#include <mutex>
#include <string>
#include <string_view>
#include <utility>

namespace GameEngine::Scene
{

namespace
{

// The scene fields that name a terrain file.
constexpr std::string_view kHeightLayerField = "Terrain.heightLayer";
constexpr std::string_view kSculptZoneFileField = "TerrainSculptZone.payload";
constexpr std::string_view kPaintZoneFileField = "TerrainPaintZone.payload";
constexpr std::string_view kColorZoneFileField = "TerrainColorZone.payload";

// The channel-role -> library-slot binding key, under the current name and the one it
// shipped under. Returns the role index, or 4 when `property` is neither.
//
// Written as one matcher rather than two parse branches so the alias cannot drift from
// the key it aliases: a third name, or a fifth role, is one edit here.
static constexpr uint32 kNoRoleSlotKey = 4u;
static uint32 MatchRoleSlotKey(std::string_view property)
{
    // `property` arrives lowercased.
    constexpr std::string_view kNames[] = {"layerrole", "classifierrole"};
    for (const std::string_view name : kNames)
    {
        if (property.size() != name.size() + 1 || !property.starts_with(name))
            continue;
        const char digit = property[name.size()];
        if (digit >= '0' && digit <= '3')
            return static_cast<uint32>(digit - '0');
    }
    return kNoRoleSlotKey;
}

// Scenes authored before the retired Smooth blend was removed carry blend = 3. Smooth never
// had its own dispatch — every CPU and GPU blend switch let it fall through to Add — so the
// faithful migration is Add, and the baked output is unchanged.
constexpr uint32 kRetiredSmoothBlend = 3;

// Once per scene file rather than once per modifier: a road network can hold dozens of
// legacy modifiers and one report is the whole story. A load with no scene file (a tool or
// test applying a single component block) has no file to key on, so it always reports.
static void WarnRetiredSmoothBlend(const SceneReadContext& ctx)
{
    if (ctx.SceneFile != nullptr)
    {
        static std::mutex mutex;
        static FlatSet<std::string> warned;
        std::lock_guard<std::mutex> lock(mutex);
        if (!warned.Insert(PathToNativeUtf8(*ctx.SceneFile)))
            return;
    }
    if (ctx.SceneFile != nullptr)
    {
        Logger::Log::Warning(
            "Scene '{}': terrain blend 3 is the retired Smooth mode, which always baked as "
            "Add — loading it as Add. Re-save the scene to drop it.",
            PathToNativeUtf8(*ctx.SceneFile));
        return;
    }
    Logger::Log::Warning(
        "Scene: terrain blend 3 is the retired Smooth mode, which always baked as Add — "
        "loading it as Add. Re-save the scene to drop it.");
}

// Which blend modes a given component may author. Average is POOLING — an
// accumulate-across-members-then-apply-once operator — so it is only meaningful
// where a pool accumulator exists: the four HEIGHT effects (flatten, height
// offset, noise, stamp). Every other blend switch in the engine (the sculpt
// zone's, the sphere fill, the GPU kernel) is a per-texel function of
// (current, target) with a fall-through arm, so an Average that reached one
// would silently bake as Add. Refused at this boundary instead, where the scene
// can be told why.
enum class BlendSet
{
    HeightOperators,        // Set / Add / Subtract / Min / Max / SmoothMin / SmoothMax
    HeightOperatorsAndPool, // ... and Average
};

// Parses a terrain modifier/effect `blend` property. Shared by every terrain schema so the
// accepted range and the legacy migration cannot drift apart between them.
static bool ParseBlend(const SceneReadContext& ctx, std::string_view value, BlendSet set,
                       Components::TerrainModifierBlend& out, std::string* outError)
{
    uint32 v = 0;
    if (!ParseInteger(value, v, outError))
        return false;
    if (v == kRetiredSmoothBlend)
    {
        WarnRetiredSmoothBlend(ctx);
        v = static_cast<uint32>(Components::TerrainModifierBlend::Add);
    }
    if (v == static_cast<uint32>(Components::TerrainModifierBlend::Average)
        && set != BlendSet::HeightOperatorsAndPool)
    {
        if (outError)
            *outError = "blend 8 (Average) pools an effect's value with the other members of "
                        "its pool and applies the average once; only the height effects "
                        "(Flatten, Height Offset, Noise, Stamp) have a pool. Use 0-2 or 4-7 here.";
        return false;
    }
    // 3 is migrated above and every other value up to Average is a live mode, so the
    // accepted set is contiguous apart from the tombstone.
    if (v > static_cast<uint32>(Components::TerrainModifierBlend::Average))
    {
        if (outError)
            *outError = "blend must be 0-2, 4-7 or 8 (3 is the retired Smooth)";
        return false;
    }
    out = static_cast<Components::TerrainModifierBlend>(v);
    return true;
}

static bool ParseBool(std::string_view value, bool& out, std::string* outError)
{
    SceneValue v{};
    if (!ParseValue(value, v, outError))
        return false;
    if (v.Kind != SceneValueKind::Bool)
    {
        if (outError)
            *outError = "Expected true/false";
        return false;
    }
    out = v.BoolValue;
    return true;
}

// Fetches (or default-constructs) the entity's TerrainPlanetRelief, applies one relief
// field, and writes it back. This is the single-entity migration seam: a legacy
// Terrain.planetRelief* key folds into the companion component here (same-entity,
// values exact), and the new TerrainPlanetRelief block parses through the same path.
static bool ApplyPlanetReliefField(ECS::World& world, ECS::EntityHandle entity,
                                   std::string_view field, std::string_view value,
                                   std::string* outError)
{
    Components::TerrainPlanetRelief relief{};
    CopyStoredComponent(relief, world.GetComponent<Components::TerrainPlanetRelief>(entity));

    if (field == "amplitude")
    {
        if (!ParseFloat(value, relief.Amplitude, outError)) return false;
    }
    else if (field == "frequency")
    {
        if (!ParseFloat(value, relief.Frequency, outError)) return false;
    }
    else if (field == "octaves")
    {
        if (!ParseInteger(value, relief.Octaves, outError)) return false;
    }
    else
    {
        if (outError) *outError = "Unknown TerrainPlanetRelief field";
        return false;
    }

    world.AddComponentImmediate(entity, relief);
    return true;
}

// The line of an asset field: the quoted GUID. A null asset has a line only in a save that writes every field.
void SerializeAssetGuid(std::vector<std::string>& outLines, const SceneWriteContext& ctx, std::string_view field,
                        const GUID& guid)
{
    if (!guid.IsNull())
        outLines.push_back(std::format("{} = {}", field, FormatQuoted(guid.ToString())));
    else if (ctx.WriteEveryField)
        outLines.push_back(std::format("{} = 0", field));
}

// ---------------------------------------------------------------------------
// TerrainSchema
// ---------------------------------------------------------------------------

class TerrainSchema final : public ISceneComponentSchema
{
public:
    std::string_view GetComponentName() const override { return "Terrain"; }
    ECS::ComponentTypeId GetOwnedComponentType() const override
    {
        return ECS::GetComponentTypeId<Components::Terrain>();
    }
    // The next scene save makes the library of a terrain that has none. The roles are slots of the library.
    bool IsSavedInSettings(const ECS::World& world, ECS::EntityHandle entity, std::string_view property) const override
    {
        if (property == "heightlayer")
            return false;
        const auto* terrain = world.GetComponent<Components::Terrain>(entity);
        const bool hasLibrary = terrain && !terrain->MaterialLibraryGuid.IsNull();
        return hasLibrary || (property != "materiallibrary" && !property.starts_with("layerrole"));
    }

    void Serialize(const ECS::World& world, ECS::EntityHandle entity,
                   const SceneWriteContext& ctx,
                   std::vector<std::string>& outLines) const override
    {
        const auto* c = world.GetComponent<Components::Terrain>(entity);
        if (!c)
            return;

        SerializeAssetGuid(outLines, ctx, kTerrainHeightmapSceneField, c->TerrainAssetGuid.ToGuid());
        outLines.push_back("Terrain.terrainAssetType = " + std::to_string(c->TerrainAssetType));
        outLines.push_back("Terrain.baseSource = " + std::to_string(static_cast<uint32>(c->BaseSource)));
        if (c->HeightFunction[0] != '\0' || ctx.WriteEveryField)
            outLines.push_back("Terrain.heightFunction = " + FormatQuoted(c->HeightFunction));
        if (c->BaseSeed != 0 || ctx.WriteEveryField)
            outLines.push_back("Terrain.baseSeed = " + std::to_string(c->BaseSeed));
        outLines.push_back("Terrain.sizeX = " + FormatFloat(c->SizeX));
        outLines.push_back("Terrain.sizeZ = " + FormatFloat(c->SizeZ));
        outLines.push_back("Terrain.heightScale = " + FormatFloat(c->HeightScale));
        outLines.push_back("Terrain.samplesPerMeter = " + FormatFloat(c->SamplesPerMeter));
        if (c->StreamingRadius > 0.0f || ctx.WriteEveryField)
            outLines.push_back("Terrain.streamingRadius = " + FormatFloat(c->StreamingRadius));

        // Domain + planet radius: only emit for a spherical terrain so planar scenes stay
        // uncluttered. The base relief lives in its own TerrainPlanetRelief block now
        // (TerrainPlanetReliefSchema), not here.
        outLines.push_back("Terrain.domain = " + std::to_string(static_cast<uint32>(c->Domain)));
        if (c->Domain == Components::TerrainDomain::Spherical || ctx.WriteEveryField)
        {
            outLines.push_back("Terrain.planetRadius = " + FormatFloat(c->PlanetRadius));
            // The mode and the value in its unit; Auto, the default, writes neither.
            if (c->AtmosphereMode != Components::TerrainAtmosphereMode::Auto || ctx.WriteEveryField)
                outLines.push_back("Terrain.atmosphereMode = " +
                                   std::to_string(static_cast<uint32>(c->AtmosphereMode)));
            if (c->AtmosphereMode == Components::TerrainAtmosphereMode::ShareOfRadius || ctx.WriteEveryField)
                outLines.push_back("Terrain.atmosphereShare = " + FormatFloat(c->AtmosphereShare));
            if (c->AtmosphereMode == Components::TerrainAtmosphereMode::HeightMeters || ctx.WriteEveryField)
                outLines.push_back("Terrain.atmosphereHeight = " + FormatFloat(c->AtmosphereHeight));
        }
        // The sculpt of the planet; its pages are in the .gepage file. A planar terrain that was a planet keeps the
        // reference, so the sculpt is there when it is a planet again.
        SerializeAssetGuid(outLines, ctx, kHeightLayerField, c->HeightLayerGuid.ToGuid());

        // Advanced: the CBT screen-space split target. MaxDepth is auto-derived (not a
        // user field), and MaxDepthOverride and DebugView are debug-only runtime knobs —
        // none of the three serializes (DebugView is still settable, see ApplyProperty).
        outLines.push_back("Terrain.targetPixelError = " + FormatFloat(c->TargetPixelError));
        // What the terrain keeps behind the camera; the default writes nothing.
        if (c->BehindCameraDetail != Components::TerrainBehindCameraDetail::ReleaseWhenNeeded || ctx.WriteEveryField)
            outLines.push_back("Terrain.behindCameraDetail = " +
                               std::to_string(static_cast<uint32>(c->BehindCameraDetail)));
        // The authored water surface height; no water, the default, writes nothing.
        if (c->SeaLevel > Components::kNoTerrainSeaLevel || ctx.WriteEveryField)
            outLines.push_back("Terrain.seaLevel = " + FormatFloat(c->SeaLevel));
        outLines.push_back("Terrain.materialTiling = " + FormatFloat(c->MaterialTiling));
        // The material library ref. The materials themselves live in the .terrainmatlib;
        // only the reference belongs in the scene, so two terrains can share one library.
        SerializeAssetGuid(outLines, ctx, "Terrain.materialLibrary", c->MaterialLibraryGuid.ToGuid());
        // Which library slot each channel role binds. Only a rebound role serializes: the
        // identity default is what an unmigrated terrain carries, so its block stays as it was.
        for (uint32 i = 0; i < 4; ++i)
        {
            if (c->LayerRoleSlot[i] != static_cast<uint8>(i) || ctx.WriteEveryField)
                outLines.push_back("Terrain.layerRole" + std::to_string(i) + " = "
                                   + std::to_string(static_cast<uint32>(c->LayerRoleSlot[i])));
        }
        // Per-layer material authoring (#616 plumbing). Only non-default lines serialize so
        // an untextured terrain's scene block stays exactly as before.
        for (uint32 i = 0; i < 4; ++i)
        {
            const std::string idx = std::to_string(i);
            SerializeAssetGuid(outLines, ctx, "Terrain.layerAlbedo" + idx, c->LayerAlbedoTexture[i].ToGuid());
            if (c->LayerTiling[i] != 1.0f || ctx.WriteEveryField)
                outLines.push_back("Terrain.layerTiling" + idx + " = " + FormatFloat(c->LayerTiling[i]));
            const bool hexTiling = ((c->LayerHexTiling >> i) & 1u) != 0;
            if (hexTiling || ctx.WriteEveryField)
                outLines.push_back("Terrain.layerHex" + idx + (hexTiling ? " = true" : " = false"));
        }
        outLines.push_back("Terrain.renderLayers = " + FormatRenderLayerMask(c->RenderLayers));
        outLines.push_back(std::string("Terrain.castShadows = ") + (c->CastShadows ? "true" : "false"));
        outLines.push_back(std::string("Terrain.receiveShadows = ") + (c->ReceiveShadows ? "true" : "false"));
    }

    bool ApplyProperty(ECS::World& world,
                       ECS::EntityHandle entity,
                       const SceneReadContext& ctx,
                       std::string_view property,
                       std::string_view value,
                       std::string* outError) const override
    {
        Components::Terrain c{};
        CopyStoredComponent(c, world.GetComponent<Components::Terrain>(entity));

        // Runtime handles: keep the ones that still resolve in the live
        // TerrainService, zero the rest. A resolving handle means this apply is
        // an edit of a provisioned terrain (the debug-server set_component path
        // drives this schema via ApplyComponentViaSchema); preserving it routes
        // the edit through the extraction system's in-place debounced
        // re-provision — the same path an inspector commit walks — instead of
        // orphaning the old TerrainData/TiledTerrainData slot and recreating
        // from scratch.
        TerrainECS::ClearUnresolvedTerrainHandles(c);
        // A load from a scene file names the scene part of the terrain's surface page store
        // identity; an edit through this schema outside a load keeps the one it has.
        if (ctx.SceneFile != nullptr && ctx.Resolver != nullptr)
            c.BakeOriginScene = ctx.Resolver->GetOrCreateAssetGuid(*ctx.SceneFile);

        if (property == "terrainasset")
        {
            SceneValue sv{};
            if (!ParseValue(value, sv, outError)) return false;
            if (long long clearSentinel = 0; TryReadIntValue(sv, clearSentinel) && clearSentinel == 0)
            {
                c.TerrainAssetGuid.Clear();
                c.TerrainAssetType = 0;
            }
            else if (sv.Kind == SceneValueKind::GuidRef || sv.Kind == SceneValueKind::String)
            {
                // A scene file quotes the GUID (String); set_component hands the schema the bare
                // token (GuidRef). Malformed text must FAIL rather than Set: GUID's string
                // constructor yields a NULL guid for it, which would silently unbind the heightmap.
                if (sv.StringValue.empty())
                {
                    c.TerrainAssetGuid.Clear();
                    c.TerrainAssetType = 0;
                }
                else if (IsGuidText(sv.StringValue))
                    c.TerrainAssetGuid.Set(GUID(sv.StringValue));
                else
                {
                    if (outError) *outError = "terrainAsset takes a GUID as 8-4-4-4-12 hex digits, or \"\" or 0 to clear it";
                    return false;
                }
            }
            else
            {
                if (outError) *outError = "terrainAsset takes a GUID as 8-4-4-4-12 hex digits, or \"\" or 0 to clear it";
                return false;
            }
        }
        else if (property == "terrainassettype")
        {
            if (!ParseInteger(value, c.TerrainAssetType, outError)) return false;
        }
        else if (property == "basesource")
        {
            uint32 v = 0;
            if (!ParseInteger(value, v, outError)) return false;
            if (v < static_cast<uint32>(Components::TerrainBaseSource::HeightmapAsset) ||
                v > static_cast<uint32>(Components::TerrainBaseSource::Function))
            {
                if (outError) *outError = "baseSource must be 1 (Heightmap), 2 (Flat) or 3 (Function)";
                return false;
            }
            c.BaseSource = static_cast<Components::TerrainBaseSource>(v);
        }
        else if (property == "heightfunction")
        {
            std::string name;
            if (!ParseQuotedString(value, name, outError))
                return false;
            if (name.size() >= Components::kTerrainHeightFunctionNameCapacity)
            {
                if (outError)
                    *outError = std::format("heightFunction must be a name of at most {} characters",
                                            Components::kTerrainHeightFunctionNameCapacity - 1u);
                return false;
            }
            std::ranges::fill(c.HeightFunction, '\0');
            std::ranges::copy(name, c.HeightFunction);
        }
        else if (property == "baseseed")
        {
            if (ParseIntegerToken(value, c.BaseSeed) != IntegerTokenResult::Ok)
            {
                if (outError) *outError = "baseSeed must be an unsigned 64-bit integer";
                return false;
            }
        }
        else if (property == "sizex")
        {
            if (!ParseFloat(value, c.SizeX, outError)) return false;
        }
        else if (property == "sizez")
        {
            if (!ParseFloat(value, c.SizeZ, outError)) return false;
        }
        else if (property == "heightscale")
        {
            if (!ParseFloat(value, c.HeightScale, outError)) return false;
        }
        else if (property == "samplespermeter")
        {
            if (!ParseFloat(value, c.SamplesPerMeter, outError)) return false;
        }
        else if (property == "domain")
        {
            uint32 v = 0;
            if (!ParseInteger(value, v, outError)) return false;
            if (v > static_cast<uint32>(Components::TerrainDomain::Spherical))
            {
                if (outError) *outError = "domain must be 0 (planar) or 1 (spherical)";
                return false;
            }
            c.Domain = static_cast<Components::TerrainDomain>(v);
        }
        else if (property == "planetradius")
        {
            if (!ParseFiniteFloat(value, c.PlanetRadius, outError)) return false;
            if (!(c.PlanetRadius > 0.0f))
            {
                if (outError)
                    *outError = "planetRadius must be above 0: it is the planet's radius in meters";
                return false;
            }
        }
        else if (property == "atmospheremode")
        {
            uint32 v = 0;
            if (!ParseInteger(value, v, outError)) return false;
            if (v > static_cast<uint32>(Components::TerrainAtmosphereMode::HeightMeters))
            {
                if (outError)
                    *outError = "atmosphereMode must be 0 (auto), 1 (share of radius) or 2 (height in meters)";
                return false;
            }
            c.AtmosphereMode = static_cast<Components::TerrainAtmosphereMode>(v);
        }
        else if (property == "atmosphereheight")
        {
            if (!ParseFiniteFloat(value, c.AtmosphereHeight, outError)) return false;
            // The radius bound is in TerrainECS::AtmosphereHeightMeters: the lines apply in file order.
            if (!(c.AtmosphereHeight > 0.0f))
            {
                if (outError)
                    *outError = "atmosphereHeight must be above 0 and finite: it is the atmosphere's height above the "
                                "planet radius in meters";
                return false;
            }
        }
        else if (property == "atmosphereshare")
        {
            if (!ParseFiniteFloat(value, c.AtmosphereShare, outError)) return false;
            if (!(c.AtmosphereShare > 0.0f && c.AtmosphereShare <= 1.0f))
            {
                if (outError)
                    *outError = "atmosphereShare must be above 0 and at most 1: it is the atmosphere's height as a "
                                "share of the planet radius (Earth's is 0.0157)";
                return false;
            }
        }
        else if (property == "heightlayer")
        {
            SceneValue sv{};
            if (!ParseValue(value, sv, outError)) return false;
            if (long long clearSentinel = 0; TryReadIntValue(sv, clearSentinel) && clearSentinel == 0)
            {
                c.HeightLayerGuid.Clear();
            }
            else if (sv.Kind == SceneValueKind::String)
            {
                try
                {
                    GUID g(sv.StringValue);
                    c.HeightLayerGuid.Set(g);
                }
                catch (...)
                {
                    if (outError) *outError = "heightLayer must be a GUID string";
                    return false;
                }
            }
            else
            {
                if (outError) *outError = "heightLayer must be a GUID string";
                return false;
            }
        }
        // Legacy relief keys (pre relief-unification) migrate into the companion
        // TerrainPlanetRelief component on this same entity — values exact.
        else if (property == "planetreliefamplitude")
        {
            if (!ApplyPlanetReliefField(world, entity, "amplitude", value, outError)) return false;
        }
        else if (property == "planetrelieffrequency")
        {
            if (!ApplyPlanetReliefField(world, entity, "frequency", value, outError)) return false;
        }
        else if (property == "planetreliefoctaves")
        {
            if (!ApplyPlanetReliefField(world, entity, "octaves", value, outError)) return false;
        }
        else if (property == "targetpixelerror")
        {
            if (!ParseFloat(value, c.TargetPixelError, outError)) return false;
        }
        else if (property == "behindcameradetail")
        {
            uint32 v = 0;
            if (!ParseInteger(value, v, outError)) return false;
            if (v > static_cast<uint32>(Components::TerrainBehindCameraDetail::AlwaysRelease))
            {
                if (outError)
                    *outError = "behindCameraDetail must be 0 (always keep), 1 (release when needed) or 2 "
                                "(always release)";
                return false;
            }
            c.BehindCameraDetail = static_cast<Components::TerrainBehindCameraDetail>(v);
        }
        else if (property == "sealevel")
        {
            if (!ParseFloat(value, c.SeaLevel, outError)) return false;
        }
        // The CBT surface debug visualization. Applied but never serialized: it is a
        // viewing mode, not authored terrain, and a scene that saved it would reopen
        // tinted. Settable here so the debug server can drive it, like the inspector.
        else if (property == "debugview")
        {
            uint32 v = 0;
            if (!ParseInteger(value, v, outError)) return false;
            if (v > static_cast<uint32>(Components::TerrainDebugView::AtlasSlots))
            {
                if (outError) *outError = "debugView must be 0 (off), 1 (facets) or 2 (atlas slots)";
                return false;
            }
            c.DebugView = static_cast<Components::TerrainDebugView>(v);
        }
        else if (property == "streamingradius")
        {
            if (!ParseFloat(value, c.StreamingRadius, outError)) return false;
        }
        else if (property == "materialtiling")
        {
            if (!ParseFloat(value, c.MaterialTiling, outError)) return false;
        }
        else if (property == "materiallibrary")
        {
            SceneValue sv{};
            if (!ParseValue(value, sv, outError)) return false;
            if (long long clearSentinel = 0; TryReadIntValue(sv, clearSentinel) && clearSentinel == 0)
            {
                c.MaterialLibraryGuid.Clear();
            }
            else if (sv.Kind == SceneValueKind::GuidRef || sv.Kind == SceneValueKind::String)
            {
                // Malformed text must FAIL loudly rather than Set: GUID's string
                // constructor yields a NULL guid for it, which would silently drop the
                // terrain back to the built-in materials.
                if (sv.StringValue.empty())
                    c.MaterialLibraryGuid.Clear();
                else if (IsGuidText(sv.StringValue))
                    c.MaterialLibraryGuid.Set(GUID(sv.StringValue));
                else
                {
                    if (outError) *outError = "materialLibrary must be a GUID string";
                    return false;
                }
            }
            else
            {
                if (outError) *outError = "materialLibrary must be a GUID string";
                return false;
            }
        }
        // `layerRole<i>` is what saves; `classifierRole<i>` is the name this key shipped
        // under and is READ so scenes already on disk keep loading. A save rewrites the
        // file under the current name, so a scene migrates the first time it is saved.
        //
        // The alias MAPS THE VALUE — it does not accept-and-ignore. Ignoring would leave
        // the identity binding in place and silently repaint the terrain with different
        // materials, which is worse than the load failure it replaces: an unknown property
        // fails the WHOLE scene load, and a failed load leaves the previous world rendering
        // with nothing on screen to say so.
        else if (const uint32 role = MatchRoleSlotKey(property); role < 4u)
        {
            uint32 slot = 0;
            if (!ParseInteger(value, slot, outError)) return false;
            // Slot IDs are 8-bit by construction (TerrainMaterialRecord.h). A wider value is
            // malformed, not clampable: clamping would silently bind the role to slot 255 and
            // shade the terrain with a material the author never chose.
            if (slot >= Terrain::kMaxTerrainMaterials)
            {
                if (outError) *outError = "layerRole must be a slot ID in 0-255";
                return false;
            }
            c.LayerRoleSlot[role] = static_cast<uint8>(slot);
        }
        else if (property.size() == 12 && property.starts_with("layeralbedo") &&
                 property[11] >= '0' && property[11] <= '3')
        {
            const uint32 layer = static_cast<uint32>(property[11] - '0');
            SceneValue sv{};
            if (!ParseValue(value, sv, outError)) return false;
            if (long long clearSentinel = 0; TryReadIntValue(sv, clearSentinel) && clearSentinel == 0)
            {
                c.LayerAlbedoTexture[layer].Clear();
            }
            else if (sv.Kind == SceneValueKind::GuidRef || sv.Kind == SceneValueKind::String)
            {
                // Quoted scene-file form or the bare GUID token set_component hands the
                // schema. Empty clears (parity with the grass texture refs). Anything else
                // must FAIL loudly: GUID's string constructor yields a NULL guid for
                // malformed text, so an unvalidated Set silently UNBINDS the layer.
                if (sv.StringValue.empty())
                    c.LayerAlbedoTexture[layer].Clear();
                else if (IsGuidText(sv.StringValue))
                    c.LayerAlbedoTexture[layer].Set(GUID(sv.StringValue));
                else
                {
                    if (outError) *outError = "layerAlbedo must be a GUID string (8-4-4-4-12 hex)";
                    return false;
                }
            }
            else
            {
                if (outError) *outError = "layerAlbedo must be a GUID string";
                return false;
            }
        }
        else if (property.size() == 12 && property.starts_with("layertiling") &&
                 property[11] >= '0' && property[11] <= '3')
        {
            const uint32 layer = static_cast<uint32>(property[11] - '0');
            if (!ParseClampedFloat(value, c.LayerTiling[layer], 0.0f, std::numeric_limits<float>::max(), outError))
                return false;
        }
        else if (property.size() == 9 && property.starts_with("layerhex") &&
                 property[8] >= '0' && property[8] <= '3')
        {
            const uint32 layer = static_cast<uint32>(property[8] - '0');
            bool hex = false;
            if (!ParseBool(value, hex, outError)) return false;
            if (hex)
                c.LayerHexTiling |= (1u << layer);
            else
                c.LayerHexTiling &= ~(1u << layer);
        }
        else if (property == "grassenabled" || property == "grassbladespersquaremeter" ||
                 property == "grassbladeheight" || property == "grassbladewidth" ||
                 property == "grassbladesegments" ||
                 property == "grassrandomscale" ||
                 property == "grasslayerindex" ||
                 property == "grassmaskthreshold" || property == "grassdensityfalloff" ||
                 property == "grassrange" || property == "grassplacementseed" ||
                 property == "grasswindstrength" ||
                 property == "grassbrightness" || property == "grassrandombrightness" ||
                 property == "grasstranslucency" ||
                 property == "grasstexturegrass" ||
                 property == "grasstexturecardspersquaremeter" || property == "grasstexturesize")
        {
            Components::TerrainGrass grass{};
            CopyStoredComponent(grass, world.GetComponent<Components::TerrainGrass>(entity));
            constexpr float kMaxFloat = std::numeric_limits<float>::max();

            if (property == "grassenabled")
            {
                bool enabled = true;
                if (!ParseBool(value, enabled, outError)) return false;
                ECS::Entity(&world, entity).SetEnabled<Components::TerrainGrass>(enabled);
            }
            else if (property == "grassbladespersquaremeter") { if (!ParseClampedFloat(value, grass.BladesPerSquareMeter, 0.0f, kMaxFloat, outError)) return false; }
            else if (property == "grassbladeheight") { if (!ParseClampedFloat(value, grass.BladeHeight, 0.0f, kMaxFloat, outError)) return false; }
            else if (property == "grassbladewidth") { if (!ParseClampedFloat(value, grass.BladeWidth, 0.0f, kMaxFloat, outError)) return false; }
            else if (property == "grassbladesegments") { if (!ParseInteger(value, grass.BladeSegments, outError)) return false; grass.BladeSegments = std::clamp(grass.BladeSegments, Components::kMinTerrainGrassBladeSegments, Components::kMaxTerrainGrassBladeSegments); }
            else if (property == "grassrandomscale") { if (!ParseClampedFloat(value, grass.RandomScale, 0.0f, kMaxFloat, outError)) return false; }
            else if (property == "grasslayerindex") { if (!ParseInteger(value, grass.LayerIndex, outError)) return false; grass.LayerIndex = std::min(grass.LayerIndex, Terrain::kMaxTerrainMaterialLayers - 1u); }
            else if (property == "grassmaskthreshold") { if (!ParseClampedFloat(value, grass.MaskThreshold, 0.0f, 1.0f, outError)) return false; }
            else if (property == "grassdensityfalloff") { if (!ParseClampedFloat(value, grass.DensityFalloff, 0.0f, kMaxFloat, outError)) return false; }
            else if (property == "grassrange") { if (!ParseClampedFloat(value, grass.Range, 0.0f, kMaxFloat, outError)) return false; }
            else if (property == "grassplacementseed") { if (!ParseFloat(value, grass.PlacementSeed, outError)) return false; }
            else if (property == "grasswindstrength") { if (!ParseClampedFloat(value, grass.WindStrength, 0.0f, kMaxFloat, outError)) return false; }
            else if (property == "grassbrightness") { if (!ParseClampedFloat(value, grass.Brightness, 0.0f, kMaxFloat, outError)) return false; }
            else if (property == "grassrandombrightness") { if (!ParseClampedFloat(value, grass.RandomBrightness, 0.0f, kMaxFloat, outError)) return false; }
            else if (property == "grasstranslucency") { if (!ParseClampedFloat(value, grass.Translucency, 0.0f, Components::kMaxTerrainGrassTranslucency, outError)) return false; }
            else if (property == "grasstexturegrass") { if (!ParseBool(value, grass.TextureGrass, outError)) return false; }
            else if (property == "grasstexturecardspersquaremeter") { if (!ParseClampedFloat(value, grass.TextureCardsPerSquareMeter, 0.0f, kMaxFloat, outError)) return false; }
            else if (property == "grasstexturesize") { if (!ParseClampedFloat(value, grass.TextureSize, 0.0f, kMaxFloat, outError)) return false; }

            world.AddComponentImmediate(entity, grass);
        }
        else if (property == "renderlayers")
        {
            if (!ParseRenderLayerMask(value, "renderLayers", c.RenderLayers, outError)) return false;
        }
        else if (property == "castshadows")
        {
            if (!ParseBool(value, c.CastShadows, outError)) return false;
        }
        else if (property == "receiveshadows")
        {
            if (!ParseBool(value, c.ReceiveShadows, outError)) return false;
        }
        else
        {
            return ReportUnknownField(ctx, GetComponentName(), property, outError);
        }

        world.AddComponentImmediate(entity, c);
        return true;
    }

    void EnumerateAssetReferences(const ECS::World& world,
                                  ECS::EntityHandle entity,
                                  const AssetRefVisitor& visitor) const override
    {
        const auto* c = world.GetComponent<Components::Terrain>(entity);
        if (!c || !visitor)
            return;

        // The height layer is a dependency edge: without it a packaged or copied project
        // drops the .gepage and the planet loads unsculpted.
        const GUID heightLayer = c->HeightLayerGuid.ToGuid();
        if (!heightLayer.IsNull())
            visitor(heightLayer, AssetType::TerrainHeightLayer, std::string_view{}, "heightlayer");

        // The material library is a dependency edge: without it a packaged project would drop
        // the .terrainmatlib and every terrain would shade from the built-in materials.
        const GUID library = c->MaterialLibraryGuid.ToGuid();
        if (!library.IsNull())
            visitor(library, AssetType::TerrainMaterialLibrary, std::string_view{},
                    "materiallibrary");

        // Per-layer albedo textures are dependency edges: a packaged project must carry them
        // or the terrain loads back to the untextured tint fallback.
        static constexpr const char* kLayerAlbedoKeys[4] = {"layeralbedo0", "layeralbedo1",
                                                            "layeralbedo2", "layeralbedo3"};
        for (uint32 i = 0; i < 4; ++i)
        {
            const GUID layerGuid = c->LayerAlbedoTexture[i].ToGuid();
            if (!layerGuid.IsNull())
                visitor(layerGuid, AssetType::Texture, std::string_view{}, kLayerAlbedoKeys[i]);
        }

        const GUID g = c->TerrainAssetGuid.ToGuid();
        if (g.IsNull())
            return;

        AssetType type = static_cast<AssetType>(c->TerrainAssetType);
        if (type == AssetType::Unknown && c->BaseSource == Components::TerrainBaseSource::HeightmapAsset)
        {
            // Nothing writes TerrainAssetType today, so a heightmap reference
            // must not be dropped for its 0 type field — resolve the edge's
            // type from the registry, falling back to Texture (the PNG16
            // path) when the registry can't answer.
            type = AssetType::Texture;
            auto& engine = EngineCore::GetInstance();
            if (engine.IsInitialized())
            {
                AssetMetadata meta{};
                if (engine.GetAssetManager().GetRegistry().TryGetAssetMetadata(g, meta)
                    && meta.Type != AssetType::Unknown)
                {
                    type = meta.Type;
                }
            }
        }
        if (type == AssetType::Unknown)
            return;

        visitor(g, type, std::string_view{}, "terrainasset");
    }

    bool AddDefault(ECS::World& world, ECS::EntityHandle entity, std::string* /*outError*/) const override
    {
        if (world.GetComponent<Components::Terrain>(entity))
            return true;
        world.AddComponentImmediate(entity, Components::Terrain{});
        return true;
    }

    bool Remove(ECS::World& world, ECS::EntityHandle entity) const override
    {
        // The component's external resources are released by the OnRemove hook
        // TerrainECS::RegisterTerrainWorldHooks installs, which the remove below
        // fires — the same body World::Clear and World::DestroyEntity reach.
        world.RemoveComponentImmediate<Components::Terrain>(entity);
        return true;
    }
};

GE_REGISTER_SCENE_SCHEMA(TerrainSchema)


// ---------------------------------------------------------------------------
// TerrainPlanetRelief — the planet's base procedural noise (relief-unification slice)
// ---------------------------------------------------------------------------
// The relief that used to be three Terrain.planetRelief* fields now lives here. Legacy
// scenes migrate through TerrainSchema (it folds the old keys into this component via
// ApplyPlanetReliefField); post-slice scenes carry a
// TerrainPlanetRelief block written here. Only spherical terrains carry the component,
// so serialization is presence-gated (planar scenes emit nothing).
class TerrainPlanetReliefSchema final : public ISceneComponentSchema
{
public:
    std::string_view GetComponentName() const override { return "TerrainPlanetRelief"; }
    ECS::ComponentTypeId GetOwnedComponentType() const override
    {
        return ECS::GetComponentTypeId<Components::TerrainPlanetRelief>();
    }

    void Serialize(const ECS::World& world, ECS::EntityHandle entity,
                   [[maybe_unused]] const SceneWriteContext& ctx,
                   std::vector<std::string>& outLines) const override
    {
        const auto* c = world.GetComponent<Components::TerrainPlanetRelief>(entity);
        if (!c)
            return;
        outLines.push_back("TerrainPlanetRelief.amplitude = " + FormatFloat(c->Amplitude));
        outLines.push_back("TerrainPlanetRelief.frequency = " + FormatFloat(c->Frequency));
        outLines.push_back("TerrainPlanetRelief.octaves = " + std::to_string(c->Octaves));
    }

    bool ApplyProperty(ECS::World& world, ECS::EntityHandle entity,
                       const SceneReadContext& ctx,
                       std::string_view property, std::string_view value,
                       std::string* outError) const override
    {
        if (property == "amplitude" || property == "frequency" || property == "octaves")
            return ApplyPlanetReliefField(world, entity, property, value, outError);
        return ReportUnknownField(ctx, GetComponentName(), property, outError);
    }

    bool AddDefault(ECS::World& world, ECS::EntityHandle entity, std::string* /*outError*/) const override
    {
        if (world.GetComponent<Components::TerrainPlanetRelief>(entity)) return true;
        world.AddComponentImmediate(entity, Components::TerrainPlanetRelief{});
        return true;
    }

    bool Remove(ECS::World& world, ECS::EntityHandle entity) const override
    {
        world.RemoveComponentImmediate<Components::TerrainPlanetRelief>(entity);
        return true;
    }
};

GE_REGISTER_SCENE_SCHEMA(TerrainPlanetReliefSchema)

// The stack position for the next effect added to an entity: one past the highest
// already there. Shared with the editor's Add Effect, so a loaded stack and an
// authored one number their entries the same way.
using TerrainECS::NextEffectStackOrder;

// TerrainSculptZone / TerrainPaintZone / TerrainColorZone are payload-backed
// transformable zones (edit-pipeline §3.2). They share no fields with the
// stamp/flatten family (extents + payload GUID, not Shape/Radius), so they carry
// their own schemas. The payload's texels live in the .tzone asset
// (dependency-enumerated below); only the reference + zone framing serialize into
// the scene.

// A zone's payload line: a GUID string, or 0 for no payload.
bool ParseZonePayloadRef(std::string_view value, Components::AssetRef<AssetType::TerrainZoneData>& ref,
                         std::string* outError)
{
    SceneValue sv{};
    if (!ParseValue(value, sv, outError)) return false;
    if (long long clearSentinel = 0; TryReadIntValue(sv, clearSentinel) && clearSentinel == 0)
    {
        ref.Clear();
        return true;
    }
    if (sv.Kind == SceneValueKind::String)
    {
        try { ref.Set(GUID(sv.StringValue)); return true; }
        catch (...) {}
    }
    if (outError) *outError = "payload must be a GUID string";
    return false;
}

class TerrainSculptZoneSchema final : public ISceneComponentSchema
{
public:
    std::string_view GetComponentName() const override { return "TerrainSculptZone"; }
    ECS::ComponentTypeId GetOwnedComponentType() const override
    {
        return ECS::GetComponentTypeId<Components::TerrainSculptZone>();
    }
    bool IsSavedInSettings(const ECS::World&, ECS::EntityHandle, std::string_view property) const override
    {
        return property != "payload";
    }

    void Serialize(const ECS::World& world, ECS::EntityHandle entity,
                   const SceneWriteContext& ctx,
                   std::vector<std::string>& outLines) const override
    {
        const auto* c = world.GetComponent<Components::TerrainSculptZone>(entity);
        if (!c) return;
        outLines.push_back(std::string("TerrainSculptZone.extentX = ") + FormatFloat(c->ExtentX));
        outLines.push_back(std::string("TerrainSculptZone.extentZ = ") + FormatFloat(c->ExtentZ));
        outLines.push_back(std::string("TerrainSculptZone.falloff = ") + FormatFloat(c->Falloff));
        outLines.push_back(std::string("TerrainSculptZone.priority = ") + FormatFloat(c->Priority));
        outLines.push_back(std::string("TerrainSculptZone.blend = ") + std::to_string(static_cast<uint32>(c->Blend)));
        SerializeAssetGuid(outLines, ctx, kSculptZoneFileField, c->PayloadRef.ToGuid());
    }

    bool ApplyProperty(ECS::World& world, ECS::EntityHandle entity, const SceneReadContext& ctx,
                       std::string_view property, std::string_view value,
                       std::string* outError) const override
    {
        Components::TerrainSculptZone c{};
        CopyStoredComponent(c, world.GetComponent<Components::TerrainSculptZone>(entity));

        if (property == "extentx")       { if (!ParseFloat(value, c.ExtentX, outError)) return false; }
        else if (property == "extentz")  { if (!ParseFloat(value, c.ExtentZ, outError)) return false; }
        else if (property == "falloff")  { if (!ParseFloat(value, c.Falloff, outError)) return false; }
        else if (property == "priority") { if (!ParseFloat(value, c.Priority, outError)) return false; }
        else if (property == "blend")
        {
            if (!ParseBlend(ctx, value, BlendSet::HeightOperators, c.Blend, outError)) return false;
        }
        else if (property == "payload")
        {
            if (!ParseZonePayloadRef(value, c.PayloadRef, outError)) return false;
        }
        else { return ReportUnknownField(ctx, GetComponentName(), property, outError); }

        world.AddComponentImmediate(entity, c);
        return true;
    }

    void EnumerateAssetReferences(const ECS::World& world, ECS::EntityHandle entity,
                                  const AssetRefVisitor& visitor) const override
    {
        const auto* c = world.GetComponent<Components::TerrainSculptZone>(entity);
        if (!c || !visitor) return;
        const GUID g = c->PayloadRef.ToGuid();
        if (g.IsNull()) return;
        visitor(g, AssetType::TerrainZoneData, std::string_view{}, "payload");
    }

    bool AddDefault(ECS::World& world, ECS::EntityHandle entity, std::string* /*outError*/) const override
    {
        if (world.GetComponent<Components::TerrainSculptZone>(entity)) return true;
        world.AddComponentImmediate(entity, Components::TerrainSculptZone{});
        return true;
    }

    bool Remove(ECS::World& world, ECS::EntityHandle entity) const override
    {
        world.RemoveComponentImmediate<Components::TerrainSculptZone>(entity);
        return true;
    }
};

class TerrainPaintZoneSchema final : public ISceneComponentSchema
{
public:
    std::string_view GetComponentName() const override { return "TerrainPaintZone"; }
    ECS::ComponentTypeId GetOwnedComponentType() const override
    {
        return ECS::GetComponentTypeId<Components::TerrainPaintZone>();
    }
    bool IsSavedInSettings(const ECS::World&, ECS::EntityHandle, std::string_view property) const override
    {
        return property != "payload";
    }

    void Serialize(const ECS::World& world, ECS::EntityHandle entity,
                   const SceneWriteContext& ctx,
                   std::vector<std::string>& outLines) const override
    {
        const auto* c = world.GetComponent<Components::TerrainPaintZone>(entity);
        if (!c) return;
        outLines.push_back(std::string("TerrainPaintZone.extentX = ") + FormatFloat(c->ExtentX));
        outLines.push_back(std::string("TerrainPaintZone.extentZ = ") + FormatFloat(c->ExtentZ));
        outLines.push_back(std::string("TerrainPaintZone.falloff = ") + FormatFloat(c->Falloff));
        outLines.push_back(std::string("TerrainPaintZone.priority = ") + FormatFloat(c->Priority));
        outLines.push_back(std::string("TerrainPaintZone.layerIndex = ") + std::to_string(c->LayerIndex));
        outLines.push_back(std::string("TerrainPaintZone.strength = ") + FormatFloat(c->Strength));
        SerializeAssetGuid(outLines, ctx, kPaintZoneFileField, c->PayloadRef.ToGuid());
    }

    bool ApplyProperty(ECS::World& world, ECS::EntityHandle entity, const SceneReadContext& ctx,
                       std::string_view property, std::string_view value,
                       std::string* outError) const override
    {
        Components::TerrainPaintZone c{};
        CopyStoredComponent(c, world.GetComponent<Components::TerrainPaintZone>(entity));

        if (property == "extentx")         { if (!ParseFloat(value, c.ExtentX, outError)) return false; }
        else if (property == "extentz")    { if (!ParseFloat(value, c.ExtentZ, outError)) return false; }
        else if (property == "falloff")    { if (!ParseFloat(value, c.Falloff, outError)) return false; }
        else if (property == "priority")   { if (!ParseFloat(value, c.Priority, outError)) return false; }
        else if (property == "layerindex") { if (!ParseInteger(value, c.LayerIndex, outError)) return false; c.LayerIndex = std::min(c.LayerIndex, Terrain::kMaxTerrainMaterialLayers - 1u); }
        else if (property == "strength")   { if (!ParseFloat(value, c.Strength, outError)) return false; }
        else if (property == "payload")
        {
            if (!ParseZonePayloadRef(value, c.PayloadRef, outError)) return false;
        }
        else { return ReportUnknownField(ctx, GetComponentName(), property, outError); }

        world.AddComponentImmediate(entity, c);
        return true;
    }

    void EnumerateAssetReferences(const ECS::World& world, ECS::EntityHandle entity,
                                  const AssetRefVisitor& visitor) const override
    {
        const auto* c = world.GetComponent<Components::TerrainPaintZone>(entity);
        if (!c || !visitor) return;
        const GUID g = c->PayloadRef.ToGuid();
        if (g.IsNull()) return;
        visitor(g, AssetType::TerrainZoneData, std::string_view{}, "payload");
    }

    bool AddDefault(ECS::World& world, ECS::EntityHandle entity, std::string* /*outError*/) const override
    {
        if (world.GetComponent<Components::TerrainPaintZone>(entity)) return true;
        world.AddComponentImmediate(entity, Components::TerrainPaintZone{});
        return true;
    }

    bool Remove(ECS::World& world, ECS::EntityHandle entity) const override
    {
        world.RemoveComponentImmediate<Components::TerrainPaintZone>(entity);
        return true;
    }
};

class TerrainColorZoneSchema final : public ISceneComponentSchema
{
public:
    std::string_view GetComponentName() const override { return "TerrainColorZone"; }
    ECS::ComponentTypeId GetOwnedComponentType() const override
    {
        return ECS::GetComponentTypeId<Components::TerrainColorZone>();
    }
    bool IsSavedInSettings(const ECS::World&, ECS::EntityHandle, std::string_view property) const override
    {
        return property != "payload";
    }

    void Serialize(const ECS::World& world, ECS::EntityHandle entity,
                   const SceneWriteContext& ctx,
                   std::vector<std::string>& outLines) const override
    {
        const auto* c = world.GetComponent<Components::TerrainColorZone>(entity);
        if (!c) return;
        outLines.push_back(std::string("TerrainColorZone.extentX = ") + FormatFloat(c->ExtentX));
        outLines.push_back(std::string("TerrainColorZone.extentZ = ") + FormatFloat(c->ExtentZ));
        outLines.push_back(std::string("TerrainColorZone.falloff = ") + FormatFloat(c->Falloff));
        outLines.push_back(std::string("TerrainColorZone.priority = ") + FormatFloat(c->Priority));
        SerializeAssetGuid(outLines, ctx, kColorZoneFileField, c->PayloadRef.ToGuid());
    }

    bool ApplyProperty(ECS::World& world, ECS::EntityHandle entity, const SceneReadContext& ctx,
                       std::string_view property, std::string_view value,
                       std::string* outError) const override
    {
        Components::TerrainColorZone c{};
        CopyStoredComponent(c, world.GetComponent<Components::TerrainColorZone>(entity));

        if (property == "extentx")       { if (!ParseFloat(value, c.ExtentX, outError)) return false; }
        else if (property == "extentz")  { if (!ParseFloat(value, c.ExtentZ, outError)) return false; }
        else if (property == "falloff")  { if (!ParseFloat(value, c.Falloff, outError)) return false; }
        else if (property == "priority") { if (!ParseFloat(value, c.Priority, outError)) return false; }
        else if (property == "payload")
        {
            if (!ParseZonePayloadRef(value, c.PayloadRef, outError)) return false;
        }
        else { return ReportUnknownField(ctx, GetComponentName(), property, outError); }

        world.AddComponentImmediate(entity, c);
        return true;
    }

    void EnumerateAssetReferences(const ECS::World& world, ECS::EntityHandle entity,
                                  const AssetRefVisitor& visitor) const override
    {
        const auto* c = world.GetComponent<Components::TerrainColorZone>(entity);
        if (!c || !visitor) return;
        const GUID g = c->PayloadRef.ToGuid();
        if (g.IsNull()) return;
        visitor(g, AssetType::TerrainZoneData, std::string_view{}, "payload");
    }

    bool AddDefault(ECS::World& world, ECS::EntityHandle entity, std::string* /*outError*/) const override
    {
        if (world.GetComponent<Components::TerrainColorZone>(entity)) return true;
        world.AddComponentImmediate(entity, Components::TerrainColorZone{});
        return true;
    }

    bool Remove(ECS::World& world, ECS::EntityHandle entity) const override
    {
        world.RemoveComponentImmediate<Components::TerrainColorZone>(entity);
        return true;
    }
};

// ---------------------------------------------------------------------------
// Modifier volume + effects (design §2a)
// ---------------------------------------------------------------------------

class TerrainModifierVolumeSchema final : public ISceneComponentSchema
{
public:
    std::string_view GetComponentName() const override { return "TerrainModifierVolume"; }
    ECS::ComponentTypeId GetOwnedComponentType() const override
    {
        return ECS::GetComponentTypeId<Components::TerrainModifierVolume>();
    }

    void Serialize(const ECS::World& world, ECS::EntityHandle entity,
                   [[maybe_unused]] const SceneWriteContext& ctx,
                   std::vector<std::string>& outLines) const override
    {
        const auto* c = world.GetComponent<Components::TerrainModifierVolume>(entity);
        if (!c) return;
        outLines.push_back(std::string("TerrainModifierVolume.shape = ") + std::to_string(static_cast<uint32>(c->Shape)));
        outLines.push_back(std::string("TerrainModifierVolume.radius = ") + FormatFloat(c->Radius));
        outLines.push_back(std::string("TerrainModifierVolume.rectHalfX = ") + FormatFloat(c->RectHalfX));
        outLines.push_back(std::string("TerrainModifierVolume.rectHalfZ = ") + FormatFloat(c->RectHalfZ));
        outLines.push_back(std::string("TerrainModifierVolume.falloff = ") + FormatFloat(c->Falloff));
        outLines.push_back(std::string("TerrainModifierVolume.falloffInward = ") + FormatFloat(c->FalloffInward));
        outLines.push_back(std::string("TerrainModifierVolume.stationSpacing = ") + FormatFloat(c->StationSpacing));
        outLines.push_back(std::string("TerrainModifierVolume.weight = ") + FormatFloat(c->Weight));
        outLines.push_back(std::string("TerrainModifierVolume.priority = ") + FormatFloat(c->Priority));
    }

    bool ApplyProperty(ECS::World& world, ECS::EntityHandle entity, const SceneReadContext& ctx,
                       std::string_view property, std::string_view value,
                       std::string* outError) const override
    {
        Components::TerrainModifierVolume c{};
        CopyStoredComponent(c, world.GetComponent<Components::TerrainModifierVolume>(entity));

        if (property == "shape")
        {
            uint32 v = 0;
            if (!ParseInteger(value, v, outError)) return false;
            if (v > static_cast<uint32>(Components::TerrainVolumeShape::Global))
            {
                if (outError) *outError = "shape must be 0-4";
                return false;
            }
            c.Shape = static_cast<Components::TerrainVolumeShape>(v);
        }
        else if (property == "radius")        { if (!ParseFloat(value, c.Radius, outError)) return false; }
        else if (property == "recthalfx")     { if (!ParseFloat(value, c.RectHalfX, outError)) return false; }
        else if (property == "recthalfz")     { if (!ParseFloat(value, c.RectHalfZ, outError)) return false; }
        else if (property == "falloff")       { if (!ParseFloat(value, c.Falloff, outError)) return false; }
        else if (property == "falloffinward") { if (!ParseFloat(value, c.FalloffInward, outError)) return false; }
        else if (property == "stationspacing"){ if (!ParseFloat(value, c.StationSpacing, outError)) return false; }
        else if (property == "weight")        { if (!ParseFloat(value, c.Weight, outError)) return false; }
        else if (property == "priority")      { if (!ParseFloat(value, c.Priority, outError)) return false; }
        else { return ReportUnknownField(ctx, GetComponentName(), property, outError); }

        world.AddComponentImmediate(entity, c);
        return true;
    }

    bool AddDefault(ECS::World& world, ECS::EntityHandle entity, std::string* /*outError*/) const override
    {
        if (world.GetComponent<Components::TerrainModifierVolume>(entity)) return true;
        world.AddComponentImmediate(entity, Components::TerrainModifierVolume{});
        return true;
    }

    bool Remove(ECS::World& world, ECS::EntityHandle entity) const override
    {
        world.RemoveComponentImmediate<Components::TerrainModifierVolume>(entity);
        return true;
    }
};

// The shared effect fields (StackOrder, Enabled) that every effect block carries.
template <class TEffect>
static void SerializeEffectBase(const TEffect& c, const char* prefix, std::vector<std::string>& outLines)
{
    const std::string p = std::string(prefix) + ".";
    outLines.push_back(p + "stackOrder = " + std::to_string(c.StackOrder));
    outLines.push_back(p + "enabled = " + (c.Enabled ? "true" : "false"));
}

// Parses a shared effect field; `handled` reports whether it was one, so callers
// can try their own fields next.
template <class TEffect>
static bool ApplyEffectBaseProperty(TEffect& c, std::string_view property, std::string_view value,
                                    std::string* outError, bool& handled)
{
    handled = true;
    if (property == "stackorder")
    {
        switch (ParseIntegerToken(value, c.StackOrder))
        {
        case IntegerTokenResult::Ok:
            return true;
        case IntegerTokenResult::OutOfRange:
            if (outError) *outError = "stackOrder must be from -2147483648 to 2147483647";
            return false;
        case IntegerTokenResult::Malformed:
            break;
        }
        if (outError) *outError = "stackOrder must be a whole number, for example stackOrder = 3";
        return false;
    }
    if (property == "enabled") return ParseBool(value, c.Enabled, outError);
    handled = false;
    return true;
}

// Writes a quoted pool-group name into the fixed field. Shared by every poolable
// effect's schema, so no authoring route can disagree about the bound.
template <typename TEffect>
static bool ApplyEffectPoolGroup(TEffect& c, std::string_view value,
                                 std::string* outError)
{
    std::string s;
    if (!ParseQuotedString(value, s, outError))
        return false;
    // A name longer than the field is REFUSED rather than truncated: truncation
    // would silently MERGE two pools whose first 31 characters agree, so it is
    // reported where the scene is loaded. The inspector's row refuses the same
    // edit for the same reason, so the two authoring routes agree.
    if (s.size() >= sizeof(c.PoolGroup))
    {
        if (outError)
            *outError = "poolGroup is longer than kTerrainPoolGroupCapacity - 1 characters";
        return false;
    }
    std::memset(c.PoolGroup, 0, sizeof(c.PoolGroup));
    std::memcpy(c.PoolGroup, s.data(), s.size());
    return true;
}

class TerrainFlattenEffectSchema final : public ISceneComponentSchema
{
public:
    std::string_view GetComponentName() const override { return "TerrainFlattenEffect"; }
    ECS::ComponentTypeId GetOwnedComponentType() const override
    {
        return ECS::GetComponentTypeId<Components::TerrainFlattenEffect>();
    }

    void Serialize(const ECS::World& world, ECS::EntityHandle entity,
                   [[maybe_unused]] const SceneWriteContext& ctx,
                   std::vector<std::string>& outLines) const override
    {
        const auto* c = world.GetComponent<Components::TerrainFlattenEffect>(entity);
        if (!c) return;
        SerializeEffectBase(*c, "TerrainFlattenEffect", outLines);
        outLines.push_back(std::string("TerrainFlattenEffect.targetHeight = ") + FormatFloat(c->TargetHeight));
        outLines.push_back(std::string("TerrainFlattenEffect.useVolumeHeight = ") + (c->UseVolumeHeight ? "true" : "false"));
        outLines.push_back(std::string("TerrainFlattenEffect.blend = ") + std::to_string(static_cast<uint32>(c->Blend)));
        outLines.push_back(std::string("TerrainFlattenEffect.blendSmoothing = ") + FormatFloat(c->BlendSmoothing));
        // The pool group is authored and read as TEXT. It resolves to a StringId
        // at gather, but a hash in the scene file would be unreadable in review
        // and unwritable by the content tools that emit these entities.
        outLines.push_back(std::string("TerrainFlattenEffect.poolGroup = ")
                           + FormatQuoted(Components::EffectPoolName(*c)));
        outLines.push_back(std::string("TerrainFlattenEffect.respectClaims = ") + (c->RespectClaims ? "true" : "false"));
    }

    bool ApplyProperty(ECS::World& world, ECS::EntityHandle entity, const SceneReadContext& ctx,
                       std::string_view property, std::string_view value,
                       std::string* outError) const override
    {
        Components::TerrainFlattenEffect c{};
        CopyStoredComponent(c, world.GetComponent<Components::TerrainFlattenEffect>(entity));

        bool handled = false;
        if (!ApplyEffectBaseProperty(c, property, value, outError, handled)) return false;
        if (!handled)
        {
            if (property == "targetheight")         { if (!ParseFloat(value, c.TargetHeight, outError)) return false; }
            else if (property == "usevolumeheight") { if (!ParseBool(value, c.UseVolumeHeight, outError)) return false; }
            else if (property == "blend")           { if (!ParseBlend(ctx, value, BlendSet::HeightOperatorsAndPool, c.Blend, outError)) return false; }
            else if (property == "blendsmoothing")  { if (!ParseFloat(value, c.BlendSmoothing, outError)) return false; }
            else if (property == "poolgroup")       { if (!ApplyEffectPoolGroup(c, value, outError)) return false; }
            else if (property == "respectclaims")   { if (!ParseBool(value, c.RespectClaims, outError)) return false; }
            else { return ReportUnknownField(ctx, GetComponentName(), property, outError); }
        }

        world.AddComponentImmediate(entity, c);
        return true;
    }

    bool AddDefault(ECS::World& world, ECS::EntityHandle entity, std::string* /*outError*/) const override
    {
        if (world.GetComponent<Components::TerrainFlattenEffect>(entity)) return true;
        Components::TerrainFlattenEffect fx{};
        fx.StackOrder = NextEffectStackOrder(world, entity);
        world.AddComponentImmediate(entity, fx);
        return true;
    }

    bool Remove(ECS::World& world, ECS::EntityHandle entity) const override
    {
        world.RemoveComponentImmediate<Components::TerrainFlattenEffect>(entity);
        return true;
    }
};

class TerrainGroundClaimEffectSchema final : public ISceneComponentSchema
{
public:
    std::string_view GetComponentName() const override { return "TerrainGroundClaimEffect"; }
    ECS::ComponentTypeId GetOwnedComponentType() const override
    {
        return ECS::GetComponentTypeId<Components::TerrainGroundClaimEffect>();
    }

    void Serialize(const ECS::World& world, ECS::EntityHandle entity,
                   [[maybe_unused]] const SceneWriteContext& ctx,
                   std::vector<std::string>& outLines) const override
    {
        const auto* c = world.GetComponent<Components::TerrainGroundClaimEffect>(entity);
        if (!c) return;
        SerializeEffectBase(*c, "TerrainGroundClaimEffect", outLines);
        outLines.push_back(std::string("TerrainGroundClaimEffect.strength = ") + FormatFloat(c->Strength));
    }

    bool ApplyProperty(ECS::World& world, ECS::EntityHandle entity,
                       const SceneReadContext& ctx,
                       std::string_view property, std::string_view value,
                       std::string* outError) const override
    {
        Components::TerrainGroundClaimEffect c{};
        CopyStoredComponent(c, world.GetComponent<Components::TerrainGroundClaimEffect>(entity));

        bool handled = false;
        if (!ApplyEffectBaseProperty(c, property, value, outError, handled)) return false;
        if (!handled)
        {
            if (property == "strength") { if (!ParseFloat(value, c.Strength, outError)) return false; }
            else { return ReportUnknownField(ctx, GetComponentName(), property, outError); }
        }

        world.AddComponentImmediate(entity, c);
        return true;
    }

    bool AddDefault(ECS::World& world, ECS::EntityHandle entity, std::string* /*outError*/) const override
    {
        if (world.GetComponent<Components::TerrainGroundClaimEffect>(entity)) return true;
        Components::TerrainGroundClaimEffect fx{};
        fx.StackOrder = NextEffectStackOrder(world, entity);
        world.AddComponentImmediate(entity, fx);
        return true;
    }

    bool Remove(ECS::World& world, ECS::EntityHandle entity) const override
    {
        world.RemoveComponentImmediate<Components::TerrainGroundClaimEffect>(entity);
        return true;
    }
};

class TerrainGrassEffectSchema final : public ISceneComponentSchema
{
public:
    std::string_view GetComponentName() const override { return "TerrainGrassEffect"; }
    ECS::ComponentTypeId GetOwnedComponentType() const override
    {
        return ECS::GetComponentTypeId<Components::TerrainGrassEffect>();
    }

    void Serialize(const ECS::World& world, ECS::EntityHandle entity,
                   const SceneWriteContext&, std::vector<std::string>& outLines) const override
    {
        const auto* c = world.GetComponent<Components::TerrainGrassEffect>(entity);
        if (!c) return;
        SerializeEffectBase(*c, "TerrainGrassEffect", outLines);
        outLines.push_back(std::string("TerrainGrassEffect.heightScale = ") + FormatFloat(c->HeightScale));
        outLines.push_back(std::string("TerrainGrassEffect.densityScale = ") + FormatFloat(c->DensityScale));
        outLines.push_back(std::string("TerrainGrassEffect.groundDarkeningScale = ")
                           + FormatFloat(c->GroundDarkeningScale));
    }

    bool ApplyProperty(ECS::World& world, ECS::EntityHandle entity,
                       const SceneReadContext& ctx, std::string_view property,
                       std::string_view value, std::string* outError) const override
    {
        Components::TerrainGrassEffect c{};
        CopyStoredComponent(c, world.GetComponent<Components::TerrainGrassEffect>(entity));
        bool handled = false;
        if (!ApplyEffectBaseProperty(c, property, value, outError, handled)) return false;
        if (!handled)
        {
            float32* field = property == "heightscale" ? &c.HeightScale :
                             property == "densityscale" ? &c.DensityScale :
                             property == "grounddarkeningscale" ? &c.GroundDarkeningScale : nullptr;
            if (!field) { return ReportUnknownField(ctx, GetComponentName(), property, outError); }
            float32 parsed = 0.0f;
            if (!ParseFiniteFloat(value, parsed, outError)) return false;
            *field = Components::ClampTerrainGrassEffectScale(parsed);
        }
        world.AddComponentImmediate(entity, c);
        return true;
    }

    bool AddDefault(ECS::World& world, ECS::EntityHandle entity, std::string*) const override
    {
        if (world.GetComponent<Components::TerrainGrassEffect>(entity)) return true;
        Components::TerrainGrassEffect fx{};
        fx.StackOrder = NextEffectStackOrder(world, entity);
        world.AddComponentImmediate(entity, fx);
        return true;
    }

    bool Remove(ECS::World& world, ECS::EntityHandle entity) const override
    {
        world.RemoveComponentImmediate<Components::TerrainGrassEffect>(entity);
        return true;
    }
};

// The colour is three keys, linear, so the scene reads as the inspector's value text.
class TerrainColorEffectSchema final : public ISceneComponentSchema
{
public:
    std::string_view GetComponentName() const override { return "TerrainColorEffect"; }
    ECS::ComponentTypeId GetOwnedComponentType() const override
    {
        return ECS::GetComponentTypeId<Components::TerrainColorEffect>();
    }

    void Serialize(const ECS::World& world, ECS::EntityHandle entity,
                   const SceneWriteContext&, std::vector<std::string>& outLines) const override
    {
        const auto* c = world.GetComponent<Components::TerrainColorEffect>(entity);
        if (!c) return;
        SerializeEffectBase(*c, "TerrainColorEffect", outLines);
        outLines.push_back(std::string("TerrainColorEffect.colorR = ") + FormatFloat(c->Color.r));
        outLines.push_back(std::string("TerrainColorEffect.colorG = ") + FormatFloat(c->Color.g));
        outLines.push_back(std::string("TerrainColorEffect.colorB = ") + FormatFloat(c->Color.b));
        outLines.push_back(std::string("TerrainColorEffect.strength = ") + FormatFloat(c->Strength));
    }

    bool ApplyProperty(ECS::World& world, ECS::EntityHandle entity,
                       const SceneReadContext& ctx, std::string_view property,
                       std::string_view value, std::string* outError) const override
    {
        Components::TerrainColorEffect c{};
        CopyStoredComponent(c, world.GetComponent<Components::TerrainColorEffect>(entity));
        bool handled = false;
        if (!ApplyEffectBaseProperty(c, property, value, outError, handled)) return false;
        if (!handled)
        {
            float32* field = property == "colorr" ? &c.Color.r :
                             property == "colorg" ? &c.Color.g :
                             property == "colorb" ? &c.Color.b :
                             property == "strength" ? &c.Strength : nullptr;
            if (!field) { return ReportUnknownField(ctx, GetComponentName(), property, outError); }
            float32 parsed = 0.0f;
            if (!ParseFiniteFloat(value, parsed, outError)) return false;
            *field = Components::ClampTerrainColorEffectValue(parsed);
        }
        world.AddComponentImmediate(entity, c);
        return true;
    }

    bool AddDefault(ECS::World& world, ECS::EntityHandle entity, std::string*) const override
    {
        if (world.GetComponent<Components::TerrainColorEffect>(entity)) return true;
        Components::TerrainColorEffect fx{};
        fx.StackOrder = NextEffectStackOrder(world, entity);
        world.AddComponentImmediate(entity, fx);
        return true;
    }

    bool Remove(ECS::World& world, ECS::EntityHandle entity) const override
    {
        world.RemoveComponentImmediate<Components::TerrainColorEffect>(entity);
        return true;
    }
};

class TerrainHeightOffsetEffectSchema final : public ISceneComponentSchema
{
public:
    std::string_view GetComponentName() const override { return "TerrainHeightOffsetEffect"; }
    ECS::ComponentTypeId GetOwnedComponentType() const override
    {
        return ECS::GetComponentTypeId<Components::TerrainHeightOffsetEffect>();
    }

    void Serialize(const ECS::World& world, ECS::EntityHandle entity,
                   [[maybe_unused]] const SceneWriteContext& ctx,
                   std::vector<std::string>& outLines) const override
    {
        const auto* c = world.GetComponent<Components::TerrainHeightOffsetEffect>(entity);
        if (!c) return;
        SerializeEffectBase(*c, "TerrainHeightOffsetEffect", outLines);
        outLines.push_back(std::string("TerrainHeightOffsetEffect.offset = ") + FormatFloat(c->Offset));
        outLines.push_back(std::string("TerrainHeightOffsetEffect.blend = ") + std::to_string(static_cast<uint32>(c->Blend)));
        outLines.push_back(std::string("TerrainHeightOffsetEffect.blendSmoothing = ") + FormatFloat(c->BlendSmoothing));
        outLines.push_back(std::string("TerrainHeightOffsetEffect.poolGroup = ")
                           + FormatQuoted(Components::EffectPoolName(*c)));
        outLines.push_back(std::string("TerrainHeightOffsetEffect.respectClaims = ") + (c->RespectClaims ? "true" : "false"));
    }

    bool ApplyProperty(ECS::World& world, ECS::EntityHandle entity, const SceneReadContext& ctx,
                       std::string_view property, std::string_view value,
                       std::string* outError) const override
    {
        Components::TerrainHeightOffsetEffect c{};
        CopyStoredComponent(c, world.GetComponent<Components::TerrainHeightOffsetEffect>(entity));

        bool handled = false;
        if (!ApplyEffectBaseProperty(c, property, value, outError, handled)) return false;
        if (!handled)
        {
            if (property == "offset") { if (!ParseFloat(value, c.Offset, outError)) return false; }
            else if (property == "blend")
            {
                if (!ParseBlend(ctx, value, BlendSet::HeightOperatorsAndPool, c.Blend, outError)) return false;
            }
            else if (property == "blendsmoothing") { if (!ParseFloat(value, c.BlendSmoothing, outError)) return false; }
            else if (property == "poolgroup") { if (!ApplyEffectPoolGroup(c, value, outError)) return false; }
            else if (property == "respectclaims") { if (!ParseBool(value, c.RespectClaims, outError)) return false; }
            else { return ReportUnknownField(ctx, GetComponentName(), property, outError); }
        }

        world.AddComponentImmediate(entity, c);
        return true;
    }

    bool AddDefault(ECS::World& world, ECS::EntityHandle entity, std::string* /*outError*/) const override
    {
        if (world.GetComponent<Components::TerrainHeightOffsetEffect>(entity)) return true;
        Components::TerrainHeightOffsetEffect fx{};
        fx.StackOrder = NextEffectStackOrder(world, entity);
        world.AddComponentImmediate(entity, fx);
        return true;
    }

    bool Remove(ECS::World& world, ECS::EntityHandle entity) const override
    {
        world.RemoveComponentImmediate<Components::TerrainHeightOffsetEffect>(entity);
        return true;
    }
};

class TerrainNoiseEffectSchema final : public ISceneComponentSchema
{
public:
    std::string_view GetComponentName() const override { return "TerrainNoiseEffect"; }
    ECS::ComponentTypeId GetOwnedComponentType() const override
    {
        return ECS::GetComponentTypeId<Components::TerrainNoiseEffect>();
    }

    void Serialize(const ECS::World& world, ECS::EntityHandle entity,
                   [[maybe_unused]] const SceneWriteContext& ctx,
                   std::vector<std::string>& outLines) const override
    {
        const auto* c = world.GetComponent<Components::TerrainNoiseEffect>(entity);
        if (!c) return;
        SerializeEffectBase(*c, "TerrainNoiseEffect", outLines);
        outLines.push_back(std::string("TerrainNoiseEffect.blend = ") + std::to_string(static_cast<uint32>(c->Blend)));
        outLines.push_back(std::string("TerrainNoiseEffect.mode = ") + std::to_string(static_cast<uint32>(c->Mode)));
        outLines.push_back(std::string("TerrainNoiseEffect.preset = ") + std::to_string(static_cast<uint32>(c->Preset)));
        outLines.push_back(std::string("TerrainNoiseEffect.featureSize = ") + FormatFloat(c->FeatureSize));
        outLines.push_back(std::string("TerrainNoiseEffect.amplitude = ") + FormatFloat(c->Amplitude));
        outLines.push_back(std::string("TerrainNoiseEffect.octaves = ") + std::to_string(c->Octaves));
        outLines.push_back(std::string("TerrainNoiseEffect.seed = ") + std::to_string(c->Seed));
        outLines.push_back(std::string("TerrainNoiseEffect.lacunarity = ") + FormatFloat(c->Lacunarity));
        outLines.push_back(std::string("TerrainNoiseEffect.persistence = ") + FormatFloat(c->Persistence));
        outLines.push_back(std::string("TerrainNoiseEffect.blendSmoothing = ") + FormatFloat(c->BlendSmoothing));
        outLines.push_back(std::string("TerrainNoiseEffect.erosionStrength = ") + FormatFloat(c->ErosionStrength));
        outLines.push_back(std::string("TerrainNoiseEffect.erosionOctaves = ") + std::to_string(c->ErosionOctaves));
        outLines.push_back(std::string("TerrainNoiseEffect.erosionFrequency = ") + FormatFloat(c->ErosionFrequency));
        outLines.push_back(std::string("TerrainNoiseEffect.erosionDetail = ") + FormatFloat(c->ErosionDetail));
        outLines.push_back(std::string("TerrainNoiseEffect.erosionGullyWeight = ") + FormatFloat(c->ErosionGullyWeight));
        outLines.push_back(std::string("TerrainNoiseEffect.erosionEdgeRounding = ") + FormatFloat(c->ErosionEdgeRounding));
        outLines.push_back(std::string("TerrainNoiseEffect.erosionFade = ") + FormatFloat(c->ErosionFade));
        outLines.push_back(std::string("TerrainNoiseEffect.poolGroup = ")
                           + FormatQuoted(Components::EffectPoolName(*c)));
        outLines.push_back(std::string("TerrainNoiseEffect.respectClaims = ") + (c->RespectClaims ? "true" : "false"));
    }

    bool ApplyProperty(ECS::World& world, ECS::EntityHandle entity, const SceneReadContext& ctx,
                       std::string_view property, std::string_view value,
                       std::string* outError) const override
    {
        Components::TerrainNoiseEffect c{};
        CopyStoredComponent(c, world.GetComponent<Components::TerrainNoiseEffect>(entity));

        bool handled = false;
        if (!ApplyEffectBaseProperty(c, property, value, outError, handled)) return false;
        if (!handled)
        {
            if (property == "blend")
            {
                if (!ParseBlend(ctx, value, BlendSet::HeightOperatorsAndPool, c.Blend, outError)) return false;
            }
            else if (property == "mode")
            {
                uint32 v = 0;
                if (!ParseInteger(value, v, outError)) return false;
                if (v > static_cast<uint32>(Components::TerrainNoiseMode::Generated))
                {
                    if (outError) *outError = "mode must be 0 (Displace) or 1 (Generated)";
                    return false;
                }
                c.Mode = static_cast<Components::TerrainNoiseMode>(v);
            }
            else if (property == "preset")
            {
                uint32 v = 0;
                if (!ParseInteger(value, v, outError)) return false;
                if (v > static_cast<uint32>(Components::TerrainNoisePreset::Rugged))
                {
                    if (outError) *outError = "preset must be 0 (Rolling), 1 (Smooth) or 2 (Rugged)";
                    return false;
                }
                c.Preset = static_cast<Components::TerrainNoisePreset>(v);
            }
            else if (property == "featuresize") { if (!ParseFloat(value, c.FeatureSize, outError)) return false; }
            else if (property == "amplitude")   { if (!ParseFloat(value, c.Amplitude, outError)) return false; }
            else if (property == "octaves")     { if (!ParseInteger(value, c.Octaves, outError)) return false; }
            else if (property == "seed")        { if (!ParseInteger(value, c.Seed, outError)) return false; }
            else if (property == "lacunarity")  { if (!ParseFloat(value, c.Lacunarity, outError)) return false; }
            else if (property == "persistence") { if (!ParseFloat(value, c.Persistence, outError)) return false; }
            else if (property == "blendsmoothing") { if (!ParseFloat(value, c.BlendSmoothing, outError)) return false; }
            else if (property == "erosionstrength")     { if (!ParseFloat(value, c.ErosionStrength, outError)) return false; }
            else if (property == "erosionoctaves")      { if (!ParseInteger(value, c.ErosionOctaves, outError)) return false; }
            else if (property == "erosionfrequency")    { if (!ParseFloat(value, c.ErosionFrequency, outError)) return false; }
            else if (property == "erosiondetail")       { if (!ParseFloat(value, c.ErosionDetail, outError)) return false; }
            else if (property == "erosiongullyweight")  { if (!ParseFloat(value, c.ErosionGullyWeight, outError)) return false; }
            else if (property == "erosionedgerounding") { if (!ParseFloat(value, c.ErosionEdgeRounding, outError)) return false; }
            else if (property == "erosionfade")         { if (!ParseFloat(value, c.ErosionFade, outError)) return false; }
            else if (property == "poolgroup")     { if (!ApplyEffectPoolGroup(c, value, outError)) return false; }
            else if (property == "respectclaims") { if (!ParseBool(value, c.RespectClaims, outError)) return false; }
            else { return ReportUnknownField(ctx, GetComponentName(), property, outError); }
        }

        world.AddComponentImmediate(entity, c);
        return true;
    }

    bool AddDefault(ECS::World& world, ECS::EntityHandle entity, std::string* /*outError*/) const override
    {
        if (world.GetComponent<Components::TerrainNoiseEffect>(entity)) return true;
        Components::TerrainNoiseEffect fx{};
        fx.StackOrder = NextEffectStackOrder(world, entity);
        world.AddComponentImmediate(entity, fx);
        return true;
    }

    bool Remove(ECS::World& world, ECS::EntityHandle entity) const override
    {
        world.RemoveComponentImmediate<Components::TerrainNoiseEffect>(entity);
        return true;
    }
};

class TerrainStampEffectSchema final : public ISceneComponentSchema
{
public:
    std::string_view GetComponentName() const override { return "TerrainStampEffect"; }
    ECS::ComponentTypeId GetOwnedComponentType() const override
    {
        return ECS::GetComponentTypeId<Components::TerrainStampEffect>();
    }

    void Serialize(const ECS::World& world, ECS::EntityHandle entity,
                   [[maybe_unused]] const SceneWriteContext& ctx,
                   std::vector<std::string>& outLines) const override
    {
        const auto* c = world.GetComponent<Components::TerrainStampEffect>(entity);
        if (!c) return;
        SerializeEffectBase(*c, "TerrainStampEffect", outLines);
        outLines.push_back(std::string("TerrainStampEffect.blend = ") + std::to_string(static_cast<uint32>(c->Blend)));
        outLines.push_back(std::string("TerrainStampEffect.heightScale = ") + FormatFloat(c->HeightScale));
        outLines.push_back(std::string("TerrainStampEffect.rotation = ") + FormatFloat(c->Rotation));
        outLines.push_back(std::string("TerrainStampEffect.blendSmoothing = ") + FormatFloat(c->BlendSmoothing));
        outLines.push_back(std::string("TerrainStampEffect.poolGroup = ")
                           + FormatQuoted(Components::EffectPoolName(*c)));
        outLines.push_back(std::string("TerrainStampEffect.respectClaims = ") + (c->RespectClaims ? "true" : "false"));
        if (!c->StampAssetGuid.IsNull())
            outLines.push_back(std::string("TerrainStampEffect.stampAsset = \"") + c->StampAssetGuid.ToGuid().ToString() + "\"");
        else if (ctx.WriteEveryField)
            outLines.push_back("TerrainStampEffect.stampAsset = 0");
    }

    bool ApplyProperty(ECS::World& world, ECS::EntityHandle entity, const SceneReadContext& ctx,
                       std::string_view property, std::string_view value,
                       std::string* outError) const override
    {
        Components::TerrainStampEffect c{};
        CopyStoredComponent(c, world.GetComponent<Components::TerrainStampEffect>(entity));

        bool handled = false;
        if (!ApplyEffectBaseProperty(c, property, value, outError, handled)) return false;
        if (!handled)
        {
            if (property == "blend")
            {
                if (!ParseBlend(ctx, value, BlendSet::HeightOperatorsAndPool, c.Blend, outError)) return false;
            }
            else if (property == "heightscale") { if (!ParseFloat(value, c.HeightScale, outError)) return false; }
            else if (property == "rotation")    { if (!ParseFloat(value, c.Rotation, outError)) return false; }
            else if (property == "blendsmoothing") { if (!ParseFloat(value, c.BlendSmoothing, outError)) return false; }
            else if (property == "stampasset")
            {
                SceneValue sv{};
                if (!ParseValue(value, sv, outError)) return false;
                if (long long clearSentinel = 0; TryReadIntValue(sv, clearSentinel) && clearSentinel == 0)
                    c.StampAssetGuid.Clear();
                else if (sv.Kind == SceneValueKind::String)
                {
                    try { c.StampAssetGuid.Set(GUID(sv.StringValue)); }
                    catch (...) { if (outError) *outError = "stampAsset must be a GUID string"; return false; }
                }
                else { if (outError) *outError = "stampAsset must be a GUID string"; return false; }
            }
            else if (property == "poolgroup")     { if (!ApplyEffectPoolGroup(c, value, outError)) return false; }
            else if (property == "respectclaims") { if (!ParseBool(value, c.RespectClaims, outError)) return false; }
            else { return ReportUnknownField(ctx, GetComponentName(), property, outError); }
        }

        world.AddComponentImmediate(entity, c);
        return true;
    }

    void EnumerateAssetReferences(const ECS::World& world, ECS::EntityHandle entity,
                                  const AssetRefVisitor& visitor) const override
    {
        const auto* c = world.GetComponent<Components::TerrainStampEffect>(entity);
        if (!c || !visitor) return;
        const GUID g = c->StampAssetGuid.ToGuid();
        if (g.IsNull()) return;
        // Masks are Texture assets by contract.
        visitor(g, AssetType::Texture, std::string_view{}, "stampasset");
    }

    bool AddDefault(ECS::World& world, ECS::EntityHandle entity, std::string* /*outError*/) const override
    {
        if (world.GetComponent<Components::TerrainStampEffect>(entity)) return true;
        Components::TerrainStampEffect fx{};
        fx.StackOrder = NextEffectStackOrder(world, entity);
        world.AddComponentImmediate(entity, fx);
        return true;
    }

    bool Remove(ECS::World& world, ECS::EntityHandle entity) const override
    {
        world.RemoveComponentImmediate<Components::TerrainStampEffect>(entity);
        return true;
    }
};

class TerrainPaintLayerEffectSchema final : public ISceneComponentSchema
{
public:
    std::string_view GetComponentName() const override { return "TerrainPaintLayerEffect"; }
    ECS::ComponentTypeId GetOwnedComponentType() const override
    {
        return ECS::GetComponentTypeId<Components::TerrainPaintLayerEffect>();
    }

    void Serialize(const ECS::World& world, ECS::EntityHandle entity,
                   [[maybe_unused]] const SceneWriteContext& ctx,
                   std::vector<std::string>& outLines) const override
    {
        const auto* c = world.GetComponent<Components::TerrainPaintLayerEffect>(entity);
        if (!c) return;
        SerializeEffectBase(*c, "TerrainPaintLayerEffect", outLines);
        outLines.push_back(std::string("TerrainPaintLayerEffect.layerIndex = ") + std::to_string(c->LayerIndex));
        outLines.push_back(std::string("TerrainPaintLayerEffect.strength = ") + FormatFloat(c->Strength));
        outLines.push_back(std::string("TerrainPaintLayerEffect.replace = ") + (c->Replace ? "true" : "false"));
        outLines.push_back(std::string("TerrainPaintLayerEffect.respectClaims = ") + (c->RespectClaims ? "true" : "false"));
    }

    bool ApplyProperty(ECS::World& world, ECS::EntityHandle entity, const SceneReadContext& ctx,
                       std::string_view property, std::string_view value,
                       std::string* outError) const override
    {
        Components::TerrainPaintLayerEffect c{};
        CopyStoredComponent(c, world.GetComponent<Components::TerrainPaintLayerEffect>(entity));

        bool handled = false;
        if (!ApplyEffectBaseProperty(c, property, value, outError, handled)) return false;
        if (!handled)
        {
            if (property == "layerindex")    { if (!ParseInteger(value, c.LayerIndex, outError)) return false; c.LayerIndex = std::min(c.LayerIndex, Terrain::kMaxTerrainMaterialLayers - 1u); }
            else if (property == "strength") { if (!ParseFloat(value, c.Strength, outError)) return false; }
            else if (property == "replace")  { if (!ParseBool(value, c.Replace, outError)) return false; }
            else if (property == "respectclaims") { if (!ParseBool(value, c.RespectClaims, outError)) return false; }
            else { return ReportUnknownField(ctx, GetComponentName(), property, outError); }
        }

        world.AddComponentImmediate(entity, c);
        return true;
    }

    bool AddDefault(ECS::World& world, ECS::EntityHandle entity, std::string* /*outError*/) const override
    {
        if (world.GetComponent<Components::TerrainPaintLayerEffect>(entity)) return true;
        Components::TerrainPaintLayerEffect fx{};
        fx.StackOrder = NextEffectStackOrder(world, entity);
        world.AddComponentImmediate(entity, fx);
        return true;
    }

    bool Remove(ECS::World& world, ECS::EntityHandle entity) const override
    {
        world.RemoveComponentImmediate<Components::TerrainPaintLayerEffect>(entity);
        return true;
    }
};

// Peel one `<name><index>.` segment off the front of a property path. Returns
// false when the segment is not `name` followed by digits and a dot; on success
// `outIndex` is the digits and `property` advances past the dot.
static bool PeelIndexedSegment(std::string_view& property, std::string_view name, uint32& outIndex)
{
    if (property.size() <= name.size() || !property.starts_with(name))
        return false;
    std::size_t i = name.size();
    if (!std::isdigit(static_cast<unsigned char>(property[i])))
        return false;
    // Accumulated wide and refused on overflow rather than wrapped: a uint32
    // that wraps addresses a DIFFERENT row than the file names (rule4294967296
    // becomes rule0), which writes authored values into the wrong rule instead
    // of reporting the key as bad.
    uint64 index = 0;
    while (i < property.size() && std::isdigit(static_cast<unsigned char>(property[i])))
    {
        index = index * 10u + static_cast<uint64>(property[i] - '0');
        if (index > std::numeric_limits<uint32>::max())
            return false;
        ++i;
    }
    if (i >= property.size() || property[i] != '.')
        return false;
    outIndex = static_cast<uint32>(index);
    property.remove_prefix(i + 1);
    return true;
}

// Rule rows serialize as indexed keys (rule0.condition1.min), the same shape the
// spline schema uses for its points. That reintroduces the numbered-field style
// the authoring canonical rejected as agent-hostile, and does so knowingly: the
// alternative — one child entity per row — turns a four-row rule set into four
// entities, which is worse for the inspector, the gather and the scene diff.
class TerrainSurfaceRulesEffectSchema final : public ISceneComponentSchema
{
public:
    std::string_view GetComponentName() const override { return "TerrainSurfaceRulesEffect"; }
    ECS::ComponentTypeId GetOwnedComponentType() const override
    {
        return ECS::GetComponentTypeId<Components::TerrainSurfaceRulesEffect>();
    }

    void Serialize(const ECS::World& world, ECS::EntityHandle entity,
                   [[maybe_unused]] const SceneWriteContext& ctx,
                   std::vector<std::string>& outLines) const override
    {
        const auto* c = world.GetComponent<Components::TerrainSurfaceRulesEffect>(entity);
        if (!c) return;
        SerializeEffectBase(*c, "TerrainSurfaceRulesEffect", outLines);

        // Only live rows are written: the fixed-capacity tail is storage. While the mark is set, the rows are
        // derived, not authored: the placement writes them from the terrains' height range
        // (PlaceProvisionedSurfaceRules), so the file holds the mark and no row.
        const bool rowsAuthored = !c->ProvisionedDefaults;
        const uint32 ruleCount = rowsAuthored ? std::min(c->RuleCount, Components::kMaxTerrainSurfaceRules) : 0u;
        if (rowsAuthored)
            outLines.push_back("TerrainSurfaceRulesEffect.ruleCount = " + std::to_string(ruleCount));
        outLines.push_back(std::string("TerrainSurfaceRulesEffect.respectClaims = ")
                           + (c->RespectClaims ? "true" : "false"));
        outLines.push_back(std::string("TerrainSurfaceRulesEffect.provisionedDefaults = ")
                           + (c->ProvisionedDefaults ? "true" : "false"));

        for (uint32 r = 0; r < ruleCount; ++r)
        {
            const Components::TerrainSurfaceRule& rule = c->Rules[r];
            const std::string p = "TerrainSurfaceRulesEffect.rule" + std::to_string(r) + ".";
            outLines.push_back(p + "material = " + std::to_string(rule.MaterialSlot));
            outLines.push_back(p + "strength = " + FormatFloat(rule.Strength));
            outLines.push_back(p + "replace = " + (rule.Replace ? "true" : "false"));

            const uint32 conditionCount = std::min<uint32>(rule.ConditionCount,
                                                           Components::kMaxTerrainRuleConditions);
            outLines.push_back(p + "conditionCount = " + std::to_string(conditionCount));
            for (uint32 i = 0; i < conditionCount; ++i)
            {
                const Components::TerrainRuleCondition& cond = rule.Conditions[i];
                const std::string cp = p + "condition" + std::to_string(i) + ".";
                // A refused number is written again, so a save can tell it from a kind that the user picked.
                const bool refused = cond.RefusedKind != 0;
                const uint32 kind = refused ? cond.RefusedKind : static_cast<uint32>(cond.Kind);
                outLines.push_back(cp + "kind = " + std::to_string(kind));
                outLines.push_back(cp + "curve = "
                                   + std::to_string(static_cast<uint32>(cond.FalloffCurve)));
                outLines.push_back(cp + "min = " + FormatFloat(cond.Min));
                outLines.push_back(cp + "max = " + FormatFloat(cond.Max));
                outLines.push_back(cp + "feather = " + FormatFloat(cond.Feather));
                // Noise parameters only where they mean something, so a slope
                // band's scene block does not carry a frequency nobody reads. A refused kind can be a noise.
                if (refused || cond.Kind == Components::TerrainRuleConditionKind::Noise)
                {
                    outLines.push_back(cp + "noiseFrequency = " + FormatFloat(cond.NoiseFrequency));
                    outLines.push_back(cp + "noiseSeed = " + std::to_string(cond.NoiseSeed));
                }
            }
        }
    }

    bool ApplyProperty(ECS::World& world, ECS::EntityHandle entity, const SceneReadContext& ctx,
                       std::string_view property, std::string_view value,
                       std::string* outError) const override
    {
        Components::TerrainSurfaceRulesEffect c{};
        CopyStoredComponent(c, world.GetComponent<Components::TerrainSurfaceRulesEffect>(entity));

        bool handled = false;
        if (!ApplyEffectBaseProperty(c, property, value, outError, handled)) return false;
        if (!handled && !ApplyRuleProperty(ctx, c, property, value, outError))
        {
            // A refused condition kind stays on its row as RefusedKind, so the Inspector can name it.
            world.AddComponentImmediate(entity, c);
            return false;
        }

        world.AddComponentImmediate(entity, c);
        return true;
    }

    bool AddDefault(ECS::World& world, ECS::EntityHandle entity, std::string* /*outError*/) const override
    {
        if (world.GetComponent<Components::TerrainSurfaceRulesEffect>(entity)) return true;
        // No rows: an empty rule list is the honest starting point, and the row
        // the author adds first is unconditional, so it is visible immediately.
        Components::TerrainSurfaceRulesEffect fx{};
        fx.StackOrder = NextEffectStackOrder(world, entity);
        world.AddComponentImmediate(entity, fx);
        return true;
    }

    bool Remove(ECS::World& world, ECS::EntityHandle entity) const override
    {
        world.RemoveComponentImmediate<Components::TerrainSurfaceRulesEffect>(entity);
        return true;
    }

private:
    // The rows of a new terrain of the default configuration before its first placement: the snow row
    // is placed in the nominal band, from the base to Height Scale (TerrainEntityProvisioning.cpp).
    static void SetNewTerrainRows(Components::TerrainSurfaceRulesEffect& c)
    {
        const Components::Terrain newTerrain{};
        const Components::TerrainSurfaceRulesEffect rows =
            TerrainECS::MakeDefaultTerrainSurfaceRules(0.0f, newTerrain.HeightScale);
        c.RuleCount = rows.RuleCount;
        std::memcpy(c.Rules, rows.Rules, sizeof(c.Rules));
    }

    // Overflow is a hard load error, not a clamp. A rule set that silently lost
    // its last rows would bake a terrain that looks nearly right, which is the
    // expensive way to find out; the message names the cap and the offender.
    static bool ApplyRuleProperty(const SceneReadContext& ctx, Components::TerrainSurfaceRulesEffect& c,
                                  std::string_view property, std::string_view value,
                                  std::string* outError)
    {
        // The whole authored key, for the unknown-field report: the peels below shorten `property`.
        const std::string_view key = property;
        if (property == "rulecount")
        {
            uint32 v = 0;
            if (!ParseInteger(value, v, outError)) return false;
            if (v > Components::kMaxTerrainSurfaceRules)
            {
                if (outError)
                    *outError = "TerrainSurfaceRulesEffect.ruleCount " + std::to_string(v)
                              + " exceeds the cap of "
                              + std::to_string(Components::kMaxTerrainSurfaceRules)
                              + "; split the rule set across a second rules modifier";
                return false;
            }
            c.RuleCount = v;
            return true;
        }
        if (property == "respectclaims")
            return ParseBool(value, c.RespectClaims, outError);
        if (property == "provisioneddefaults")
        {
            if (!ParseBool(value, c.ProvisionedDefaults, outError)) return false;
            // A saved file holds the mark and no row: a marked effect with no row takes a new terrain's rows.
            // A file saved with rows has its ruleCount line before the mark, so its rows load as they are.
            if (c.ProvisionedDefaults && c.RuleCount == 0)
                SetNewTerrainRows(c);
            return true;
        }

        uint32 ruleIndex = 0;
        if (!PeelIndexedSegment(property, "rule", ruleIndex))
            return ReportUnknownField(ctx, "TerrainSurfaceRulesEffect", key, outError);
        if (ruleIndex >= Components::kMaxTerrainSurfaceRules)
        {
            if (outError)
                *outError = "TerrainSurfaceRulesEffect rule index " + std::to_string(ruleIndex)
                          + " exceeds the cap of "
                          + std::to_string(Components::kMaxTerrainSurfaceRules) + " rules";
            return false;
        }
        Components::TerrainSurfaceRule& rule = c.Rules[ruleIndex];

        uint32 conditionIndex = 0;
        if (!PeelIndexedSegment(property, "condition", conditionIndex))
        {
            // Clamped, matching the sibling paint schemas: a slot past the
            // channel count is a bad value, not a bad file, and the bake clamps
            // it the same way.
            if (property == "material")
            {
                if (!ParseInteger(value, rule.MaterialSlot, outError)) return false;
                rule.MaterialSlot =
                    std::min(rule.MaterialSlot, Terrain::kMaxTerrainMaterialLayers - 1u);
                return true;
            }
            if (property == "strength")  return ParseFloat(value, rule.Strength, outError);
            if (property == "replace")   return ParseBool(value, rule.Replace, outError);
            if (property == "conditioncount")
            {
                uint32 v = 0;
                if (!ParseInteger(value, v, outError)) return false;
                if (v > Components::kMaxTerrainRuleConditions)
                {
                    if (outError)
                        *outError = "TerrainSurfaceRulesEffect rule " + std::to_string(ruleIndex)
                                  + " conditionCount " + std::to_string(v) + " exceeds the cap of "
                                  + std::to_string(Components::kMaxTerrainRuleConditions);
                    return false;
                }
                rule.ConditionCount = static_cast<uint8>(v);
                return true;
            }
            return ReportUnknownField(ctx, "TerrainSurfaceRulesEffect", key, outError);
        }
        if (conditionIndex >= Components::kMaxTerrainRuleConditions)
        {
            if (outError)
                *outError = "TerrainSurfaceRulesEffect rule " + std::to_string(ruleIndex)
                          + " condition index " + std::to_string(conditionIndex)
                          + " exceeds the cap of "
                          + std::to_string(Components::kMaxTerrainRuleConditions);
            return false;
        }
        Components::TerrainRuleCondition& cond = rule.Conditions[conditionIndex];

        if (property == "kind")
        {
            uint32 v = 0;
            if (!ParseInteger(value, v, outError)) return false;
            using Kind = Components::TerrainRuleConditionKind;
            const bool known = v == static_cast<uint32>(Kind::SlopeDegrees) ||
                               v == static_cast<uint32>(Kind::SlopeNormalized) ||
                               v == static_cast<uint32>(Kind::HeightMeters) ||
                               v == static_cast<uint32>(Kind::Noise) ||
                               v == static_cast<uint32>(Kind::LatitudeDegrees);
            if (!known)
            {
                cond.RefusedKind = static_cast<uint8>(std::min<uint32>(v, std::numeric_limits<uint8>::max()));
                if (outError)
                    *outError = RefusedRuleConditionKindMessage(ruleIndex, conditionIndex, v);
                return false;
            }
            cond.Kind = static_cast<Components::TerrainRuleConditionKind>(v);
            cond.RefusedKind = 0;
            return true;
        }
        if (property == "curve")
        {
            uint32 v = 0;
            if (!ParseInteger(value, v, outError)) return false;
            if (v > static_cast<uint32>(Components::TerrainRuleFalloffCurve::Smoothstep))
            {
                if (outError) *outError = "Unknown TerrainRuleFalloffCurve " + std::to_string(v);
                return false;
            }
            cond.FalloffCurve = static_cast<Components::TerrainRuleFalloffCurve>(v);
            return true;
        }
        if (property == "min")            return ParseFloat(value, cond.Min, outError);
        if (property == "max")            return ParseFloat(value, cond.Max, outError);
        if (property == "feather")        return ParseFloat(value, cond.Feather, outError);
        if (property == "noisefrequency") return ParseFloat(value, cond.NoiseFrequency, outError);
        if (property == "noiseseed")      return ParseInteger(value, cond.NoiseSeed, outError);

        return ReportUnknownField(ctx, "TerrainSurfaceRulesEffect", key, outError);
    }
};

GE_REGISTER_SCENE_SCHEMA(TerrainModifierVolumeSchema)
GE_REGISTER_SCENE_SCHEMA(TerrainFlattenEffectSchema)
GE_REGISTER_SCENE_SCHEMA(TerrainHeightOffsetEffectSchema)
GE_REGISTER_SCENE_SCHEMA(TerrainNoiseEffectSchema)
GE_REGISTER_SCENE_SCHEMA(TerrainStampEffectSchema)
GE_REGISTER_SCENE_SCHEMA(TerrainPaintLayerEffectSchema)
GE_REGISTER_SCENE_SCHEMA(TerrainSurfaceRulesEffectSchema)
GE_REGISTER_SCENE_SCHEMA(TerrainGroundClaimEffectSchema)
GE_REGISTER_SCENE_SCHEMA(TerrainGrassEffectSchema)
GE_REGISTER_SCENE_SCHEMA(TerrainColorEffectSchema)
GE_REGISTER_SCENE_SCHEMA(TerrainSculptZoneSchema)
GE_REGISTER_SCENE_SCHEMA(TerrainPaintZoneSchema)
GE_REGISTER_SCENE_SCHEMA(TerrainColorZoneSchema)

} // namespace

namespace
{
static void RegisterIfMissing(std::unique_ptr<ISceneComponentSchema> schema)
{
    if (SceneSchemaRegistry::HasRegistered(schema->GetComponentName()))
        return;
    SceneSchemaRegistry::Register(std::move(schema));
}
} // namespace

void EnsureTerrainSceneSchemasRegistered()
{
    static std::once_flag flag;
    std::call_once(flag, []() {
        RegisterIfMissing(std::make_unique<TerrainSchema>());
        RegisterIfMissing(std::make_unique<TerrainPlanetReliefSchema>());
        RegisterIfMissing(std::make_unique<TerrainModifierVolumeSchema>());
        RegisterIfMissing(std::make_unique<TerrainFlattenEffectSchema>());
        RegisterIfMissing(std::make_unique<TerrainHeightOffsetEffectSchema>());
        RegisterIfMissing(std::make_unique<TerrainNoiseEffectSchema>());
        RegisterIfMissing(std::make_unique<TerrainStampEffectSchema>());
        RegisterIfMissing(std::make_unique<TerrainPaintLayerEffectSchema>());
        RegisterIfMissing(std::make_unique<TerrainSurfaceRulesEffectSchema>());
        RegisterIfMissing(std::make_unique<TerrainGroundClaimEffectSchema>());
        RegisterIfMissing(std::make_unique<TerrainGrassEffectSchema>());
        RegisterIfMissing(std::make_unique<TerrainColorEffectSchema>());
        RegisterIfMissing(std::make_unique<TerrainSculptZoneSchema>());
        RegisterIfMissing(std::make_unique<TerrainPaintZoneSchema>());
        RegisterIfMissing(std::make_unique<TerrainColorZoneSchema>());
    });
}

std::string_view TerrainFileExtensionOfSceneField(std::string_view locator)
{
    if (LocatesSceneField(locator, kHeightLayerField))
        return ".gepage";
    const bool isZone = LocatesSceneField(locator, kSculptZoneFileField)
                        || LocatesSceneField(locator, kPaintZoneFileField)
                        || LocatesSceneField(locator, kColorZoneFileField);
    return isZone ? ".tzone" : std::string_view{};
}

std::string RefusedRuleConditionKindMessage(uint32 ruleIndex, uint32 conditionIndex, uint32 refusedKind)
{
    // Kind 3 measured height as a fraction of the terrain's range; no kind replaces it one to one.
    constexpr uint32 kRemovedHeightFractionKind = 3;
    const std::string where =
        "Rule " + std::to_string(ruleIndex + 1) + ", Condition " + std::to_string(conditionIndex + 1);
    if (refusedKind == kRemovedHeightFractionKind)
        return where + " measures height as a fraction of the range, which is not supported. Pick "
                       "Height (meters) under Measures and type the band in meters above the terrain's base.";
    return where + " has kind " + std::to_string(refusedKind)
         + ", which is not a condition kind. Pick a kind under Measures.";
}

} // namespace GameEngine::Scene

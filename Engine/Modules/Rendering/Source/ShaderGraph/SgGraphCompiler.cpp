#include "Rendering/ShaderGraph/SgGraphCompiler.h"

#include "Rendering/ShaderGraph/SgPropertyBinding.h"
#include "Rendering/ShaderGraph/SgPseudoNodes.h"
#include "Types/FlatMap.h"
#include "Types/FlatSet.h"

#include <algorithm>
#include <array>
#include <optional>
#include <sstream>

namespace GameEngine::ShaderGraph
{
namespace
{

// The sink node whose wired Position Offset Compile turns into ModifyVertex, and the define it adds for it.
constexpr const char* kVertexSinkType = "VertexOutput";
constexpr const char* kVertexOffsetPort = "PositionOffset";
constexpr const char* kVertexModifierDefine = "HAS_VERTEX_MODIFIER";

std::string PortKey(const std::string& nodeId, const std::string& portId)
{
    return nodeId + "." + portId;
}

const SgGraphNode* FindNode(const SgGraphDocument& doc, const std::string& id)
{
    for (const auto& n : doc.Nodes)
    {
        if (n.Id == id)
            return &n;
    }
    return nullptr;
}

const SgGraphEdge* FindEdgeTo(const SgGraphDocument& doc, const std::string& nodeId, const std::string& portId)
{
    for (const auto& e : doc.Edges)
    {
        if (e.TargetNodeId == nodeId && e.TargetPortId == portId)
            return &e;
    }
    return nullptr;
}

// The VertexOutput node whose Position Offset has an edge, or null. A node with nothing wired moves no vertex.
const SgGraphNode* FindWiredVertexSink(const SgGraphDocument& doc)
{
    for (const auto& node : doc.Nodes)
    {
        if (ResolveNodeTypeAlias(node.TypeId) == kVertexSinkType && FindEdgeTo(doc, node.Id, kVertexOffsetPort))
            return &node;
    }
    return nullptr;
}

const SgGraphEdge* FindEdgeFrom(const SgGraphDocument& doc, const std::string& nodeId, const std::string& portId)
{
    for (const auto& e : doc.Edges)
    {
        if (e.SourceNodeId == nodeId && e.SourcePortId == portId)
            return &e;
    }
    return nullptr;
}

/* Zero must match the port's width: a bare 0.0 spliced into a vector port is a
   GLSL type error the graph author never sees until SPIR-V compilation. */
std::string ZeroExpressionForType(const std::string& glslType)
{
    if (glslType == "vec2" || glslType == "vec3" || glslType == "vec4")
        return glslType + "(0.0)";
    if (glslType == "int")
        return "0";
    if (glslType == "uint")
        return "0u";
    if (glslType == "bool")
        return "false";
    return "0.0";
}

const SgGraphProperty* FindProperty(const SgGraphDocument& doc, const std::string& name)
{
    for (const auto& p : doc.Properties)
    {
        if (p.Name == name)
            return &p;
    }
    return nullptr;
}

bool IsPropertyName(const SgGraphDocument& doc, const std::string& name)
{
    return FindProperty(doc, name) != nullptr;
}

bool IsTextureName(const SgGraphDocument& doc, const std::string& name)
{
    for (const auto& t : doc.Textures)
    {
        if (t.Name == name)
            return true;
    }
    return false;
}

const SgNodeOverload* PickOverload(const SgNodeDefinition& def, const std::vector<std::string>& argTypes)
{
    const SgNodeOverload* best = nullptr;
    size_t bestScore = 0;
    for (const auto& overload : def.Overloads)
    {
        if (overload.Inputs.size() != argTypes.size())
            continue;
        size_t score = 0;
        bool ok = true;
        for (size_t i = 0; i < argTypes.size(); ++i)
        {
            if (!ArePortTypesCompatible(argTypes[i], overload.Inputs[i].GraphType))
            {
                ok = false;
                break;
            }
            if (argTypes[i] == overload.Inputs[i].GraphType)
                ++score;
        }
        if (ok && score >= bestScore)
        {
            bestScore = score;
            best = &overload;
        }
    }
    if (best)
        return best;
    return def.Overloads.empty() ? nullptr : &def.Overloads.front();
}

std::string SanitizeTemp(const std::string& nodeId)
{
    std::string out = "_";
    for (char c : nodeId)
        out.push_back((c == '-' || c == '.') ? '_' : c);
    return out;
}

// The material lane that a parameter slot names, spelled by its alias in Includes/material_param_lanes.glsl.
std::string ParameterLaneExpression(int slot)
{
    switch (slot)
    {
    case 0:
        return "Mat.uBaseColor";
    case 2:
        return "Mat.uParams2";
    case 3:
        return "Mat.uParams3";
    default:
        return "Mat.uParams0";
    }
}

std::string ParameterSlotExpression(const SgGraphNode& node, std::string_view typeId)
{
    int slot = 0;
    if (auto slotIt = node.PortDefaults.find("slot"); slotIt != node.PortDefaults.end())
    {
        try
        {
            slot = std::stoi(slotIt->second);
        }
        catch (...)
        {
            slot = 0;
        }
    }

    const std::string slotExpr = ParameterLaneExpression(slot);

    auto swizzleIt = node.PortDefaults.find("swizzle");
    const std::string swizzle =
        (swizzleIt != node.PortDefaults.end() && !swizzleIt->second.empty()) ? swizzleIt->second : "";

    if (typeId == "FloatParameter")
    {
        const char* comp = "x";
        if (auto compIt = node.PortDefaults.find("component"); compIt != node.PortDefaults.end() &&
            !compIt->second.empty())
        {
            comp = compIt->second.c_str();
        }
        return slotExpr + "." + comp;
    }
    if (typeId == "Vec2Parameter")
        return slotExpr + "." + (swizzle.empty() ? "xy" : swizzle);
    if (typeId == "Vec3Parameter" || typeId == "ColorParameter")
        return slotExpr + "." + (swizzle.empty() ? "xyz" : swizzle);
    if (typeId == "Vec4Parameter")
        return slotExpr + "." + (swizzle.empty() ? "xyzw" : swizzle);
    return slotExpr;
}

struct CompileContext
{
    const SgGraphDocument& doc;
    const SgNodeLibraryIndex& library;
    SgCompileResult& result;
    std::string* nodeBody = nullptr;
    FlatMap<std::string, std::string> portExprs;
    FlatSet<std::string> visited;
    std::vector<std::string> variantDefines;
    bool wiringNormalTs = false;
    // The property that an edge reads from each lane component (slot * 4 + component), shared by both stages.
    FlatMap<uint32_t, std::string>* PropertyLaneOwners = nullptr;
};

/* The vertex stage reads attributes and UBOs; the interpolated surface inputs
   (`sIn`) only exist in the fragment stage. A port with no vertex expression
   returns nullopt and the caller reports it. */
std::optional<std::string> GetEngineInputExpr(const std::string& port, bool vertexStage)
{
    if (vertexStage)
    {
        if (port == "Position")
            return "position";
        // Normal and Tangent are in the frame of the position: posed for a skinned mesh (adapter_vertex.glsl).
        if (port == "Normal")
            return "GE_VertexNormal()";
        if (port == "UV0")
            return "aUV0";
        if (port == "UV1")
            return "aUV1";
        if (port == "VertexColor")
            return "aColor";
        if (port == "Tangent")
            return "GE_VertexTangent()";
        // The vertex stage deforms at its endpoint's clock (instance_io.glsl), never the
        // per-view global, so the same ModifyVertex can run at a second endpoint.
        if (port == "Time")
            return "inst.deformationTimeSeconds";
        // The world eye, the frame of the fragment's WorldPosition: the relative eye plus the render
        // origin, added in fp32 as the adapter builds vPosWS (camera_relative.glsl).
        if (port == "CameraPosition")
            return "(GE_CameraEyeRel() + GE_RenderOriginWorld())";
        // From the vertex, before the graph's offset, to the eye, in the render origin's frame
        // (camera_relative.glsl): exact at any distance.
        if (port == "ViewVector")
            return "(GE_CameraEyeRel() - GE_RelFromSectorLocal((inst.modelMatrix * vec4(position, 1.0)).xyz, "
                   "inst.sector))";
        return std::nullopt;
    }
    if (port == "UV0")
        return "sIn.uv0";
    if (port == "UV1")
        return "sIn.uv1";
    if (port == "WorldPosition")
        return "sIn.positionWS";
    if (port == "WorldNormal")
        return "sIn.normalWS";
    if (port == "WorldTangent")
        return "sIn.tangentWS.xyz";
    if (port == "ViewDirection")
        return "sIn.viewDirWS";
    if (port == "ViewVector")
        return "sIn.viewVectorWS";
    if (port == "VertexColor")
        return "sIn.vertexColor";
    if (port == "ScreenUV")
        return "sIn.screenUV";
    if (port == "LinearDepth")
        return "sIn.linearDepth";
    if (port == "Time")
        return "Light.uTimeParams.x";
    // The world eye of the camera that the adapter shades for, in every lighting arm: the forward
    // adapter declares the camera block only outside the Forward+ lit arm.
    if (port == "CameraPosition")
        return "(sIn.positionWS + sIn.viewVectorWS)";
    if (port == "Position")
        return "position";
    return "0.0";
}

const SgNodeDefinition* FindDefinition(const SgNodeLibraryIndex& library, const std::string& typeId)
{
    const std::string resolved = ResolveNodeTypeAlias(typeId);
    if (const auto* pseudo = FindPseudoNode(library, resolved))
        return pseudo;
    const auto it = library.NodesByType.find(resolved);
    return it != library.NodesByType.end() ? &it->second : nullptr;
}

std::string ResolveSourceExpr(CompileContext& ctx, const SgGraphEdge& edge, const std::string& targetGlslType,
                              bool vertexStage);

std::string ResolveNodeOutput(CompileContext& ctx, const std::string& nodeId, const std::string& portId,
                              const std::string& targetGlslType, bool vertexStage);

// Records `propertyName` as the reader of each lane component that `selector` names. Returns the other
// property that already reads one of them, or null.
const std::string* ClaimPropertyLane(CompileContext& ctx, const SgPublicPropertyBinding& binding,
                                     const std::string& selector, const std::string& propertyName)
{
    constexpr std::string_view kComponents = "xyzw";
    for (const char component : selector)
    {
        const uint32_t key = static_cast<uint32_t>(binding.ParameterSlot) * 4u +
                             static_cast<uint32_t>(kComponents.find(component));
        std::string& owner = ctx.PropertyLaneOwners->GetOrInsert(key);
        if (owner.empty())
            owner = propertyName;
        else if (owner != propertyName)
            return &owner;
    }
    return nullptr;
}

/* An edge from a property reads the lane of the property's binding, the lane that a Parameter node of the
   property reads. The read has the width of the binding's component or swizzle; a float broadcasts onto a vector
   port, and every other width mismatch is a graph error. */
std::string ResolvePropertyRead(CompileContext& ctx, const SgGraphEdge& edge, const SgGraphProperty& property,
                                const std::string& targetGlslType)
{
    const std::string propertyType = GraphTypeToGlslType(property.Type);
    const std::optional<SgPublicPropertyBinding> binding = ResolvePublicPropertyBinding(property.Name, propertyType);
    const bool scalar = binding && !binding->FloatComponent.empty();
    std::string selector;
    if (binding)
        selector = scalar ? binding->FloatComponent : binding->VectorSwizzle;
    if (selector.empty())
    {
        ctx.result.Errors.push_back({"ShaderGraph: property '" + property.Name + "' (" + propertyType +
                                         ") has no material lane to read. Name a color uBaseColor or uRimColor, "
                                         "name a float uMetallic or uRoughness, or make the property a float or a vec2.",
                                     edge.TargetNodeId});
        return ZeroExpressionForType(targetGlslType);
    }

    const std::string read = ParameterLaneExpression(binding->ParameterSlot) + "." + selector;
    if (const std::string* sharer = ClaimPropertyLane(ctx, *binding, selector, property.Name))
    {
        ctx.result.Errors.push_back({"ShaderGraph: properties '" + *sharer + "' and '" + property.Name +
                                         "' both read material lane " + read +
                                         ", so one would show the value of the other. Edges can read one float "
                                         "property other than uMetallic and uRoughness, and no vec2 property beside "
                                         "it. Give the other value as a pin default or a constant node.",
                                     edge.TargetNodeId});
        return ZeroExpressionForType(targetGlslType);
    }
    const std::string readType = scalar ? "float" : "vec" + std::to_string(selector.size());
    if (readType == targetGlslType)
        return read;
    if (!ArePortTypesCompatible(GlslTypeToGraphType(readType), GlslTypeToGraphType(targetGlslType)))
    {
        ctx.result.Errors.push_back({"ShaderGraph: property '" + property.Name + "' reads a " + readType +
                                         ", which port '" + edge.TargetPortId + "' (" + targetGlslType +
                                         ") cannot take. Convert it with a node between them.",
                                     edge.TargetNodeId});
        return ZeroExpressionForType(targetGlslType);
    }
    return BroadcastScalarToVector(read, targetGlslType);
}

std::string ResolveSourceExpr(CompileContext& ctx, const SgGraphEdge& edge, const std::string& targetGlslType,
                              bool vertexStage)
{
    if (const SgGraphProperty* property = FindProperty(ctx.doc, edge.SourceNodeId))
        return ResolvePropertyRead(ctx, edge, *property, targetGlslType);
    if (IsTextureName(ctx.doc, edge.SourceNodeId))
        return edge.SourceNodeId;
    return ResolveNodeOutput(ctx, edge.SourceNodeId, edge.SourcePortId, targetGlslType, vertexStage);
}

void CompileNodeInstance(CompileContext& ctx, const SgGraphNode& node, bool vertexStage);

std::string ResolveNodeOutput(CompileContext& ctx, const std::string& nodeId, const std::string& portId,
                              const std::string& targetGlslType, bool vertexStage)
{
    const auto key = PortKey(nodeId, portId);
    const std::string* cached = ctx.portExprs.Find(key);
    if (!cached)
    {
        const SgGraphNode* graphNode = FindNode(ctx.doc, nodeId);
        if (!graphNode)
        {
            ctx.result.Errors.push_back({"ShaderGraph: unresolved node '" + nodeId + "'.", nodeId});
            return "0.0";
        }

        CompileNodeInstance(ctx, *graphNode, vertexStage);
        cached = ctx.portExprs.Find(key);
        if (!cached)
        {
            ctx.result.Errors.push_back(
                {"ShaderGraph: missing output port '" + portId + "' on node '" + nodeId + "'.", nodeId});
            return "0.0";
        }
    }

    // Width adaptation runs on every resolution, cached or not: the topo pre-pass
    // in Compile warms the cache for every live node, and a fan-out port resolves
    // against a different target width per consumer.
    std::string expr = *cached;
    const std::string targetGraph = GlslTypeToGraphType(targetGlslType);

    if (targetGlslType == "vec3" && expr.rfind("vec4(", 0) == 0)
        expr += ".rgb";
    else if (targetGraph == "float3" && expr.find("vec4") == 0)
        expr += ".rgb";
    if (targetGlslType == "float" && (expr.find("vec2") == 0 || expr.find("vec3") == 0 || expr.find("vec4") == 0))
    {
        ctx.result.Errors.push_back(
            {"ShaderGraph: vector->float requires explicit node at " + nodeId + "." + portId, nodeId});
    }
    if (targetGlslType != "float" && expr.find("vec") != 0 && targetGlslType.find("vec") == 0)
        expr = BroadcastScalarToVector(expr, targetGlslType);

    return expr;
}

std::string DefaultTextureNameForNode(std::string_view typeId)
{
    if (typeId == "SampleTextureArray")
        return "textureArrayMap";
    if (typeId == "SampleCubemap")
        return "cubemap";
    if (typeId == "SampleTexture2D" || typeId == "SampleTexture" || typeId == "SampleTexture2DLOD" ||
        typeId == "TriplanarTexture" || typeId == "TriplanarSample" || typeId == "CurveTexture")
        return "albedoMap";
    return {};
}

std::optional<std::string> FindNodePortDefault(const SgGraphNode& node, const SgPortMeta& port)
{
    auto defIt = node.PortDefaults.find(port.Name);
    if (defIt != node.PortDefaults.end() && !defIt->second.empty())
        return defIt->second;

    if (port.Name == "tex" || port.GraphType == "texture2d" || port.GraphType == "texture2d_array" ||
        port.GraphType == "texture_cube")
    {
        auto textureIt = node.PortDefaults.find("texture");
        if (textureIt != node.PortDefaults.end() && !textureIt->second.empty())
            return textureIt->second;
    }
    return std::nullopt;
}

std::string DefaultVertexPortExpression(const SgPortMeta& port)
{
    if (port.GlslType == "vec3" && port.Hint == "position")
        return "position";
    return {};
}

std::string GetInputForPort(CompileContext& ctx, const SgGraphNode& node, const SgPortMeta& port, bool vertexStage)
{
    if (const SgGraphEdge* edge = FindEdgeTo(ctx.doc, node.Id, port.Name))
        return ResolveSourceExpr(ctx, *edge, port.GlslType, vertexStage);

    if (const std::optional<std::string> portDefault = FindNodePortDefault(node, port))
    {
        if (const std::string formatted = FormatPortDefaultExpression(*portDefault, port.GlslType); !formatted.empty())
            return formatted;
    }

    if (port.Name == "tex")
    {
        if (const std::string defaultTexture = DefaultTextureNameForNode(node.TypeId); !defaultTexture.empty())
            return defaultTexture;
    }

    if (!port.DefaultExpression.empty())
        return port.DefaultExpression;

    if (vertexStage)
    {
        if (const std::string vertexDefault = DefaultVertexPortExpression(port); !vertexDefault.empty())
            return vertexDefault;
    }
    else
    {
        if (const std::string surfaceDefault = DefaultSurfacePortExpression(port); !surfaceDefault.empty())
            return surfaceDefault;
    }

    return ZeroExpressionForType(port.GlslType);
}

bool NormalInputUsesTangentSpace(const SgGraphDocument& doc, const SgGraphEdge& edge)
{
    if (IsPropertyName(doc, edge.SourceNodeId) || IsTextureName(doc, edge.SourceNodeId))
        return true;

    const SgGraphNode* src = FindNode(doc, edge.SourceNodeId);
    if (!src)
        return false;

    if (src->TypeId == "NormalVector")
        return false;

    const std::string typeId = ResolveNodeTypeAlias(src->TypeId);
    if (typeId == "EngineInput")
        return edge.SourcePortId != "WorldNormal";

    constexpr std::array<std::string_view, 6> kTangentSpaceNormalNodes = {
        "SampleNormal",
        "NormalBlend",
        "NormalStrength",
        "NormalUnpack",
        "NormalFromHeight",
        "BlendNormals",
    };
    if (std::find(kTangentSpaceNormalNodes.begin(), kTangentSpaceNormalNodes.end(), typeId) !=
        kTangentSpaceNormalNodes.end())
        return true;

    return false;
}

void CompileTriplanarTextureNode(CompileContext& ctx, const SgGraphNode& node, bool vertexStage)
{
    (void)vertexStage;
    const std::string prefix = SanitizeTemp(node.Id);

    SgPortMeta texPort;
    texPort.Name = "tex";
    texPort.GlslType = "sampler2D";
    texPort.GraphType = "texture2d";
    const std::string tex = GetInputForPort(ctx, node, texPort, false);

    auto editorInput = [&](const char* portName, const char* glslType, const char* fallback) -> std::string {
        SgPortMeta port;
        port.Name = portName;
        port.GlslType = glslType;
        port.GraphType = GlslTypeToGraphType(glslType);
        const std::string expr = GetInputForPort(ctx, node, port, false);
        return expr == "0.0" ? fallback : expr;
    };

    SgPortMeta positionPort;
    positionPort.Name = "position";
    positionPort.GlslType = "vec3";
    const bool positionGiven = FindEdgeTo(ctx.doc, node.Id, positionPort.Name) != nullptr ||
                               FindNodePortDefault(node, positionPort).has_value();
    const std::string position = positionGiven ? editorInput("position", "vec3", "sIn.positionWS") : std::string{};
    const std::string normal = editorInput("normal", "vec3", "normalize(sIn.normalWS)");
    const std::string sharpness = editorInput("sharpness", "float", "4.0");
    const std::string tiling = editorInput("scale", "float", "1.0");

    const std::string weightsVar = prefix + "_weights";
    const std::string rgbVar = prefix + "_rgb";
    std::ostringstream decl;
    decl << "vec3 " << weightsVar << " = SG_TriplanarWeights(" << normal << ", " << sharpness << ");\n";
    decl << "vec3 " << rgbVar << ";\n";
    // An unconnected position projects the position relative to the pass's render origin and adds that origin's
    // pattern coordinate, so the texture keeps its world pattern at any distance. A given position keeps its frame.
    if (positionGiven)
        decl << "SG_TriplanarSample(" << tex << ", " << position << ", " << weightsVar << ", " << tiling << ", "
             << rgbVar << ");\n";
    else
        decl << "SG_TriplanarSampleAnchored(" << tex << ", sIn.positionRelWS, GE_SurfaceOriginSector(), " << weightsVar
             << ", " << tiling << ", " << rgbVar << ");\n";
    if (ctx.nodeBody)
        *ctx.nodeBody += decl.str();

    ctx.portExprs.InsertOrAssign(PortKey(node.Id, "rgb"), rgbVar);
    ctx.portExprs.InsertOrAssign(PortKey(node.Id, "color"), "vec4(" + rgbVar + ", 1.0)");
}

void CompileNodeInstance(CompileContext& ctx, const SgGraphNode& node, bool vertexStage)
{
    if (!ctx.visited.Insert(node.Id))
    {
        ctx.result.Errors.push_back({"ShaderGraph: cyclic dependency at node '" + node.Id + "'.", node.Id});
        return;
    }

    if (node.TypeId == "TriplanarTexture")
    {
        CompileTriplanarTextureNode(ctx, node, vertexStage);
        return;
    }

    const std::string typeId = ResolveNodeTypeAlias(node.TypeId);

    if (typeId == "FloatParameter" || typeId == "Vec2Parameter" || typeId == "Vec3Parameter" ||
        typeId == "Vec4Parameter" || typeId == "ColorParameter")
    {
        ctx.portExprs.InsertOrAssign(PortKey(node.Id, "value"), ParameterSlotExpression(node, typeId));
        return;
    }

    if (typeId == "Billboard" && vertexStage)
    {
        SgPortMeta positionPort;
        positionPort.Name = "position";
        positionPort.GlslType = "vec3";
        positionPort.DefaultExpression = "position";
        const std::string pos = GetInputForPort(ctx, node, positionPort, vertexStage);
        // SG_Billboard returns the billboarded corner in local space. Subtract the incoming vertex position
        // rather than pos so wired custom inputs also yield a displacement for VertexOutput.PositionOffset.
        ctx.portExprs.InsertOrAssign(PortKey(node.Id, "out"), "vec3(SG_Billboard(" + pos + ", inst) - position)");
        return;
    }

    const SgNodeDefinition* def = FindDefinition(ctx.library, typeId);
    if (!def)
    {
        ctx.result.Errors.push_back({"ShaderGraph: unknown node type '" + node.TypeId + "'.", node.Id});
        return;
    }

    if (typeId == "EngineInput")
    {
        for (const auto& port : def->Overloads[0].Outputs)
        {
            if (const auto expr = GetEngineInputExpr(port.Name, vertexStage))
            {
                ctx.portExprs.InsertOrAssign(PortKey(node.Id, port.Name), *expr);
                continue;
            }
            /* Only report a port the vertex path actually reads: EngineInput
               declares every output, and most graphs wire one or two. */
            if (!FindEdgeFrom(ctx.doc, node.Id, port.Name))
                continue;
            ctx.result.Errors.push_back({"ShaderGraph: engine input '" + port.Name +
                                             "' is not available in the vertex stage (node '" +
                                             node.Id + "' feeds Vertex Pos).",
                                         node.Id});
            ctx.portExprs.InsertOrAssign(PortKey(node.Id, port.Name), ZeroExpressionForType(port.GlslType));
        }
        return;
    }

    if (typeId == "SurfaceOutput" || typeId == "VertexOutput" || typeId == "Group" || typeId == "Comment")
        return;

    if (def->Overloads.empty())
        return;

    std::vector<std::string> argTypes;
    std::vector<std::string> argExprs;
    const SgNodeOverload* overload = nullptr;

    for (const auto& candidate : def->Overloads)
    {
        std::vector<std::string> trialTypes;
        std::vector<std::string> trialExprs;
        trialTypes.reserve(candidate.Inputs.size());
        trialExprs.reserve(candidate.Inputs.size());
        for (const auto& input : candidate.Inputs)
        {
            trialTypes.push_back(input.GraphType);
            trialExprs.push_back(GetInputForPort(ctx, node, input, vertexStage));
        }
        if (PickOverload(*def, trialTypes) == &candidate)
        {
            overload = &candidate;
            argTypes = std::move(trialTypes);
            argExprs = std::move(trialExprs);
            break;
        }
    }

    if (!overload)
    {
        ctx.result.Errors.push_back({"ShaderGraph: no matching overload for node '" + node.TypeId + "'.", node.Id});
        return;
    }

    const std::string prefix = SanitizeTemp(node.Id);
    std::ostringstream decl;

    if (overload->Outputs.size() == 1 && overload->Outputs[0].Name == "result" &&
        overload->Outputs[0].GlslType != "void")
    {
        const std::string temp = prefix + "_result";
        decl << overload->Outputs[0].GlslType << " " << temp << " = " << overload->FunctionName << "(";
        for (size_t i = 0; i < argExprs.size(); ++i)
        {
            if (i > 0)
                decl << ", ";
            decl << argExprs[i];
        }
        decl << ");\n";
        if (ctx.nodeBody)
            *ctx.nodeBody += decl.str();
        ctx.portExprs.InsertOrAssign(PortKey(node.Id, "result"), temp);
        ctx.portExprs.InsertOrAssign(PortKey(node.Id, overload->Outputs[0].Name), temp);
        ctx.portExprs.InsertOrAssign(PortKey(node.Id, "value"), temp);
        ctx.portExprs.InsertOrAssign(PortKey(node.Id, "out"), temp);
        if (overload->Outputs[0].GlslType == "vec4")
            ctx.portExprs.InsertOrAssign(PortKey(node.Id, "color"), temp);
        return;
    }

    for (const auto& output : overload->Outputs)
    {
        if (output.GlslType == "void")
            continue;
        decl << output.GlslType << " " << prefix << "_" << output.Name << ";\n";
    }
    decl << overload->FunctionName << "(";
    for (size_t i = 0; i < argExprs.size(); ++i)
    {
        if (i > 0)
            decl << ", ";
        decl << argExprs[i];
    }
    for (const auto& output : overload->Outputs)
    {
        if (!output.Name.empty() && output.Name != "result")
        {
            decl << ", " << prefix << "_" << output.Name;
        }
    }
    decl << ");\n";
    if (ctx.nodeBody)
        *ctx.nodeBody += decl.str();

    for (const auto& output : overload->Outputs)
    {
        if (output.Name.empty())
            continue;
        ctx.portExprs.InsertOrAssign(PortKey(node.Id, output.Name), prefix + "_" + output.Name);
    }
}

void CollectUpstream(const SgGraphDocument& doc, const std::string& nodeId, FlatSet<std::string>& live)
{
    if (!live.Insert(nodeId))
        return;
    for (const auto& edge : doc.Edges)
    {
        if (edge.TargetNodeId != nodeId)
            continue;
        if (IsPropertyName(doc, edge.SourceNodeId) || IsTextureName(doc, edge.SourceNodeId))
            continue;
        CollectUpstream(doc, edge.SourceNodeId, live);
    }
}

// The live nodes in dependency order. Of the nodes that are ready, the one whose id sorts first as text
// comes first ("n10" before "n9"), so the emitted text depends on the graph only.
std::vector<std::string> TopoSort(const SgGraphDocument& doc, const FlatSet<std::string>& live)
{
    FlatMap<std::string, int> indegree;
    FlatMap<std::string, std::vector<std::string>> adj;
    for (const auto& id : live)
        indegree.InsertOrAssign(id, 0);

    for (const auto& edge : doc.Edges)
    {
        if (!live.Contains(edge.TargetNodeId) || !live.Contains(edge.SourceNodeId))
            continue;
        if (IsPropertyName(doc, edge.SourceNodeId) || IsTextureName(doc, edge.SourceNodeId))
            continue;
        adj.GetOrInsert(edge.SourceNodeId).push_back(edge.TargetNodeId);
        ++indegree.GetOrInsert(edge.TargetNodeId);
    }

    FlatSet<std::string> ready;
    for (const auto& [id, deg] : indegree)
    {
        if (deg == 0)
            ready.Insert(id);
    }

    std::vector<std::string> order;
    while (!ready.Empty())
    {
        const std::string nodeId = *ready.begin();
        ready.Erase(nodeId);
        order.push_back(nodeId);
        const std::vector<std::string>* targets = adj.Find(nodeId);
        if (!targets)
            continue;
        for (const auto& next : *targets)
        {
            if (--indegree.GetOrInsert(next) == 0)
                ready.Insert(next);
        }
    }
    return order;
}

// Writes the surface field that an edge into the sink port feeds. A port with no edge keeps the
// DefaultSurfaceOutput value: the interpolated normal for Normal.
void EmitSinkInput(CompileContext& ctx, const SgGraphNode& sink, std::ostringstream& surfaceFn, const char* port,
                   const char* field, const char* glslType)
{
    const SgGraphEdge* edge = FindEdgeTo(ctx.doc, sink.Id, port);
    if (!edge)
        return;

    std::string expr = ResolveSourceExpr(ctx, *edge, glslType, false);
    if (std::string_view(port) == "Normal")
    {
        if (NormalInputUsesTangentSpace(ctx.doc, *edge))
        {
            ctx.wiringNormalTs = true;
            ctx.variantDefines.push_back("HAS_TANGENT");
            expr = "normalize(sIn.TBN * " + expr + ")";
        }
        else
        {
            expr = "normalize(" + expr + ")";
        }
    }
    surfaceFn << "    o." << field << " = " << expr << ";\n";
}

} // namespace

SgCompileResult SgGraphCompiler::Compile(const SgGraphDocument& doc, const SgNodeLibraryIndex& library)
{
    SgCompileResult result;
    result.Properties = doc.Properties;
    result.Textures = doc.Textures;
    result.VariantDefines = doc.VariantDefines;

    const SgGraphNode* surfaceSink = nullptr;
    for (const auto& node : doc.Nodes)
    {
        if (ResolveNodeTypeAlias(node.TypeId) == "SurfaceOutput")
            surfaceSink = &node;
    }
    const SgGraphNode* vertexSink = FindWiredVertexSink(doc);

    if (!surfaceSink)
    {
        result.Errors.push_back({"ShaderGraph: missing SurfaceOutput node.", std::string{}});
        result.Success = false;
        return result;
    }

    FlatSet<std::string> surfaceLive;
    CollectUpstream(doc, surfaceSink->Id, surfaceLive);

    FlatSet<std::string> vertexLive;
    if (vertexSink)
        CollectUpstream(doc, vertexSink->Id, vertexLive);

    FlatMap<uint32_t, std::string> propertyLaneOwners;
    std::string surfaceNodeBody;
    CompileContext surfaceCtx{doc, library, result, &surfaceNodeBody, {}, {}, {}, false, &propertyLaneOwners};
    const auto surfaceOrder = TopoSort(doc, surfaceLive);
    for (const auto& nodeId : surfaceOrder)
    {
        if (const SgGraphNode* n = FindNode(doc, nodeId))
            CompileNodeInstance(surfaceCtx, *n, false);
    }

    std::ostringstream surfaceFn;
    surfaceFn << "#ifndef GE_STAGE_VERTEX\nSurfaceOutput EvaluateSurface(SurfaceInput sIn)\n{\n";
    surfaceFn << "    SurfaceOutput o = DefaultSurfaceOutput();\n";
    surfaceFn << surfaceNodeBody;

    EmitSinkInput(surfaceCtx, *surfaceSink, surfaceFn, "BaseColor", "baseColor", "vec3");
    EmitSinkInput(surfaceCtx, *surfaceSink, surfaceFn, "Metallic", "metallic", "float");
    EmitSinkInput(surfaceCtx, *surfaceSink, surfaceFn, "Roughness", "roughness", "float");
    EmitSinkInput(surfaceCtx, *surfaceSink, surfaceFn, "Normal", "normalWS", "vec3");
    EmitSinkInput(surfaceCtx, *surfaceSink, surfaceFn, "Emissive", "emissive", "vec3");
    EmitSinkInput(surfaceCtx, *surfaceSink, surfaceFn, "Opacity", "opacity", "float");
    EmitSinkInput(surfaceCtx, *surfaceSink, surfaceFn, "AmbientOcclusion", "ao", "float");

    surfaceFn << "    return o;\n}\n#endif // !GE_STAGE_VERTEX\n";
    result.Body = surfaceFn.str();

    if (vertexSink)
    {
        std::string vertexNodeBody;
        CompileContext vertexCtx{doc, library, result, &vertexNodeBody, {}, {}, {}, false, &propertyLaneOwners};
        vertexCtx.visited.Clear();
        const auto vertexOrder = TopoSort(doc, vertexLive);
        for (const auto& nodeId : vertexOrder)
        {
            if (const SgGraphNode* n = FindNode(doc, nodeId))
                CompileNodeInstance(vertexCtx, *n, true);
        }

        /* One generated file serves both stages: the composer binds it as the
           vertex modifier too, and the vertex adapter has no SurfaceInput. */
        std::ostringstream vertexFn;
        vertexFn << "\n#ifdef GE_STAGE_VERTEX\nvec3 ModifyVertex(vec3 position, InstanceData inst)\n{\n";
        vertexFn << vertexNodeBody;
        const SgGraphEdge* offsetEdge = FindEdgeTo(doc, vertexSink->Id, kVertexOffsetPort);
        vertexFn << "    return position + " << ResolveSourceExpr(vertexCtx, *offsetEdge, "vec3", true) << ";\n";
        vertexFn << "}\n#endif // GE_STAGE_VERTEX\n";
        result.Body += vertexFn.str();
        result.VariantDefines.push_back(kVertexModifierDefine);
    }

    result.VariantDefines.insert(result.VariantDefines.end(), surfaceCtx.variantDefines.begin(),
                                 surfaceCtx.variantDefines.end());
    result.Success = result.Errors.empty();
    return result;
}

bool SgGraphCompiler::EmitsVertexModifier(const SgGraphDocument& doc)
{
    return FindWiredVertexSink(doc) != nullptr ||
           std::find(doc.VariantDefines.begin(), doc.VariantDefines.end(), kVertexModifierDefine) != doc.VariantDefines.end();
}

} // namespace GameEngine::ShaderGraph

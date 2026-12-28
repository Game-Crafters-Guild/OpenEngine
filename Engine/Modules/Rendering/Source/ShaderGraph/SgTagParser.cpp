#include "Rendering/ShaderGraph/SgTagParser.h"

#include "Rendering/ShaderGraph/SgGlslSignatureReader.h"
#include "Types/PathUtils.h"

#include "FileSystem/SharedFileRead.h"
#include "Types/StringUtils.h"

#include <ranges>
#include <sstream>
#include <string_view>

namespace GameEngine::ShaderGraph
{
namespace
{

std::string StripCommentBody(std::string_view line)
{
    std::string_view s = line;
    if (s.starts_with("//"))
        s.remove_prefix(2);
    if (!s.empty() && s[0] == ' ')
        s.remove_prefix(1);
    return std::string(TrimWhitespaceView(s));
}

std::string Unquote(std::string_view v)
{
    std::string out(TrimWhitespaceView(v));
    if (out.size() >= 2 &&
        ((out.front() == '"' && out.back() == '"') || (out.front() == '\'' && out.back() == '\'')))
        return out.substr(1, out.size() - 2);
    return out;
}

bool IsAttributeNameChar(char c)
{
    return IsAsciiAlphanumeric(c) || c == '_';
}

bool TryParseInt(const std::string& text, int& out)
{
    if (text.empty())
        return false;
    try
    {
        size_t consumed = 0;
        const int value = std::stoi(text, &consumed);
        if (consumed == 0)
            return false;
        out = value;
        return true;
    }
    catch (...)
    {
        return false;
    }
}

bool TryParseFloat(const std::string& text, float& out)
{
    if (text.empty())
        return false;
    try
    {
        size_t consumed = 0;
        const float value = std::stof(text, &consumed);
        if (consumed == 0)
            return false;
        out = value;
        return true;
    }
    catch (...)
    {
        return false;
    }
}

size_t FindNextAttributeKeyStart(const std::string& s, size_t searchFrom)
{
    for (size_t i = searchFrom; i < s.size(); ++i)
    {
        if (s[i] != ' ' && s[i] != '\t')
            continue;

        size_t j = i + 1;
        while (j < s.size() && (s[j] == ' ' || s[j] == '\t'))
            ++j;
        if (j >= s.size())
            return s.size();

        size_t k = j;
        while (k < s.size() && IsAttributeNameChar(s[k]))
            ++k;
        // A key needs at least one identifier character: a bare '=' inside a
        // value ("1.0 == 203") must not start a phantom key.
        if (k > j && k < s.size() && s[k] == '=')
            return i;
    }
    return s.size();
}

void ParseKeyValuePairs(const std::string& rest, std::vector<std::pair<std::string, std::string>>& out,
                        std::vector<std::string>& positional)
{
    size_t i = 0;
    while (i < rest.size())
    {
        while (i < rest.size() && std::isspace(static_cast<unsigned char>(rest[i])))
            ++i;
        if (i >= rest.size())
            break;

        const size_t start = i;
        if (rest[start] == '"' || rest[start] == '\'')
        {
            // A quoted positional argument ("Pulse Speed") is one token, spaces
            // included; the quotes stay on so a consumer can tell it from a bare word.
            const size_t close = rest.find(rest[start], start + 1);
            const size_t end = close == std::string::npos ? rest.size() : close + 1;
            positional.push_back(rest.substr(start, end - start));
            i = end;
            continue;
        }
        const size_t eq = rest.find('=', start);
        size_t tokenEnd = start;
        while (tokenEnd < rest.size() && !std::isspace(static_cast<unsigned char>(rest[tokenEnd])))
            ++tokenEnd;

        if (eq != std::string::npos && eq < tokenEnd)
        {
            const std::string key = rest.substr(start, eq - start);
            // A quoted value is exactly the quoted span, whatever it contains
            // (tooltip="1.0 == 203 nits" must not scan for the next key inside).
            // The quotes stay on, as with a quoted positional, so a consumer can
            // tell verbatim text from a bare value it may post-process.
            size_t valueEnd;
            if (eq + 1 < rest.size() && (rest[eq + 1] == '"' || rest[eq + 1] == '\''))
            {
                const size_t close = rest.find(rest[eq + 1], eq + 2);
                valueEnd = close == std::string::npos ? rest.size() : close + 1;
            }
            else
            {
                valueEnd = FindNextAttributeKeyStart(rest, eq + 1);
            }
            const std::string value = TrimWhitespace(rest.substr(eq + 1, valueEnd - (eq + 1)));
            out.emplace_back(key, value);
            i = valueEnd;
            continue;
        }

        positional.push_back(rest.substr(start, tokenEnd - start));
        i = tokenEnd;
    }
}

std::pair<std::string, std::string> SplitEdgeEndpoint(const std::string& endpoint)
{
    const auto dot = endpoint.rfind('.');
    if (dot == std::string::npos)
        return {TrimWhitespace(endpoint), ""};
    return {TrimWhitespace(endpoint.substr(0, dot)), TrimWhitespace(endpoint.substr(dot + 1))};
}

} // namespace

std::vector<std::pair<std::string, std::string>> ParseTagAttributes(const std::string& line)
{
    std::vector<std::pair<std::string, std::string>> attrs;
    const std::string body = StripCommentBody(line);
    if (!body.starts_with("@"))
        return attrs;

    constexpr std::string_view kSgNodeTag = "@sgnode";
    if (body.starts_with(kSgNodeTag) &&
        (body.size() == kSgNodeTag.size() ||
         std::isspace(static_cast<unsigned char>(body[kSgNodeTag.size()]))))
    {
        attrs.emplace_back("kind", "sgnode");
        attrs.emplace_back("arg0", TrimWhitespace(body.substr(kSgNodeTag.size())));
        return attrs;
    }

    std::string rest = body;
    if (rest.starts_with("@sg-"))
        rest = rest.substr(4);
    else if (rest.starts_with("@"))
        rest = rest.substr(1);

    const auto space = rest.find(' ');
    if (space == std::string::npos)
    {
        attrs.emplace_back("kind", rest);
        return attrs;
    }

    attrs.emplace_back("kind", rest.substr(0, space));
    std::vector<std::string> positional;
    ParseKeyValuePairs(rest.substr(space + 1), attrs, positional);
    for (size_t i = 0; i < positional.size(); ++i)
        attrs.emplace_back("arg" + std::to_string(i), positional[i]);
    return attrs;
}

std::optional<std::string> FindTagAttribute(const std::vector<std::pair<std::string, std::string>>& attrs,
                                            const std::string& key)
{
    for (const auto& [k, v] : attrs)
    {
        if (k == key)
            return v;
    }
    return std::nullopt;
}

namespace
{

// Single-value tags are written positionally (`@sg-lighting Unlit`), so the value
// arrives as arg0 rather than under the tag's own name. Accept the `key=value`
// spelling too, since the grammar allows it everywhere else.
std::optional<std::string> FindTagValue(const std::vector<std::pair<std::string, std::string>>& attrs,
                                        const std::string& key)
{
    if (auto named = FindTagAttribute(attrs, key))
        return named;
    return FindTagAttribute(attrs, "arg0");
}

SgShaderStage ParseHelperNodeStage(std::string_view stageText)
{
    if (stageText == "vertex")
        return SgShaderStage::Vertex;
    if (stageText == "fragment")
        return SgShaderStage::Fragment;
    return SgShaderStage::Any;
}

// Reads @keywords from either `keywords=...` or space-separated positional tokens (`arg0`, `arg1`, ...).
std::string FindKeywordsValue(const std::vector<std::pair<std::string, std::string>>& attrs)
{
    if (const std::optional<std::string> named = FindTagAttribute(attrs, "keywords"))
        return Unquote(*named);

    std::vector<std::string> tokens;
    for (std::size_t index = 0;; ++index)
    {
        const std::optional<std::string> token = FindTagAttribute(attrs, "arg" + std::to_string(index));
        if (!token)
            break;
        tokens.push_back(Unquote(*token));
    }
    return Join(tokens, " ");
}

struct ParsedPortTag
{
    std::string Name;
    std::string DisplayName;
    std::string DefaultRaw;
    std::string RangeMin;
    std::string RangeMax;
    std::string Hint;
    bool Hidden = false;
};

bool IsQuotedToken(std::string_view token)
{
    return token.size() >= 2 &&
           ((token.front() == '"' && token.back() == '"') ||
            (token.front() == '\'' && token.back() == '\''));
}

// A bare key=value runs to the next key=, so a trailing `hidden` flag word rides along at the end.
std::string PeelTrailingHiddenFlag(std::string_view rawValue, bool& outHidden)
{
    const std::string_view trimmed = TrimWhitespaceView(rawValue);
    if (IsQuotedToken(trimmed))
        return Unquote(trimmed);

    std::string_view value = trimmed;
    for (;;)
    {
        const std::size_t space = value.find_last_of(" \t");
        if (space == std::string_view::npos)
            break;
        const std::string_view tail = TrimWhitespaceView(value.substr(space + 1));
        if (tail != "hidden")
            break;
        outHidden = true;
        value = TrimWhitespaceView(value.substr(0, space));
    }
    return std::string(value);
}

std::optional<ParsedPortTag> ParsePortTag(const std::vector<std::pair<std::string, std::string>>& attrs)
{
    const std::optional<std::string> name = FindTagAttribute(attrs, "arg0");
    if (!name || name->empty())
        return std::nullopt;

    ParsedPortTag tag;
    tag.Name = Unquote(*name);
    if (tag.Name.empty())
        return std::nullopt;

    for (std::size_t index = 1;; ++index)
    {
        const std::optional<std::string> positional = FindTagAttribute(attrs, "arg" + std::to_string(index));
        if (!positional)
            break;
        if (!IsQuotedToken(*positional) && *positional == "hidden")
            tag.Hidden = true;
        else if (tag.DisplayName.empty())
            tag.DisplayName = Unquote(*positional);
    }

    for (const auto& [key, rawValue] : attrs)
    {
        if (key == "kind" || key.starts_with("arg"))
            continue;
        const std::string value = PeelTrailingHiddenFlag(rawValue, tag.Hidden);
        if (key == "default")
            tag.DefaultRaw = value;
        else if (key == "hint")
            tag.Hint = value;
        else if (key == "range")
        {
            const std::size_t comma = value.find(',');
            if (comma != std::string::npos && value.find(',', comma + 1) == std::string::npos)
            {
                const std::string rangeMin = TrimWhitespace(value.substr(0, comma));
                const std::string rangeMax = TrimWhitespace(value.substr(comma + 1));
                if (!rangeMin.empty() && !rangeMax.empty())
                {
                    tag.RangeMin = rangeMin;
                    tag.RangeMax = rangeMax;
                }
            }
        }
        else if (key == "hidden")
            tag.Hidden = EqualsIgnoreCase(value, "true") || value == "1" || EqualsIgnoreCase(value, "yes");
    }

    return tag;
}

const ParsedPortTag* FindLastPortTag(const std::vector<ParsedPortTag>& tags, std::string_view name)
{
    for (auto it = tags.rbegin(); it != tags.rend(); ++it)
    {
        if (it->Name == name)
            return &(*it);
    }
    return nullptr;
}

void ApplyPortTagsToOverload(SgNodeOverload& overload, const std::vector<ParsedPortTag>& paramTags,
                             const std::vector<ParsedPortTag>& outTags)
{
    for (SgPortMeta& input : overload.Inputs)
    {
        const ParsedPortTag* tag = FindLastPortTag(paramTags, input.Name);
        if (!tag)
            continue;
        if (!tag->DisplayName.empty())
            input.DisplayName = tag->DisplayName;
        if (!tag->DefaultRaw.empty())
            input.DefaultExpression = FormatPortDefaultExpression(tag->DefaultRaw, input.GlslType);
        if (!tag->RangeMin.empty() && !tag->RangeMax.empty())
        {
            input.RangeMin = tag->RangeMin;
            input.RangeMax = tag->RangeMax;
        }
        if (!tag->Hint.empty())
            input.Hint = tag->Hint;
        if (tag->Hidden)
            input.Hidden = true;
    }

    for (SgPortMeta& output : overload.Outputs)
    {
        const ParsedPortTag* tag = FindLastPortTag(outTags, output.Name);
        if (!tag && overload.Outputs.size() == 1 && output.Name == "result" && outTags.size() == 1)
            tag = &outTags.front();
        if (!tag)
            continue;
        if (!tag->DisplayName.empty())
            output.DisplayName = tag->DisplayName;
        if (!tag->Hint.empty())
            output.Hint = tag->Hint;
        if (tag->Hidden)
            output.Hidden = true;
    }
}

} // namespace

bool IsShaderGraphSource(const std::string& source)
{
    // A graph's tag block starts within the first lines of the file.
    constexpr std::size_t kSearchedLineCount = 64;
    const std::vector<std::string_view> lines = Split(source, '\n');
    for (const std::string_view line : lines | std::views::take(kSearchedLineCount))
    {
        const std::string_view trimmed = TrimWhitespaceView(line);
        if (trimmed.empty())
            continue;

        const bool isComment = trimmed.starts_with("//");
        if (!isComment)
            break;

        const std::string body = StripCommentBody(line);
        if (body.starts_with("@sg-graph"))
            return true;
    }
    return false;
}

SgParsedFile ParseShaderGraphSource(const std::string& source)
{
    SgParsedFile parsed;
    parsed.IsGraphFile = IsShaderGraphSource(source);

    std::istringstream iss(source);
    std::string line;
    std::ostringstream tagBlock;
    std::ostringstream body;
    bool inTagBlock = true;

    while (std::getline(iss, line))
    {
        // A CRLF line end becomes LF, as a text-mode read on Windows gives it: every reader sees one form.
        if (!line.empty() && line.back() == '\r')
            line.pop_back();
        const std::string_view trimmed = TrimWhitespaceView(line);
        const bool isComment = trimmed.starts_with("//");

        if (inTagBlock)
        {
            if (trimmed.empty() || isComment)
            {
                tagBlock << line << '\n';
                continue;
            }

            inTagBlock = false;
        }

        body << line << '\n';
    }

    parsed.TagBlock = tagBlock.str();
    parsed.Body = body.str();
    return parsed;
}

SgParsedFile ParseShaderGraphFile(const std::filesystem::path& path)
{
    // Through the shared reader: a node file that only the game's packed file holds is read from it.
    std::string source;
    if (!ReadFileTextShared(path, source))
        return {};
    return ParseShaderGraphSource(source);
}

SgGraphDocument ParseGraphDocumentFromTags(const std::string& tagBlock)
{
    SgGraphDocument doc;
    for (const std::string_view field : Split(tagBlock, '\n'))
    {
        const std::string line(field);
        auto attrs = ParseTagAttributes(line);
        if (attrs.empty())
            continue;
        // Graph tags treat a quoted value and a bare one alike; strip quotes once
        // so number parsing and pin defaults see the content.
        for (auto& [k, v] : attrs)
        {
            if (!k.starts_with("arg"))
                v = Unquote(v);
        }
        const std::string& kind = attrs[0].first == "kind" ? attrs[0].second : attrs[0].first;

        if (kind == "graph")
        {
            if (auto arg0 = FindTagAttribute(attrs, "arg0"))
                doc.GraphName = *arg0;
            for (const auto& [k, v] : attrs)
            {
                if (k == "version")
                {
                    int parsed = doc.Version;
                    if (TryParseInt(v, parsed))
                        doc.Version = parsed;
                }
            }
        }
        else if (kind == "version")
        {
            if (auto arg0 = FindTagAttribute(attrs, "arg0"))
            {
                int parsed = doc.Version;
                if (TryParseInt(*arg0, parsed))
                    doc.Version = parsed;
            }
        }
        else if (kind == "stage")
        {
            const auto stage = FindTagValue(attrs, "stage").value_or("surface");
            if (stage == "vertex")
                doc.Stage = SgGraphStage::Vertex;
            else if (stage == "both")
                doc.Stage = SgGraphStage::Both;
            else
                doc.Stage = SgGraphStage::Surface;
        }
        else if (kind == "lighting")
        {
            doc.LightingModel = FindTagValue(attrs, "lighting").value_or("StandardPBR");
        }
        else if (kind == "variant")
        {
            if (auto v = FindTagValue(attrs, "variant"))
                doc.VariantDefines.push_back(*v);
        }
        else if (kind == "materialized")
        {
            doc.Materialized = true;
        }
        else if (kind == "property")
        {
            SgGraphProperty prop;
            if (auto name = FindTagAttribute(attrs, "arg0"))
                prop.Name = *name;
            if (auto ty = FindTagAttribute(attrs, "arg1"))
                prop.Type = *ty;
            if (auto d = FindTagAttribute(attrs, "default"))
                prop.DefaultValue = *d;
            if (auto r = FindTagAttribute(attrs, "range"))
            {
                const auto comma = r->find(',');
                if (comma != std::string::npos)
                {
                    prop.RangeMin = r->substr(0, comma);
                    prop.RangeMax = r->substr(comma + 1);
                }
            }
            if (auto h = FindTagAttribute(attrs, "hint"))
                prop.Hint = *h;
            if (auto pub = FindTagAttribute(attrs, "public"))
                prop.IsPublic = EqualsIgnoreCase(*pub, "true") || *pub == "1" || EqualsIgnoreCase(*pub, "yes");
            if (!prop.Name.empty())
                doc.Properties.push_back(std::move(prop));
        }
        else if (kind == "texture")
        {
            SgGraphTexture tex;
            if (auto name = FindTagAttribute(attrs, "arg0"))
                tex.Name = *name;
            if (auto guid = FindTagAttribute(attrs, "arg1"))
                tex.Guid = Unquote(*guid);
            if (auto h = FindTagAttribute(attrs, "hint"))
                tex.Hint = *h;
            if (!tex.Name.empty())
                doc.Textures.push_back(std::move(tex));
        }
        else if (kind == "node")
        {
            SgGraphNode node;
            if (auto id = FindTagAttribute(attrs, "arg0"))
                node.Id = *id;
            if (auto ty = FindTagAttribute(attrs, "type"))
                node.TypeId = *ty;
            if (auto pos = FindTagAttribute(attrs, "pos"))
            {
                const auto open = pos->find('(');
                const auto comma = pos->find(',', open == std::string::npos ? 0 : open);
                const auto close = pos->find(')', comma == std::string::npos ? 0 : comma);
                if (open != std::string::npos && comma != std::string::npos)
                {
                    float px = node.PositionX;
                    float py = node.PositionY;
                    if (TryParseFloat(pos->substr(open + 1, comma - open - 1), px))
                        node.PositionX = px;
                    if (TryParseFloat(pos->substr(comma + 1, close - comma - 1), py))
                        node.PositionY = py;
                }
            }
            for (const auto& [k, v] : attrs)
            {
                if (k == "kind" || k == "arg0" || k == "type" || k == "pos" || k.starts_with("arg"))
                    continue;
                node.PortDefaults[k] = v;
            }
            if (!node.Id.empty() && !node.TypeId.empty())
                doc.Nodes.push_back(std::move(node));
        }
        else if (kind == "edge")
        {
            std::string edgeText;
            const std::string body = StripCommentBody(line);
            const auto edgePos = body.find("edge");
            if (edgePos != std::string::npos)
                edgeText = body.substr(edgePos + 4);
            if (edgeText.empty())
                edgeText = FindTagAttribute(attrs, "arg0").value_or("");
            const auto arrow = edgeText.find("->");
            if (arrow == std::string::npos)
                continue;
            SgGraphEdge edge;
            const auto [srcNode, srcPort] = SplitEdgeEndpoint(edgeText.substr(0, arrow));
            const auto [dstNode, dstPort] = SplitEdgeEndpoint(edgeText.substr(arrow + 2));
            edge.SourceNodeId = srcNode;
            edge.SourcePortId = srcPort;
            edge.TargetNodeId = dstNode;
            edge.TargetPortId = dstPort;
            doc.Edges.push_back(std::move(edge));
        }
        else if (kind == "viewport")
        {
            if (auto v = FindTagAttribute(attrs, "panX"))
            {
                float parsed = doc.ViewportPanX;
                if (TryParseFloat(*v, parsed))
                    doc.ViewportPanX = parsed;
            }
            if (auto v = FindTagAttribute(attrs, "panY"))
            {
                float parsed = doc.ViewportPanY;
                if (TryParseFloat(*v, parsed))
                    doc.ViewportPanY = parsed;
            }
            if (auto v = FindTagAttribute(attrs, "zoom"))
            {
                float parsed = doc.ViewportZoom;
                if (TryParseFloat(*v, parsed))
                    doc.ViewportZoom = parsed;
            }
        }
        else
        {
            doc.UnknownTags.push_back(TrimWhitespace(line));
        }
    }
    return doc;
}

std::string SerializeGraphDocumentTags(const SgGraphDocument& doc)
{
    std::ostringstream oss;
    oss << "// Auto-generated. The @sg-* tag block is authoritative.\n";
    oss << "// The body below is regenerated by the graph editor on save.\n//\n";
    oss << "// @sg-graph     " << doc.GraphName << "\n";
    oss << "// @sg-version   " << doc.Version << "\n";
    const char* stageStr = doc.Stage == SgGraphStage::Both   ? "both"
                           : doc.Stage == SgGraphStage::Vertex ? "vertex"
                                                               : "surface";
    oss << "// @sg-stage     " << stageStr << "\n";
    if (!doc.LightingModel.empty())
        oss << "// @sg-lighting  " << doc.LightingModel << "\n";
    if (doc.Materialized)
        oss << "// @sg-materialized true\n";
    for (const auto& def : doc.VariantDefines)
        oss << "// @sg-variant   " << def << "\n";
    for (const auto& prop : doc.Properties)
    {
        oss << "// @sg-property  " << prop.Name << " " << prop.Type;
        if (!prop.DefaultValue.empty())
            oss << " default=" << prop.DefaultValue;
        if (!prop.RangeMin.empty() && !prop.RangeMax.empty())
            oss << " range=" << prop.RangeMin << "," << prop.RangeMax;
        if (!prop.Hint.empty())
            oss << " hint=" << prop.Hint;
        if (prop.IsPublic)
            oss << " public=true";
        oss << "\n";
    }
    for (const auto& tex : doc.Textures)
    {
        oss << "// @sg-texture   " << tex.Name << " \"" << tex.Guid << "\"";
        if (!tex.Hint.empty())
            oss << " hint=" << tex.Hint;
        oss << "\n";
    }
    if (doc.ViewportPanX != 0.f || doc.ViewportPanY != 0.f || doc.ViewportZoom != 1.f)
        oss << "// @sg-viewport  panX=" << doc.ViewportPanX << " panY=" << doc.ViewportPanY
            << " zoom=" << doc.ViewportZoom << "\n";
    for (const std::string& tag : doc.UnknownTags)
        oss << tag << "\n";
    oss << "//\n";
    for (const auto& node : doc.Nodes)
    {
        oss << "// @sg-node      " << node.Id << " type=" << node.TypeId << " pos=(" << node.PositionX
            << "," << node.PositionY << ")";
        for (const auto& [port, value] : node.PortDefaults)
            oss << " " << port << "=" << value;
        oss << "\n";
    }
    for (const auto& edge : doc.Edges)
    {
        oss << "// @sg-edge      " << edge.SourceNodeId << "." << edge.SourcePortId << " -> "
            << edge.TargetNodeId << "." << edge.TargetPortId << "\n";
    }
    return oss.str();
}

SgNodeDefinition ParseHelperNodeFromSource(const std::filesystem::path& path,
                                            const std::string& source,
                                            const std::string& typeId,
                                            const std::vector<std::pair<std::string, std::string>>& fileTags)
{
    SgNodeDefinition def;
    def.TypeId = typeId;
    def.SourceFile = PathToNativeUtf8(path);

    bool inFileHeader = true;
    bool inTargetNodeBlock = false;
    std::string fileCategory;
    SgShaderStage nodeStage = SgShaderStage::Any;
    std::vector<ParsedPortTag> paramTags;
    std::vector<ParsedPortTag> outTags;

    for (const std::string_view line : Split(source, '\n'))
    {
        const std::string_view trimmed = TrimWhitespaceView(line);
        if (trimmed.empty())
        {
            if (inTargetNodeBlock)
                break;
            continue;
        }
        if (!trimmed.starts_with("//"))
        {
            inFileHeader = false;
            if (inTargetNodeBlock)
                break;
            continue;
        }

        const auto attrs = ParseTagAttributes(std::string(line));
        if (attrs.empty())
            continue;
        const std::string kind = attrs[0].first == "kind" ? attrs[0].second : "";
        if (kind == "sgnode")
        {
            inFileHeader = false;
            const bool matchesTarget = !typeId.empty() && FindTagValue(attrs, "sgnode").value_or("") == typeId;
            if (inTargetNodeBlock && !matchesTarget)
                break;
            inTargetNodeBlock = matchesTarget;
            continue;
        }
        if (inFileHeader && kind == "category")
        {
            if (fileCategory.empty())
                fileCategory = Unquote(FindTagValue(attrs, "category").value_or(""));
            continue;
        }
        if (!inTargetNodeBlock)
            continue;

        if (kind == "stage")
            nodeStage = ParseHelperNodeStage(Unquote(FindTagValue(attrs, "stage").value_or("")));
        else if (kind == "display")
            def.DisplayName = Unquote(FindTagValue(attrs, "display").value_or(""));
        else if (kind == "category")
            def.Category = Unquote(FindTagValue(attrs, "category").value_or(""));
        else if (kind == "tooltip")
            def.Tooltip = Unquote(FindTagValue(attrs, "tooltip").value_or(""));
        else if (kind == "keywords")
            def.Keywords = FindKeywordsValue(attrs);
        else if (kind == "deprecated")
            def.DeprecatedReason = Unquote(FindTagValue(attrs, "deprecated").value_or(""));
        else if (kind == "param")
        {
            if (std::optional<ParsedPortTag> tag = ParsePortTag(attrs))
                paramTags.push_back(std::move(*tag));
        }
        else if (kind == "out")
        {
            if (std::optional<ParsedPortTag> tag = ParsePortTag(attrs))
                outTags.push_back(std::move(*tag));
        }
    }

    if (def.Category.empty())
    {
        for (const auto& [tagKey, tagValue] : fileTags)
        {
            if (tagKey == "category")
            {
                def.Category = Unquote(tagValue);
                break;
            }
        }
    }

    if (def.Category.empty() && !fileCategory.empty())
        def.Category = std::move(fileCategory);

    if (def.DisplayName.empty() && !def.TypeId.empty())
        def.DisplayName = def.TypeId;

    std::vector<SgNodeOverload> overloads = ReadTaggedFunctionOverloads(source, "SG_" + def.TypeId);
    for (SgNodeOverload& overload : overloads)
    {
        if (overload.FunctionName.empty())
            continue;
        overload.Stage = nodeStage;
        ApplyPortTagsToOverload(overload, paramTags, outTags);
        def.Overloads.push_back(std::move(overload));
    }
    return def;
}

} // namespace GameEngine::ShaderGraph

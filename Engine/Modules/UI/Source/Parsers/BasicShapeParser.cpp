#include "CSSParserDetail.h"

#include "Types/ParseNumber.h"
#include "Types/StringUtils.h"

#include <string>
#include <vector>

namespace GameEngine::UIParsing::CSSDetail
{

namespace
{

// The words of `text` split at whitespace and at top-level commas; a comma is its own word.
std::vector<std::string> SplitShapeWords(std::string_view text)
{
    // The CSS whitespace characters (css-syntax-3, section 4.2), with the vertical tab that isspace also takes.
    constexpr std::string_view kCssWhitespace = " \t\n\v\f\r";
    std::vector<std::string> words;
    const std::vector<std::string_view> fields = Split(text, ',');
    for (size_t field = 0; field < fields.size(); ++field)
    {
        if (field > 0)
            words.emplace_back(",");
        for (const std::string_view word : SplitAtAnyOf(fields[field], kCssWhitespace))
        {
            if (!word.empty())
                words.emplace_back(word);
        }
    }
    return words;
}

// A <length-percentage>: a number in px or %, or a bare 0.
std::optional<StyleLength> ParseShapeLength(std::string_view word)
{
    size_t consumed = 0;
    const std::optional<float> number = ParseLeadingFloat(word, &consumed);
    if (!number)
        return std::nullopt;
    const std::string unit = ToLowerAscii(word.substr(consumed));
    if (unit == "px")
        return StyleLength::Px(*number);
    if (unit == "%")
        return StyleLength::Percent(*number);
    if (unit.empty() && *number == 0.0f)
        return StyleLength::Px(0.0f);
    return std::nullopt;
}

// A radius of circle() or ellipse(); negative lengths are invalid.
std::optional<BasicShapeRadius> ParseShapeRadius(std::string_view word)
{
    const std::string lowered = ToLowerAscii(word);
    if (lowered == "closest-side")
        return BasicShapeRadius{BasicShapeRadius::Keyword::ClosestSide, {}};
    if (lowered == "farthest-side")
        return BasicShapeRadius{BasicShapeRadius::Keyword::FarthestSide, {}};
    const std::optional<StyleLength> length = ParseShapeLength(word);
    if (!length || length->Value < 0.0f)
        return std::nullopt;
    return BasicShapeRadius{BasicShapeRadius::Keyword::Length, *length};
}

// The keyword of a position as a percentage along its axis; `horizontal` tells which axis it names.
std::optional<float> PositionKeyword(std::string_view word, bool& horizontal)
{
    const std::string lowered = ToLowerAscii(word);
    horizontal = lowered == "left" || lowered == "right";
    if (lowered == "left" || lowered == "top")
        return 0.0f;
    if (lowered == "right" || lowered == "bottom")
        return 100.0f;
    if (lowered == "center")
        return 50.0f;
    return std::nullopt;
}

// `at <position>`: one or two of a length, a percentage or a keyword.
std::optional<BasicShapePoint> ParseShapePosition(const std::vector<std::string>& words)
{
    if (words.empty() || words.size() > 2)
        return std::nullopt;
    BasicShapePoint point;
    bool firstIsVertical = false;
    for (size_t i = 0; i < words.size(); ++i)
    {
        bool horizontal = false;
        const std::optional<float> keyword = PositionKeyword(words[i], horizontal);
        const std::string lowered = ToLowerAscii(words[i]);
        const bool vertical = keyword && !horizontal && lowered != "center";
        if (i == 0)
            firstIsVertical = vertical;
        std::optional<StyleLength> length = keyword ? StyleLength::Percent(*keyword) : ParseShapeLength(words[i]);
        if (!length)
            return std::nullopt;
        const bool isY = (i == 0) ? vertical : !firstIsVertical;
        (isY ? point.Y : point.X) = *length;
    }
    return point;
}

std::optional<BasicShape> ParsePolygon(const std::vector<std::string>& words)
{
    BasicShape shape;
    shape.Kind = BasicShapeKind::Polygon;
    size_t i = 0;
    // The fill rule changes nothing for a simple polygon, the only kind a part draws.
    if (i < words.size() && (ToLowerAscii(words[i]) == "nonzero" || ToLowerAscii(words[i]) == "evenodd"))
    {
        if (i + 1 >= words.size() || words[i + 1] != ",")
            return std::nullopt;
        i += 2;
    }
    while (i < words.size())
    {
        if (i + 1 >= words.size())
            return std::nullopt;
        const std::optional<StyleLength> x = ParseShapeLength(words[i]);
        const std::optional<StyleLength> y = ParseShapeLength(words[i + 1]);
        if (!x || !y)
            return std::nullopt;
        shape.Points.push_back({*x, *y});
        i += 2;
        if (i < words.size())
        {
            if (words[i] != "," || i + 1 >= words.size())
                return std::nullopt;
            ++i;
        }
    }
    if (shape.Points.size() < 3)
        return std::nullopt;
    return shape;
}

// circle() and ellipse(): `radiusCount` radii, then an optional `at <position>`.
std::optional<BasicShape> ParseRound(BasicShapeKind kind, const std::vector<std::string>& words, size_t radiusCount)
{
    BasicShape shape;
    shape.Kind = kind;
    size_t at = 0;
    while (at < words.size() && ToLowerAscii(words[at]) != "at")
        ++at;
    if (at != 0 && at != radiusCount)
        return std::nullopt;
    if (at == radiusCount)
    {
        const std::optional<BasicShapeRadius> radiusX = ParseShapeRadius(words[0]);
        if (!radiusX)
            return std::nullopt;
        shape.RadiusX = *radiusX;
        if (radiusCount == 2)
        {
            const std::optional<BasicShapeRadius> radiusY = ParseShapeRadius(words[1]);
            if (!radiusY)
                return std::nullopt;
            shape.RadiusY = *radiusY;
        }
    }
    if (at < words.size())
    {
        const std::optional<BasicShapePoint> center =
            ParseShapePosition(std::vector<std::string>(words.begin() + static_cast<std::ptrdiff_t>(at) + 1, words.end()));
        if (!center)
            return std::nullopt;
        shape.Center = *center;
    }
    return shape;
}

// Expands 1 to 4 values to TRBL (or TL, TR, BR, BL) as the CSS box shorthands do.
template <typename T>
bool ExpandFourSides(const std::vector<T>& values, T (&out)[4])
{
    switch (values.size())
    {
    case 1:
        out[0] = out[1] = out[2] = out[3] = values[0];
        return true;
    case 2:
        out[0] = out[2] = values[0];
        out[1] = out[3] = values[1];
        return true;
    case 3:
        out[0] = values[0];
        out[1] = out[3] = values[1];
        out[2] = values[2];
        return true;
    case 4:
        for (size_t i = 0; i < 4; ++i)
            out[i] = values[i];
        return true;
    default:
        return false;
    }
}

std::optional<BasicShape> ParseInset(const std::vector<std::string>& words)
{
    BasicShape shape;
    shape.Kind = BasicShapeKind::Inset;
    std::vector<StyleLength> edges;
    std::vector<StyleLength> radii;
    bool inRound = false;
    for (const std::string& word : words)
    {
        if (ToLowerAscii(word) == "round")
        {
            if (inRound)
                return std::nullopt;
            inRound = true;
            continue;
        }
        const std::optional<StyleLength> length = ParseShapeLength(word);
        if (!length || (inRound && length->Value < 0.0f))
            return std::nullopt;
        (inRound ? radii : edges).push_back(*length);
    }
    StyleLength trbl[4];
    if (!ExpandFourSides(edges, trbl))
        return std::nullopt;
    shape.InsetTop = trbl[0];
    shape.InsetRight = trbl[1];
    shape.InsetBottom = trbl[2];
    shape.InsetLeft = trbl[3];
    if (inRound)
    {
        StyleLength corners[4];
        if (!ExpandFourSides(radii, corners))
            return std::nullopt;
        for (size_t i = 0; i < 4; ++i)
            shape.InsetRadii[i] = {corners[i], corners[i]};
    }
    return shape;
}

} // namespace

std::optional<BasicShape> ParseBasicShape(std::string_view text)
{
    const std::string_view trimmed = TrimWhitespaceView(text);
    const size_t open = trimmed.find('(');
    if (open == std::string_view::npos || trimmed.back() != ')')
        return std::nullopt;
    const std::string name = ToLowerAscii(TrimWhitespaceView(trimmed.substr(0, open)));
    const std::string_view inside = trimmed.substr(open + 1, trimmed.size() - open - 2);
    if (inside.find_first_of("()") != std::string_view::npos)
        return std::nullopt;
    const std::vector<std::string> words = SplitShapeWords(inside);
    if (name == "polygon")
        return ParsePolygon(words);
    for (const std::string& word : words)
    {
        if (word == ",")
            return std::nullopt;
    }
    if (name == "circle")
        return ParseRound(BasicShapeKind::Circle, words, 1);
    if (name == "ellipse")
        return ParseRound(BasicShapeKind::Ellipse, words, 2);
    if (name == "inset")
        return ParseInset(words);
    return std::nullopt;
}

} // namespace GameEngine::UIParsing::CSSDetail

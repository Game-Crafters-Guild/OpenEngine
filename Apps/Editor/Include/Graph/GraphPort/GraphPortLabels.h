#pragma once

#include "Types/StringUtils.h"

#include <array>
#include <string>
#include <string_view>

namespace GameEngine::GraphPortLabels
{

/* THE RULE for port names on graph nodes: author full names in the catalog —
 * the inspector and the port tooltip always show them verbatim. On the node
 * itself, a label that fits the port-label column renders unchanged; one that
 * does not gets each word shortened through the standard-abbreviation table
 * below, and whatever still overflows ellipsizes in CSS. New names follow the
 * rule automatically; when a new long word ellipsizes, add its abbreviation
 * to the table rather than renaming the port. */

/* ~60 graph units of label column at ~7 units per glyph. */
inline constexpr int kMaxNodeLabelChars = 9;

struct WordAbbreviation
{
    std::string_view Word;
    std::string_view Short;
};

inline constexpr std::array<WordAbbreviation, 15> kWordAbbreviations = {{
    {"Seconds", "Sec"},
    {"Comparison", "Compare"},
    {"Second", "Sec"},
    {"Minutes", "Min"},
    {"Position", "Pos"},
    {"Rotation", "Rot"},
    {"Smoothing", "Smooth"},
    {"Direction", "Dir"},
    {"Velocity", "Vel"},
    {"Distance", "Dist"},
    {"Duration", "Dur"},
    {"Maximum", "Max"},
    {"Minimum", "Min"},
    {"Amount", "Amt"},
    {"Multiplier", "Mult"},
}};

inline std::string AbbreviateForNode(std::string_view name, int maxChars = kMaxNodeLabelChars)
{
    if (static_cast<int>(name.size()) <= maxChars)
        return std::string(name);

    std::string out;
    out.reserve(name.size());
    for (std::string_view word : Split(name, ' '))
    {
        for (const WordAbbreviation& abbr : kWordAbbreviations)
        {
            if (EqualsIgnoreCase(word, abbr.Word))
            {
                word = abbr.Short;
                break;
            }
        }
        if (!out.empty())
            out += ' ';
        out.append(word);
    }
    return out;
}

} // namespace GameEngine::GraphPortLabels

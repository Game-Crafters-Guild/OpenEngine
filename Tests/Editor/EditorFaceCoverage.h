#pragma once

// The faces that the Editor ships (desktop and web), and the characters of a text that one of them has
// no glyph for. No face falls back to another face for one character: a character that the element's
// face lacks draws the missing-glyph box. The Editor's own text must hold only characters that every face draws.

#include "Rendering/Text/FontAtlas.h"

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace EditorTesting
{

class EditorFaceCoverage
{
  public:
    /// Loads the desktop faces (Assets/Fonts) and the web faces (WebFonts, subsets of the desktop faces)
    /// of the Editor source folder `editorSourceDirectory`. False when a folder holds no face or a face does not load.
    bool LoadEditorFaces(const std::filesystem::path& editorSourceDirectory)
    {
        return LoadFolder(editorSourceDirectory / "Assets" / "Fonts") && LoadFolder(editorSourceDirectory / "WebFonts");
    }

    /// One line for each character of `utf8` that a face lacks, as "U+2192 lacked by Fonts/RobotoMono-Regular.ttf",
    /// and one line for each byte out of place in a UTF-8 sequence (see DecodeOne).
    std::vector<std::string> DescribeLackedCharacters(std::string_view utf8) const
    {
        std::vector<std::string> lines;
        size_t offset = 0;
        while (offset < utf8.size())
        {
            const size_t start = offset;
            const char32_t codePoint = DecodeOne(utf8, offset);
            if (codePoint == kInvalid)
            {
                lines.push_back("byte " + std::to_string(start) + " is not well-formed UTF-8");
                continue;
            }
            if (codePoint < 0x80u)
                continue;
            std::string lackedBy;
            for (const Face& face : m_Faces)
            {
                if (!face.Atlas->HasGlyph(static_cast<uint32_t>(codePoint)))
                    lackedBy += (lackedBy.empty() ? "" : ", ") + face.FileName;
            }
            if (!lackedBy.empty())
            {
                char name[16];
                std::snprintf(name, sizeof(name), "U+%04X", static_cast<unsigned>(codePoint));
                lines.push_back(std::string(name) + " lacked by " + lackedBy);
            }
        }
        return lines;
    }

  private:
    static constexpr char32_t kInvalid = 0xFFFFFFFFu;

    struct Face
    {
        std::string FileName;
        std::unique_ptr<GameEngine::Rendering::Text::FontAtlas> Atlas;
    };

    // Adds every .ttf file in `fontsDirectory`, named by folder and file. False when the folder
    // holds no face or a face does not load.
    bool LoadFolder(const std::filesystem::path& fontsDirectory)
    {
        constexpr unsigned kAtlasPixelSize = 48;
        const size_t countBefore = m_Faces.size();
        std::error_code error;
        for (const auto& entry : std::filesystem::directory_iterator(fontsDirectory, error))
        {
            if (entry.path().extension() != ".ttf")
                continue;
            std::ifstream file(entry.path(), std::ios::binary);
            const std::vector<unsigned char> bytes((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
            auto atlas = std::make_unique<GameEngine::Rendering::Text::FontAtlas>();
            if (bytes.empty() || !atlas->LoadFontBytes(bytes.data(), bytes.size(), kAtlasPixelSize))
                return false;
            const std::string name = (fontsDirectory.filename() / entry.path().filename()).generic_string();
            m_Faces.push_back({name, std::move(atlas)});
        }
        return !error && m_Faces.size() > countBefore;
    }

    // Decodes the character at `offset` and moves `offset` past it. A bad lead byte, a short or
    // broken sequence returns kInvalid and moves one byte. Overlong forms and surrogates are not checked.
    static char32_t DecodeOne(std::string_view utf8, size_t& offset)
    {
        const auto byte = [&](size_t i) { return static_cast<unsigned char>(utf8[i]); };
        const unsigned char lead = byte(offset);
        const size_t length = lead < 0x80u ? 1 : (lead >> 5) == 0x6u ? 2 : (lead >> 4) == 0xEu ? 3 : (lead >> 3) == 0x1Eu ? 4 : 0;
        if (length == 0 || offset + length > utf8.size())
        {
            ++offset;
            return kInvalid;
        }
        char32_t codePoint = length == 1 ? lead : lead & (0x7Fu >> length);
        for (size_t i = 1; i < length; ++i)
        {
            if ((byte(offset + i) & 0xC0u) != 0x80u)
            {
                ++offset;
                return kInvalid;
            }
            codePoint = (codePoint << 6) | (byte(offset + i) & 0x3Fu);
        }
        offset += length;
        return codePoint;
    }

    std::vector<Face> m_Faces;
};

} // namespace EditorTesting

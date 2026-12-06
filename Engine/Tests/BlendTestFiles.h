#pragma once

// In-memory .blend files for tests: data blocks and a DNA1 block in a 64-bit or 32-bit little-endian file, and type
// tables written from a short list of types and structs, read the way the model loader reads a file.

#include <cassert>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

namespace GameEngine::TestFiles
{

// The width of the addresses that a file holds. The file header states it ('-' for 8 bytes, '_' for 4), and each
// block header holds one address of that width.
enum class PointerWidth
{
    Bytes8,
    Bytes4
};

inline constexpr char kBlend405Header[] = "BLENDER-v405";
inline constexpr char kBlend405Header32[] = "BLENDER_v405";
inline constexpr std::size_t kBlockHeaderBytes = 24;
inline constexpr std::size_t kBlockHeaderBytes32 = 20;
inline constexpr std::size_t kBlockAddressOffset = 8;

inline constexpr std::uint16_t PointerBytes(PointerWidth width)
{
    return width == PointerWidth::Bytes4 ? 4 : 8;
}

// A block header as a little-endian file stores it ('v' in the header): code, length, old address, SDNA index,
// count.
inline void AppendBlockHeader(std::vector<unsigned char>& bytes, const char* code, std::uint32_t length,
                              std::uint32_t count, PointerWidth width = PointerWidth::Bytes8)
{
    const std::size_t headerBytes = width == PointerWidth::Bytes4 ? kBlockHeaderBytes32 : kBlockHeaderBytes;
    unsigned char header[kBlockHeaderBytes] = {};
    std::memcpy(header, code, 4);
    std::memcpy(header + 4, &length, sizeof(length));
    std::memcpy(header + headerBytes - sizeof(count), &count, sizeof(count));
    bytes.insert(bytes.end(), header, header + headerBytes);
}

// A data block: `Count` elements of struct `StructIndex`, saved from `Address`, held in `Bytes`. `Code` is four
// bytes: "DATA", or a two-letter ID code and two zeros.
struct DataBlock
{
    const char* Code = "DATA";
    std::uint32_t StructIndex = 0;
    std::uint32_t Count = 1;
    std::uint64_t Address = 0;
    std::vector<unsigned char> Bytes;
};

// A header, the data blocks, a DNA1 block that holds `sdna`, and ENDB. The data blocks come first: the parse stops
// after DNA1. A 32-bit file keeps the low four bytes of each block's `Address`.
inline std::vector<unsigned char> BlendWithTables(const std::vector<unsigned char>& sdna,
                                                  const std::vector<DataBlock>& blocks = {},
                                                  PointerWidth width = PointerWidth::Bytes8)
{
    const char* header = width == PointerWidth::Bytes4 ? kBlend405Header32 : kBlend405Header;
    const std::size_t pointerBytes = PointerBytes(width);
    std::vector<unsigned char> bytes(header, header + sizeof(kBlend405Header) - 1);
    for (const DataBlock& block : blocks)
    {
        const std::size_t at = bytes.size();
        AppendBlockHeader(bytes, block.Code, static_cast<std::uint32_t>(block.Bytes.size()), block.Count, width);
        std::memcpy(&bytes[at + kBlockAddressOffset], &block.Address, pointerBytes);
        std::memcpy(&bytes[at + kBlockAddressOffset + pointerBytes], &block.StructIndex, sizeof(block.StructIndex));
        bytes.insert(bytes.end(), block.Bytes.begin(), block.Bytes.end());
    }
    AppendBlockHeader(bytes, "DNA1", static_cast<std::uint32_t>(sdna.size()), 1, width);
    bytes.insert(bytes.end(), sdna.begin(), sdna.end());
    AppendBlockHeader(bytes, "ENDB", 0, 0, width);
    return bytes;
}

// A basic type of a type table: its name and its length in bytes.
struct SdnaBasicType
{
    std::string Name;
    std::uint16_t Length = 0;
};

// A member of a struct: its type and its name, with any '*' and array dimensions, as Blender writes it.
struct SdnaMember
{
    std::string Type;
    std::string Name;
};

// A struct of a type table: its type name, its length in bytes and its members.
struct SdnaStruct
{
    std::string Name;
    std::uint16_t Length = 0;
    std::vector<SdnaMember> Members;
};

// The index of `text` in `list`, added at the end when the list does not hold it.
inline std::uint16_t IndexInTable(std::vector<std::string>& list, const std::string& text)
{
    for (std::size_t index = 0; index < list.size(); ++index)
    {
        if (list[index] == text)
        {
            return static_cast<std::uint16_t>(index);
        }
    }
    list.push_back(text);
    return static_cast<std::uint16_t>(list.size() - 1);
}

inline void AppendText(std::vector<unsigned char>& bytes, const std::string& text)
{
    bytes.insert(bytes.end(), text.begin(), text.end());
}

inline void AppendUint16(std::vector<unsigned char>& bytes, std::uint16_t value)
{
    const auto* first = reinterpret_cast<const unsigned char*>(&value);
    bytes.insert(bytes.end(), first, first + sizeof(value));
}

inline void AppendUint32(std::vector<unsigned char>& bytes, std::uint32_t value)
{
    const auto* first = reinterpret_cast<const unsigned char*>(&value);
    bytes.insert(bytes.end(), first, first + sizeof(value));
}

// A count, then each string with its terminator, then zeros to the next four bytes.
inline void AppendStringTable(std::vector<unsigned char>& bytes, const char* tag,
                              const std::vector<std::string>& strings)
{
    constexpr std::size_t kTableAlignment = 4;
    AppendText(bytes, tag);
    AppendUint32(bytes, static_cast<std::uint32_t>(strings.size()));
    for (const std::string& text : strings)
    {
        AppendText(bytes, text);
        bytes.push_back(0);
    }
    bytes.resize((bytes.size() + kTableAlignment - 1) / kTableAlignment * kTableAlignment, 0);
}

// Type tables as a little-endian file stores them: the member names, the basic types then the struct types with
// their lengths, and the structs. Each member's type is one of `basicTypes` or `structs`. The reader takes every
// type from the first struct's type on as a struct.
inline std::vector<unsigned char> Sdna(const std::vector<SdnaBasicType>& basicTypes,
                                       const std::vector<SdnaStruct>& structs)
{
    std::vector<std::string> types;
    std::vector<std::uint16_t> lengths;
    for (const SdnaBasicType& type : basicTypes)
    {
        types.push_back(type.Name);
        lengths.push_back(type.Length);
    }
    for (const SdnaStruct& structure : structs)
    {
        types.push_back(structure.Name);
        lengths.push_back(structure.Length);
    }

    std::vector<std::string> names;
    std::vector<std::uint16_t> entries;
    for (const SdnaStruct& structure : structs)
    {
        entries.push_back(IndexInTable(types, structure.Name));
        entries.push_back(static_cast<std::uint16_t>(structure.Members.size()));
        for (const SdnaMember& member : structure.Members)
        {
            entries.push_back(IndexInTable(types, member.Type));
            entries.push_back(IndexInTable(names, member.Name));
        }
    }
    assert(types.size() == lengths.size() && "a member's type is in neither basicTypes nor structs");

    std::vector<unsigned char> sdna;
    AppendText(sdna, "SDNA");
    AppendStringTable(sdna, "NAME", names);
    AppendStringTable(sdna, "TYPE", types);
    AppendText(sdna, "TLEN");
    for (const std::uint16_t length : lengths)
    {
        AppendUint16(sdna, length);
    }
    if (lengths.size() % 2 != 0)
    {
        AppendUint16(sdna, 0);
    }
    AppendText(sdna, "STRC");
    AppendUint32(sdna, static_cast<std::uint32_t>(structs.size()));
    for (const std::uint16_t entry : entries)
    {
        AppendUint16(sdna, entry);
    }
    return sdna;
}

} // namespace GameEngine::TestFiles

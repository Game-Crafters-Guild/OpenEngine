#pragma once

#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <string_view>

/// Whole files for the smokes of the web build.
namespace SmokeFiles
{

inline void Write(const std::filesystem::path& file, std::string_view contents)
{
    std::ofstream out(file, std::ios::binary | std::ios::trunc);
    out << contents;
}

inline std::string Read(const std::filesystem::path& file)
{
    std::ifstream in(file, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

} // namespace SmokeFiles

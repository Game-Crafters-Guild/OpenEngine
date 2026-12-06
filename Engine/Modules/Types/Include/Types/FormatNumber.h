#pragma once

#include "Types/ParseNumber.h"
#include "Types/StringUtils.h"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <system_error>

namespace GameEngine
{

// Locale-independent number formatting (std::to_chars) — the write-side
// counterpart of ParseNumber.h. An ostream would apply the global locale
// (e.g. comma decimal separators), which ParseFloat/ParseDouble could not
// read back.
//
// Default is the shortest representation that parses back to exactly the
// same value (serializer form; -0.0 keeps its sign). significantDigits > 0
// instead caps the width printf-%g-style — trailing zeros trimmed,
// scientific notation for extreme magnitudes — for display uses.

inline void AppendFloat(std::string& out, float value, int significantDigits = 0)
{
    char buf[32];
    const auto res = significantDigits > 0
        ? std::to_chars(buf, buf + sizeof(buf), value, std::chars_format::general, significantDigits)
        : std::to_chars(buf, buf + sizeof(buf), value);
    if (res.ec == std::errc{})
        out.append(buf, res.ptr);
    else
        out.push_back('0');
}

inline std::string FormatFloat(float value, int significantDigits = 0)
{
    std::string out;
    AppendFloat(out, value, significantDigits);
    return out;
}

inline void AppendDouble(std::string& out, double value)
{
    char buf[40];
    const auto res = std::to_chars(buf, buf + sizeof(buf), value);
    if (res.ec == std::errc{})
        out.append(buf, res.ptr);
    else
        out.push_back('0');
}

inline std::string FormatDouble(double value)
{
    std::string out;
    AppendDouble(out, value);
    return out;
}

// Fixed notation with at most `decimals` digits after the point, trailing zeros and a bare
// point trimmed, for display: (12.5, 3) -> "12.5", (3.0, 2) -> "3", (-0.0001, 3) -> "0".
// Infinity and NaN read "inf", "-inf" and "nan".
inline std::string FormatFixed(double value, int decimals)
{
    char buf[512];
    const auto res = std::to_chars(buf, buf + sizeof(buf), value, std::chars_format::fixed, decimals);
    if (res.ec != std::errc{})
        return "0";
    std::string out(buf, res.ptr);
    if (out.find('.') != std::string::npos)
    {
        out.erase(out.find_last_not_of('0') + 1);
        if (out.back() == '.')
            out.pop_back();
    }
    return out == "-0" ? "0" : out;
}

// Fixed notation with exactly `decimals` digits after the point, trailing zeros kept, for a display whose width
// must not change while the value changes: (12.5, 2) -> "12.50", (3.0, 1) -> "3.0", (-0.0001, 2) -> "0.00".
// Infinity and NaN read "inf", "-inf" and "nan".
inline std::string FormatFixedPlaces(double value, int decimals)
{
    char buffer[512];
    const auto result = std::to_chars(buffer, buffer + sizeof(buffer), value, std::chars_format::fixed, decimals);
    if (result.ec != std::errc{})
        return "0";
    std::string text(buffer, result.ptr);
    if (text.front() == '-' && text.find_first_not_of("0.", 1) == std::string::npos)
        text.erase(0, 1);
    return text;
}

// A share as a percent for display, FormatFixed to one decimal and "%"; when that text equals the percent of
// `other` (a limit it is compared with), one more decimal, up to three, so a value never reads as the limit:
// (0.056, 0.03) -> "5.6%", (0.0304, 0.03) -> "3.04%", (0.8996, 0.9) -> "89.96%".
inline std::string FormatPercentApart(double share, double other)
{
    constexpr int kMaxDecimals = 3;
    int decimals = 1;
    while (decimals < kMaxDecimals && FormatFixed(share * 100.0, decimals) == FormatFixed(other * 100.0, decimals))
        ++decimals;
    return FormatFixed(share * 100.0, decimals) + "%";
}

// A length for display: FormatFixed to `decimals` places and the unit, for example (12.5, 1) -> "12.5 m",
// (4.041, 2) -> "4.04 m", (10.0, 1) -> "10 m".
inline std::string FormatMeters(double meters, int decimals)
{
    return FormatFixed(meters, decimals) + " m";
}

namespace Detail
{
// `bytes` in units of `bytesPerUnit`, by the rules of FormatByteSize.
inline std::string FormatByteSizeInUnits(std::uint64_t bytes, double bytesPerUnit)
{
    const double kilobyte = bytesPerUnit;
    const double megabyte = kilobyte * bytesPerUnit;
    const double gigabyte = megabyte * bytesPerUnit;
    constexpr double kTenths = 10.0;
    const double size = static_cast<double>(bytes);
    if (std::round(size / megabyte * kTenths) >= bytesPerUnit * kTenths)
        return FormatFixed(size / gigabyte, 1) + " GB";
    if (std::round(size / kilobyte) >= bytesPerUnit)
        return FormatFixed(size / megabyte, 1) + " MB";
    if (size >= kilobyte)
        return FormatFixed(size / kilobyte, 0) + " KB";
    return std::to_string(bytes) + " B";
}
} // namespace Detail

/// A size in bytes for display, in units of 1024: "512 B", "64 KB", "1.5 MB", "2 GB". Kilobytes
/// are whole; megabytes and gigabytes keep at most one decimal. A unit is used while its rounded
/// value is under 1024, so a size just under 1 MB reads "1 MB", not "1024 KB".
inline std::string FormatByteSize(std::uint64_t bytes)
{
    constexpr double kBinaryBytesPerUnit = 1024.0;
    return Detail::FormatByteSizeInUnits(bytes, kBinaryBytesPerUnit);
}

/// A size in bytes in units of 1000, as a provider states its limits: "10 MB" is 10,000,000
/// bytes. The same rules as FormatByteSize, with 1000 in the place of 1024.
inline std::string FormatDecimalByteSize(std::uint64_t bytes)
{
    constexpr double kDecimalBytesPerUnit = 1000.0;
    return Detail::FormatByteSizeInUnits(bytes, kDecimalBytesPerUnit);
}

/// The size that FormatByteSize shows for `bytes`, in bytes: its text read back, so it rounds as the text does.
/// A total of shown sizes formats as the sum of their texts ("10.7 MB" twice totals "21.4 MB").
inline std::uint64_t ShownByteSize(std::uint64_t bytes)
{
    constexpr std::string_view kUnits[] = {"B", "KB", "MB", "GB"};
    constexpr double kBytesPerUnit = 1024.0;
    const std::string text = FormatByteSize(bytes);
    const std::size_t space = text.find(' ');
    const double number = ParseDouble(std::string_view(text).substr(0, space)).value_or(0.0);
    double unitBytes = 1.0;
    for (const std::string_view unit : kUnits)
    {
        if (text.compare(space + 1, std::string::npos, unit) == 0)
            break;
        unitBytes *= kBytesPerUnit;
    }
    return static_cast<std::uint64_t>(std::llround(number * unitBytes));
}

/// `value` rounded to a whole number, with a comma between each group of three digits and no unit:
/// 1048576.4 -> "1,048,576", -2500.6 -> "-2,501", -0.4 -> "0". From 10^15 the short form "1e+15";
/// infinity and NaN read "inf", "-inf" and "nan".
inline std::string FormatGroupedWholeNumber(double value)
{
    constexpr double kGroupedLimit = 1e15;
    constexpr int kShortFormSignificantDigits = 3;
    if (std::isnan(value) || std::abs(value) >= kGroupedLimit)
    {
        char text[32];
        const auto result = std::to_chars(text, text + sizeof(text), value, std::chars_format::general,
                                          kShortFormSignificantDigits);
        return result.ec == std::errc{} ? std::string(text, result.ptr) : std::string("0");
    }
    const unsigned long long whole = static_cast<unsigned long long>(std::llround(std::abs(value)));
    const std::string grouped = FormatGroupedInteger(whole);
    return value < 0.0 && whole != 0 ? "-" + grouped : grouped;
}

/// A number's text with a space between each group of three digits of the integer part, from five digits up:
/// "10000" -> "10 000", "-300000.0001" -> "-300 000.0001", "1234.5" -> "1234.5". The sign, the fraction and
/// an exponent stay as they are. The inverse is RemoveThousandsSpaces (ParseNumber.h).
inline std::string InsertThousandsSpaces(const std::string& s)
{
    const std::size_t dot = s.find('.');
    const std::size_t ePos = s.find('e');
    const std::size_t intEnd = std::min(dot, ePos);
    const std::size_t intLen = (intEnd == std::string::npos) ? s.size() : intEnd;

    std::size_t start = 0;
    if (intLen > 0 && (s[0] == '-' || s[0] == '+'))
        ++start;

    constexpr int kLargestUngroupedDigits = 4;
    const int digitCount = static_cast<int>(intLen - start);
    if (digitCount <= kLargestUngroupedDigits)
        return s;

    std::string grouped;
    grouped.reserve(static_cast<std::size_t>(digitCount) + static_cast<std::size_t>(digitCount) / 3);
    for (int i = digitCount - 1; i >= 0; --i)
    {
        if ((digitCount - 1 - i) % 3 == 0 && i != digitCount - 1)
            grouped += ' ';
        grouped += s[start + i];
    }
    std::reverse(grouped.begin(), grouped.end());

    std::string result;
    result.reserve(s.size() + grouped.size() - static_cast<std::size_t>(digitCount));
    if (start > 0)
        result += s[0];
    result += grouped;
    if (intEnd != std::string::npos)
        result.append(s, intEnd, s.size() - intEnd);
    return result;
}

// Each byte as two lowercase hex digits, in order: {0x0a, 0xff} appends "0aff".
inline void AppendHexBytes(std::string& out, std::span<const std::uint8_t> bytes)
{
    constexpr char kHexDigits[] = "0123456789abcdef";
    for (const std::uint8_t byte : bytes)
    {
        out += kHexDigits[byte >> 4];
        out += kHexDigits[byte & 0x0F];
    }
}

/// An unsigned integer as lowercase hex digits with no prefix, padded with zeros to at least
/// `minimumDigits`: (255) -> "ff", (255, 4) -> "00ff", (0) -> "0". The caller writes a "0x" where it needs one.
inline std::string FormatHex(std::uint64_t value, int minimumDigits = 1)
{
    constexpr int kHexBase = 16;
    constexpr std::size_t kMostDigits = sizeof(std::uint64_t) * 2;
    char digits[kMostDigits];
    const auto result = std::to_chars(digits, digits + kMostDigits, value, kHexBase);
    const std::size_t digitCount = static_cast<std::size_t>(result.ptr - digits);
    const std::size_t width = minimumDigits > 0 ? static_cast<std::size_t>(minimumDigits) : 0;
    std::string text(width > digitCount ? width - digitCount : 0, '0');
    text.append(digits, result.ptr);
    return text;
}

} // namespace GameEngine

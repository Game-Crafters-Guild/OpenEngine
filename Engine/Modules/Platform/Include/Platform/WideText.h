#pragma once

#if defined(_WIN32)

#include <string>
#include <string_view>

namespace GameEngine {
namespace Platform {

/**
 * @brief Decode UTF-8 into the UTF-16 that wide Win32 APIs take. Each invalid sequence becomes U+FFFD.
 * An embedded NUL is kept. Text of more than INT_MAX bytes is refused (the result is empty): Win32 counts in int.
 */
std::wstring Utf8ToWide(std::string_view text);

/**
 * @brief Encode the UTF-16 of a wide Win32 API as UTF-8. Each unpaired surrogate becomes U+FFFD.
 * An embedded NUL is kept. Text of more than INT_MAX / 3 units is refused (the result is empty): a unit can
 * encode as three bytes, and Win32 counts the bytes in int. For a path, use PathToUtf8 or PathToNativeUtf8 of Types/PathUtils.h.
 */
std::string WideToUtf8(std::wstring_view text);

} // namespace Platform
} // namespace GameEngine

#endif // _WIN32

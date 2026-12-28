#pragma once

#include <string>

namespace GameEngine::ComponentScanner
{

// The pieces of C++ text that the generated translation units share.

// `value` as a C++ string literal, with the quotes.
std::string CppStringLiteral(const std::string& value);

// A `#line` directive: the compiler puts an error in the next line at `line` of `file`.
std::string LineDirective(const std::string& file, int line);

// A static_assert whose error is at `line` of `file`.
std::string StaticAssertAt(const std::string& file, int line, const std::string& condition, const std::string& message);

} // namespace GameEngine::ComponentScanner

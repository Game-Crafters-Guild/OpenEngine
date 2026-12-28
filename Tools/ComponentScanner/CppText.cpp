#include "CppText.h"

namespace GameEngine::ComponentScanner
{

std::string CppStringLiteral(const std::string& value)
{
    std::string out = "\"";
    for (char c : value)
    {
        switch (c)
        {
        case '\\': out += "\\\\"; break;
        case '"': out += "\\\""; break;
        case '\n': out += "\\n"; break;
        case '\r': out += "\\r"; break;
        case '\t': out += "\\t"; break;
        default:
        {
            const unsigned char code = static_cast<unsigned char>(c);
            if (code < 0x20 || code == 0x7F)
            {
                // A C++ numeric escape is octal, three digits: ESC is "\033", DEL "\177".
                out += '\\';
                out += static_cast<char>('0' + code / 64);
                out += static_cast<char>('0' + (code / 8) % 8);
                out += static_cast<char>('0' + code % 8);
            }
            else
            {
                out += c;
            }
            break;
        }
        }
    }
    out += '"';
    return out;
}

std::string LineDirective(const std::string& file, int line)
{
    return "#line " + std::to_string(line) + " " + CppStringLiteral(file) + "\n";
}

std::string StaticAssertAt(const std::string& file, int line, const std::string& condition, const std::string& message)
{
    return LineDirective(file, line) + "static_assert(" + condition + ", " + CppStringLiteral(message) + ");\n";
}

} // namespace GameEngine::ComponentScanner

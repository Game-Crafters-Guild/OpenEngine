#pragma once

#include <ostream>
#include <string>
#include <vector>

namespace GameEngine::ComponentScanner
{

// A construct in a scanned header the scanner could not read as written: the 1-based line it
// starts on and what was done about it. The caller prefixes the header's path.
struct SourceWarning
{
    int Line = 0;
    std::string Message;
};

inline void ReportWarnings(const std::string& file, const std::vector<SourceWarning>& warnings, std::ostream& err)
{
    for (const SourceWarning& warning : warnings)
        err << "warning: " << file << ":" << warning.Line << ": " << warning.Message << "\n";
}

} // namespace GameEngine::ComponentScanner

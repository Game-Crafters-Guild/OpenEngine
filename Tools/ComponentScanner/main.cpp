#include "ComponentScanner.h"
#include "Types/PathUtils.h"

#include <iostream>
#include <string>
#include <vector>

// Run takes the arguments as UTF-8. The narrow arguments of a main are UTF-8 only from Windows 10 version 1903 on
// (cmake/Utf8CodePage.cmake), so the wide arguments are converted instead.
#if defined(_WIN32)
int wmain(int argc, wchar_t** argv)
{
    return GameEngine::ComponentScanner::Run(GameEngine::Utf8Arguments(argc, argv), std::cout, std::cerr);
}
#else
int main(int argc, char** argv)
{
    std::vector<std::string> args;
    for (int i = 1; i < argc; ++i)
        args.emplace_back(argv[i]);
    return GameEngine::ComponentScanner::Run(args, std::cout, std::cerr);
}
#endif

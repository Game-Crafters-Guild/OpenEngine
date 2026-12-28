#include "Core/CommandLine.h"
#include "Core/Application.h"
#include "Types/PathUtils.h"

#include <filesystem>
#include <string_view>
#include <system_error>

namespace GameEngine {

namespace {
    bool ToBool(std::string_view value, bool defaultValue) {
        if (value.empty()) return defaultValue; // flag present with no value
        if (value == "1" || value == "true" || value == "TRUE" || value == "on" || value == "ON") return true;
        if (value == "0" || value == "false" || value == "FALSE" || value == "off" || value == "OFF") return false;
        return defaultValue;
    }
}

EngineArgs ParseEngineArgs(int argc, char** argv) {
    EngineArgs args{};

    for (int i = 1; i < argc; ++i) {
        const std::string_view argument{argv[i] ? argv[i] : ""};
        if (!argument.starts_with("--engine-")) {
            continue; // not an engine flag
        }

        // --engine-disable-clr[=value]
        if (argument.starts_with("--engine-disable-clr")) {
            std::string_view value;
            const std::size_t equals = argument.find('=');
            if (equals != std::string_view::npos) value = argument.substr(equals + 1);
            args.DisableClr = ToBool(value, true);
            continue;
        }

        // --engine-assets=<path>
        if (argument.starts_with("--engine-assets=")) {
            const std::string_view value = argument.substr(std::string_view("--engine-assets=").size());
            if (!value.empty()) {
                const std::filesystem::path assetDirectory = PathFromUtf8(value);
                std::error_code error;
                const std::filesystem::path absolute = std::filesystem::absolute(assetDirectory, error);
                args.AssetDirectory = error ? assetDirectory : absolute;
            }
            continue;
        }
    }

    return args;
}

void ApplyEngineArgsToConfig(const EngineArgs& args, ApplicationConfig& cfg) {
    if (args.AssetDirectory) cfg.AssetDirectory = *args.AssetDirectory;
}

} // namespace GameEngine


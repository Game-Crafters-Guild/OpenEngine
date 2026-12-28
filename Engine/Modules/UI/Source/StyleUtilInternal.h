#pragma once

#include <filesystem>
#include <optional>
#include <string>

namespace GameEngine::UIUtil
{

/// The path that the image text `url` names: a url() value or a background path in UTF-8, read after
/// NormalizeCssUrlPath. Nothing when the text is empty or is not valid UTF-8; it never throws.
std::optional<std::filesystem::path> PathFromCssUrl(std::string url);

} // namespace GameEngine::UIUtil

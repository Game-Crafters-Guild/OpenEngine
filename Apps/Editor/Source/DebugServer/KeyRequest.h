#pragma once

#include <string_view>

#include <nlohmann/json.hpp>

namespace GameEngine::Editor
{

// Reads the "mods" field of an input request (send_key, send_scroll) as a GLFW modifier mask: one
// name, an array of names or a raw mask integer. Names ignore case: shift, control or ctrl, alt,
// super or cmd or meta. An unknown name adds nothing; an absent field is no modifier.
int ReadKeyModifiers(const nlohmann::json& params);

// The GLFW key code that a send_key key name names, or -1 for no key. Names ignore case: a
// name of the named-key table, or one letter A-Z or one digit 0-9.
int KeyCodeForName(std::string_view name);

} // namespace GameEngine::Editor

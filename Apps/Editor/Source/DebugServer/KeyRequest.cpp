#include "DebugServer/KeyRequest.h"

#include "Input/InputSystem.h"
#include "Types/FlatMap.h"
#include "Types/StringUtils.h"

#include <string>
#include <utility>

namespace GameEngine::Editor
{

namespace
{
int ModifierForName(std::string_view name)
{
    const std::string lowered = ToLowerAscii(name);
    if (lowered == "shift")
        return Input::kModShift;
    if (lowered == "control" || lowered == "ctrl")
        return Input::kModControl;
    if (lowered == "alt")
        return Input::kModAlt;
    if (lowered == "super" || lowered == "cmd" || lowered == "meta")
        return Input::kModSuper;
    return 0;
}

// The lowercase key names that send_key takes, and their keys. A modifier name of the "mods"
// field names the left key of that modifier.
FlatMap<std::string, Input::Key> BuildNamedKeys()
{
    const std::pair<const char*, Input::Key> entries[] = {
        {"tab", Input::Key::Tab}, {"enter", Input::Key::Enter}, {"return", Input::Key::Enter},
        {"numpadenter", Input::Key::NumPadEnter}, {"escape", Input::Key::Escape},
        {"esc", Input::Key::Escape}, {"space", Input::Key::Space},
        {"backspace", Input::Key::Backspace}, {"delete", Input::Key::Delete},
        {"home", Input::Key::Home}, {"end", Input::Key::End}, {"up", Input::Key::Up},
        {"down", Input::Key::Down}, {"left", Input::Key::Left}, {"right", Input::Key::Right},
        {"shift", Input::Key::LeftShift}, {"leftshift", Input::Key::LeftShift},
        {"rightshift", Input::Key::RightShift}, {"control", Input::Key::LeftControl},
        {"ctrl", Input::Key::LeftControl}, {"leftcontrol", Input::Key::LeftControl},
        {"rightcontrol", Input::Key::RightControl}, {"alt", Input::Key::LeftAlt},
        {"leftalt", Input::Key::LeftAlt}, {"rightalt", Input::Key::RightAlt},
        {"super", Input::Key::LeftSuper}, {"cmd", Input::Key::LeftSuper}, {"meta", Input::Key::LeftSuper},
        {"leftsuper", Input::Key::LeftSuper}, {"rightsuper", Input::Key::RightSuper},
        {"f1", Input::Key::F1}, {"f2", Input::Key::F2}, {"f3", Input::Key::F3}, {"f4", Input::Key::F4},
        {"f5", Input::Key::F5}, {"f6", Input::Key::F6}, {"f7", Input::Key::F7}, {"f8", Input::Key::F8},
        {"f9", Input::Key::F9}, {"f10", Input::Key::F10}, {"f11", Input::Key::F11}, {"f12", Input::Key::F12}};
    FlatMap<std::string, Input::Key> keys;
    for (const auto& [name, key] : entries)
        keys.InsertOrAssign(name, key);
    return keys;
}
} // namespace

int ReadKeyModifiers(const nlohmann::json& params)
{
    const auto it = params.find("mods");
    if (it == params.end())
        return 0;
    if (it->is_number_integer())
        return it->get<int>();
    if (it->is_string())
        return ModifierForName(it->get<std::string>());
    int mods = 0;
    if (it->is_array())
    {
        for (const auto& entry : *it)
        {
            if (entry.is_string())
                mods |= ModifierForName(entry.get<std::string>());
        }
    }
    return mods;
}

int KeyCodeForName(std::string_view name)
{
    static const FlatMap<std::string, Input::Key> kNamed = BuildNamedKeys();
    if (const Input::Key* namedKey = kNamed.Find(ToLowerAscii(name)))
        return static_cast<int>(*namedKey);
    if (name.size() != 1)
        return -1;
    const char c = name[0];
    if (c >= 'a' && c <= 'z')
        return 'A' + (c - 'a');
    if ((c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9'))
        return c;
    return -1;
}

} // namespace GameEngine::Editor

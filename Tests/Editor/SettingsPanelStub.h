#pragma once

#include <string>

namespace GameEngine::Editor::TestStubs
{

/// While it lives, the stub's FormatShortcutBinding gives `name` for `key`, as on a keyboard that prints it there. Each
/// other key has the name of its ASCII code. One lives at a time.
class ScopedKeyName
{
  public:
    ScopedKeyName(int key, std::string name);
    ~ScopedKeyName();
    ScopedKeyName(const ScopedKeyName&) = delete;
    ScopedKeyName& operator=(const ScopedKeyName&) = delete;
};

/// Binds one shortcut of the stub catalog of SettingsPanelStub.cpp while it lives: MatchesCatalogShortcut is true for
/// the entry with `key` and `mods`, and CatalogShortcutLabel gives `label` for the entry. With none alive, the stub
/// catalog matches no key and gives no label. One lives at a time.
class ScopedCatalogShortcut
{
  public:
    ScopedCatalogShortcut(std::string groupLabel, std::string displayName, int key, int mods, std::string label);
    ~ScopedCatalogShortcut();
    ScopedCatalogShortcut(const ScopedCatalogShortcut&) = delete;
    ScopedCatalogShortcut& operator=(const ScopedCatalogShortcut&) = delete;
};

} // namespace GameEngine::Editor::TestStubs

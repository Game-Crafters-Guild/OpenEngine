#include "UI/Assets/UILayoutAsset.h"
#include "UI/Parsers/XMLParser.h"
#include "FileSystem/SharedFileRead.h"
#include "Types/PathUtils.h"

using namespace GameEngine;
using namespace GameEngine::UIParsing;

bool UILayoutAsset::Load() {
    ByteBuffer data;
    if (!ReadFileBytesShared(GetPath(), data)) { SetState(AssetState::Failed); return false; }
    return LoadFromData(data);
}

bool UILayoutAsset::LoadFromData(std::span<const uint8> data) {
    std::string text(reinterpret_cast<const char*>(data.data()), data.size());
    // Load as a declarative template tree (no control construction). UIManager will
    // instantiate a live control tree from this template when binding.
    bool ok = XMLParser::ParseLayoutTemplateFromString(text, m_Root, PathToUtf8(GetPath()));
    SetState(ok ? AssetState::Loaded : AssetState::Failed);
    return ok;
}

void UILayoutAsset::Unload() {
    m_Root.reset();
    SetState(AssetState::Unloaded);
}

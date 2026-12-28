#pragma once

#include "AssetCore/GUID.h"
#include "Serialization/JsonRead.h"

#include <string>
#include <string_view>

namespace GameEngine
{

/// The GUID in the string field `key` of `object`. A missing field, an empty text and the text of the null GUID give the null
/// GUID. `reader` refuses each other text that is no GUID.
inline GUID ReadGuid(Serialization::JsonFieldReader& reader, const nlohmann::json& object, std::string_view key)
{
    std::string text;
    reader.Read(object, key, text);
    const GUID guid(text);
    if (!text.empty() && guid.IsNull() && text != GUID::Null().ToString())
        reader.RefuseText(text, key, "xxxxxxxx-xxxx-xxxx-xxxx-xxxxxxxxxxxx");
    return guid;
}

} // namespace GameEngine

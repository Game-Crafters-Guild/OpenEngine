#include "AssetDatabase/AssetStore_TextJsonl.h"

#include "FileSystem/SharedFileRead.h"

#include "AssetCore/PathNormalization.h"
#include "FileSystem/ConflictMarkers.h"
#include "FileSystem/FileIdentity.h"
#include "FileSystem/FileSystem.h"
#include "FileSystem/ScopedFileLock.h"
#include "JobSystem/ParallelAlgorithms.h"
#include "Logger/Logger.h"
#include "Types/Fnv1a.h"
#include "Types/InlineVector.h"
#include "Types/PathUtils.h"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <format>
#include <fstream>
#include <optional>
#include <ranges>
#include <sstream>
#include <string_view>
#include <system_error>

#include <nlohmann/json.hpp>

namespace GameEngine::AssetDatabase
{

namespace
{
using ordered_json = nlohmann::ordered_json;

// GUIDs that VisitRedirectSourcesTo keeps waiting in place before it allocates: the redirects of
// a rename or two per asset fit.
constexpr std::size_t kRedirectWalkInlineDepth = 16;

static ordered_json MakeAssetJsonCanonical(const AssetRecord& r)
{
    ordered_json j;
    j["guid"] = r.guid.ToString();
    j["path"] = r.path;
    // "type" is the persisted programmable type id string.
    // For built-in types this typically matches AssetTypeToString(r.type).
    j["type"] = !r.typeId.empty() ? r.typeId : AssetTypeToString(r.type);
    // Omit default fields to keep diffs small.
    if (r.missing)
    {
        j["missing"] = true;
    }

    if (!r.kv.empty())
    {
        ordered_json kv = ordered_json::object();
        std::vector<std::string> keys;
        keys.reserve(r.kv.size());
        for (const auto& kvp : r.kv)
        {
            keys.push_back(kvp.first);
        }
        std::sort(keys.begin(), keys.end());
        for (const auto& k : keys)
        {
            auto it = r.kv.find(k);
            if (it != r.kv.end())
            {
                kv[k] = it->second;
            }
        }
        j["kv"] = std::move(kv);
    }
    return j;
}

static ordered_json MakeRedirectJsonCanonical(const GUID& from, const GUID& to)
{
    ordered_json j;
    j["redirect_from"] = from.ToString();
    j["redirect_to"] = to.ToString();
    return j;
}

// Phase 3.5 v2: delete-record shapes. Asset delete carries only the guid;
// redirect delete carries an empty redirect_to. Both are replayed by
// LoadFromFile as erase ops.
static ordered_json MakeAssetDeleteJson(const GUID& guid)
{
    ordered_json j;
    j["guid"] = guid.ToString();
    j["deleted"] = true;
    return j;
}

static ordered_json MakeRedirectDeleteJson(const GUID& from)
{
    ordered_json j;
    j["redirect_from"] = from.ToString();
    j["redirect_to"] = "";
    return j;
}

// An empty `ship` is the clear shape of a folder ship rule.
static ordered_json MakeFolderShipRuleJson(const std::string& folder, const std::string& ship)
{
    ordered_json j;
    j["folder_rule"] = folder;
    j["ship"] = ship;
    return j;
}

// First non-comment line of a file. A file without a content version does not have that key.
static ordered_json MakeFormatHeaderJson(const std::string& contentVersion = {})
{
    ordered_json j;
    j["format"] = "assetdb";
    j["version"] = AssetStore_TextJsonl::kFormatVersion;
    if (!contentVersion.empty())
        j["content_version"] = contentVersion;
    return j;
}

// One top-level key of a store line: the type and value of its last
// occurrence, as in a DOM parse. An absent key has the kind discarded.
struct LineField
{
    ordered_json::value_t kind = ordered_json::value_t::discarded;
    std::string text;         // string
    std::int64_t integer = 0; // number_integer and number_unsigned
    bool boolean = false;     // boolean

    bool Present() const { return kind != ordered_json::value_t::discarded; }
    bool IsInteger() const
    {
        return kind == ordered_json::value_t::number_integer || kind == ordered_json::value_t::number_unsigned;
    }
};

// The keys a store line can carry. kvEntries holds the string members of
// the "kv" object; a member whose last value is not a string is absent.
// It has the type of AssetRecord::kv, so it moves into the record.
struct LineFields
{
    LineField format, version, contentVersion;
    LineField redirectFrom, redirectTo, folderRule, ship, guid, deleted, path, type, missing, kv;
    decltype(AssetRecord::kv) kvEntries;
};

// SAX handler that reads one store line into LineFields, without a DOM.
// The nlohmann SAX interface sets the method names. It skips unknown keys
// and nested content, and keeps the error text of a syntax error.
class LineReader
{
  public:
    LineFields fields;
    std::string parseError;

    bool null() { return Value(ordered_json::value_t::null); }
    bool boolean(bool value)
    {
        if (m_Field != nullptr && m_Depth == 1)
            m_Field->boolean = value;
        return Value(ordered_json::value_t::boolean);
    }
    bool number_integer(ordered_json::number_integer_t value)
    {
        if (m_Field != nullptr && m_Depth == 1)
            m_Field->integer = value;
        return Value(ordered_json::value_t::number_integer);
    }
    bool number_unsigned(ordered_json::number_unsigned_t value)
    {
        if (m_Field != nullptr && m_Depth == 1)
            m_Field->integer = static_cast<std::int64_t>(value);
        return Value(ordered_json::value_t::number_unsigned);
    }
    bool number_float(ordered_json::number_float_t, const ordered_json::string_t&)
    {
        return Value(ordered_json::value_t::number_float);
    }
    bool string(ordered_json::string_t& value)
    {
        if (m_Field != nullptr && m_Depth == 1)
            m_Field->text = value;
        else if (m_InKv && m_Depth == 2 && !m_KvKey.empty())
            fields.kvEntries[m_KvKey] = value;
        return Value(ordered_json::value_t::string);
    }
    bool binary(ordered_json::binary_t&) { return Value(ordered_json::value_t::binary); }
    bool start_object(std::size_t)
    {
        Value(ordered_json::value_t::object);
        ++m_Depth;
        return true;
    }
    bool start_array(std::size_t)
    {
        Value(ordered_json::value_t::array);
        ++m_Depth;
        return true;
    }
    bool end_object() { return EndContainer(); }
    bool end_array() { return EndContainer(); }
    bool key(ordered_json::string_t& name)
    {
        if (m_Depth == 1 && m_RootIsObject)
            m_Field = FieldFor(name);
        else if (m_InKv && m_Depth == 2)
            m_KvKey = name;
        return true;
    }
    bool parse_error(std::size_t, const std::string&, const ordered_json::exception& error)
    {
        parseError = error.what();
        return false;
    }

  private:
    LineField* FieldFor(const std::string& name)
    {
        static constexpr std::pair<std::string_view, LineField LineFields::*> kKeys[] = {
            {"format", &LineFields::format}, {"version", &LineFields::version},
            {"content_version", &LineFields::contentVersion},
            {"redirect_from", &LineFields::redirectFrom}, {"redirect_to", &LineFields::redirectTo},
            {"folder_rule", &LineFields::folderRule}, {"ship", &LineFields::ship},
            {"guid", &LineFields::guid}, {"deleted", &LineFields::deleted}, {"path", &LineFields::path},
            {"type", &LineFields::type}, {"missing", &LineFields::missing}, {"kv", &LineFields::kv},
        };
        for (const auto& [keyName, member] : kKeys)
        {
            if (name == keyName)
                return &(fields.*member);
        }
        return nullptr;
    }

    // Records the type of a value. The event of a string or a number stores
    // its payload first. The last occurrence of a key sets its field, and a
    // kv member whose last value is not a string is erased.
    bool Value(ordered_json::value_t kind)
    {
        if (m_Depth == 0)
        {
            m_RootIsObject = kind == ordered_json::value_t::object;
        }
        else if (m_Depth == 1 && m_Field != nullptr)
        {
            m_Field->kind = kind;
            if (kind != ordered_json::value_t::string)
                m_Field->text.clear();
            if (m_Field == &fields.kv)
            {
                fields.kvEntries.clear();
                m_InKv = kind == ordered_json::value_t::object;
            }
        }
        else if (m_InKv && m_Depth == 2 && kind != ordered_json::value_t::string)
        {
            fields.kvEntries.erase(m_KvKey);
        }
        return true;
    }

    bool EndContainer()
    {
        --m_Depth;
        if (m_Depth == 1)
            m_InKv = false;
        return true;
    }

    LineField* m_Field = nullptr; // the field of the current top-level key
    std::string m_KvKey;          // the current key inside "kv"
    int m_Depth = 0;              // containers open
    bool m_RootIsObject = false;
    bool m_InKv = false;          // the container open at depth 2 is "kv"
};

// The field's string. A field of another type throws the type_error that
// get<std::string>() throws on a DOM value, so the error text is the same.
static std::string& RequireString(LineField& field)
{
    if (field.kind != ordered_json::value_t::string)
        (void)ordered_json(field.kind).get<std::string>();
    return field.text;
}

// Returns the format version declared by the line (2+) or 0 if not a header.
static int TryParseFormatHeader(const LineFields& fields)
{
    if (fields.format.kind != ordered_json::value_t::string)
        return 0;
    // Accept both the project-DB ("assetdb") and Package-mount manifest
    // ("assetmanifest") format strings — they share the same line-format
    // shape (header + asset/redirect records). Phase 6 generators write
    // "assetmanifest"; the project-mount writer in this same TU still
    // emits "assetdb".
    if (fields.format.text != "assetdb" && fields.format.text != "assetmanifest")
        return 0;
    if (!fields.version.IsInteger())
        return 0;
    return static_cast<int>(fields.version.integer);
}

static bool ParseBool(const LineField& field, bool& out)
{
    if (field.kind == ordered_json::value_t::boolean)
    {
        out = field.boolean;
        return true;
    }
    if (field.IsInteger())
    {
        out = static_cast<int>(field.integer) != 0;
        return true;
    }
    return false;
}

static AssetType ParseAssetType(const LineField& field)
{
    if (field.kind == ordered_json::value_t::string)
    {
        // The writer emits AssetTypeToString(); parse with its exact inverse so
        // every type the store can write reads back as itself. A programmable
        // type id that is not a built-in name stays Unknown here — r.typeId
        // preserves the string for the type registry to resolve.
        return AssetTypeFromString(field.text);
    }

    if (field.IsInteger())
    {
        return static_cast<AssetType>(static_cast<int>(field.integer));
    }

    return AssetType::Unknown;
}

// Per-line parse output. Holds the parsed-but-not-merged classification
// of a single JSONL line so the JSON-parse step can be parallelized
// across chunks while the merge into m_Assets/m_PathToGuid stays
// sequential (preserving last-write-wins ordering).
struct ParsedLine
{
    enum class Kind
    {
        Skipped,        // empty / comment
        NoRow,          // unrecognized, or parseError says why
        FormatHeader,
        AssetUpsert,
        AssetDelete,
        RedirectUpsert,
        RedirectDelete,
        FolderShipRuleSet,
        FolderShipRuleClear,
        FolderShipRuleUnreadable,
        MergeMarker,
    };
    Kind kind = Kind::Skipped;
    int formatVersion = 0;        // FormatHeader only
    std::string contentVersion;   // FormatHeader only; empty when it has none, or one that is no text
    AssetRecord asset;            // AssetUpsert / AssetDelete (Delete uses guid only)
    GUID redirectFrom;            // Redirect*
    GUID redirectTo;              // RedirectUpsert
    FolderShipRuleRecord folderShipRule; // FolderShipRule* (Clear uses folder only)
    std::string unreadableText;   // FolderShipRuleUnreadable: the trimmed line
    size_t lineNo = 0;
    std::string parseError;       // populated when JSON parse threw
};

// "line 12 (what is wrong)" for a line that is no row.
static std::string DescribeBrokenLine(const ParsedLine& line)
{
    if (line.parseError.empty())
        return std::format("line {} (no valid GUID, or no path beside it)", line.lineNo);
    // The parser's text starts with its own name for the error and, in a syntax error, with a line number inside the
    // one line that it got.
    std::string_view reason = line.parseError;
    if (const size_t end = reason.find("] "); end != std::string_view::npos)
        reason.remove_prefix(end + 2);
    constexpr std::string_view kPlace = "parse error at line 1, ";
    if (reason.starts_with(kPlace))
        reason.remove_prefix(kPlace.size());
    return std::format("line {} ({})", line.lineNo, reason);
}

// Trim trailing CR/LF and leading whitespace. Returns the trimmed view.
// Does NOT allocate — pure span manipulation on the input bytes.
static std::string_view TrimLineForParse(std::string_view line)
{
    while (!line.empty() && (line.back() == '\r' || line.back() == '\n'))
        line.remove_suffix(1);
    size_t i = 0;
    while (i < line.size() && (line[i] == ' ' || line[i] == '\t'))
        ++i;
    return line.substr(i);
}

// A folder ship rule names a folder under the asset root: not rooted, no ".." segment.
static bool IsFolderUnderRoot(std::string_view canonicalFolder)
{
    if (AssetPaths::IsAbsoluteStorePath(canonicalFolder))
        return false;
    for (const auto segment : std::views::split(canonicalFolder, '/'))
    {
        if (std::string_view(segment.begin(), segment.end()) == "..")
            return false;
    }
    return true;
}

// A line that names a folder ship rule but holds no valid one stays as text, so a snapshot keeps it
// and the export can name it. A load conflict would make every save rewrite the file.
static void MarkUnreadableFolderShipRule(ParsedLine& out, std::string_view trimmed)
{
    out.kind = ParsedLine::Kind::FolderShipRuleUnreadable;
    out.unreadableText = std::string(trimmed);
    out.parseError.clear();
}

// Parse one JSONL line into a ParsedLine. Pure function — no shared
// state, safe to call concurrently from multiple threads.
static ParsedLine ParseJsonlLine(std::string_view rawLine, size_t lineNo)
{
    ParsedLine out;
    out.lineNo = lineNo;

    const std::string_view trimmed = TrimLineForParse(rawLine);
    if (trimmed.empty() || trimmed.front() == '#')
        return out;  // Skipped
    if (IsConflictMarker(trimmed))
    {
        out.kind = ParsedLine::Kind::MergeMarker;
        return out;
    }
    out.kind = ParsedLine::Kind::NoRow; // until the line proves to be a row
    const bool namesFolderShipRule = trimmed.find("\"folder_rule\"") != std::string_view::npos;

    try
    {
        LineReader reader;
        if (!ordered_json::sax_parse(trimmed.begin(), trimmed.end(), &reader))
        {
            out.parseError = std::move(reader.parseError);
            if (namesFolderShipRule)
                MarkUnreadableFolderShipRule(out, trimmed);
            return out;
        }
        LineFields& fields = reader.fields;

        // Format header (v2+).
        if (int v = TryParseFormatHeader(fields); v > 0)
        {
            out.kind = ParsedLine::Kind::FormatHeader;
            out.formatVersion = v;
            out.contentVersion = std::move(fields.contentVersion.text);
            return out;
        }

        // Folder ship rule (set, or clear via an empty "ship"). The root folder is "".
        if (fields.folderRule.Present() || fields.ship.Present())
        {
            if (fields.folderRule.kind != ordered_json::value_t::string ||
                fields.ship.kind != ordered_json::value_t::string)
            {
                MarkUnreadableFolderShipRule(out, trimmed);
                return out;
            }
            out.folderShipRule.folder = AssetPaths::CanonicalizeStorePath(std::move(fields.folderRule.text));
            if (!IsFolderUnderRoot(out.folderShipRule.folder))
            {
                MarkUnreadableFolderShipRule(out, trimmed);
                return out;
            }
            out.folderShipRule.ship = std::move(fields.ship.text);
            out.kind = out.folderShipRule.ship.empty() ? ParsedLine::Kind::FolderShipRuleClear
                                                       : ParsedLine::Kind::FolderShipRuleSet;
            return out;
        }

        // Redirect record (upsert or delete via empty redirect_to).
        if (fields.redirectFrom.Present() && fields.redirectTo.Present())
        {
            GUID from(RequireString(fields.redirectFrom));
            if (from.IsNull())
                return out;
            const std::string& toStr = RequireString(fields.redirectTo);
            out.redirectFrom = from;
            if (toStr.empty())
            {
                out.kind = ParsedLine::Kind::RedirectDelete;
                return out;
            }
            GUID to(toStr);
            if (to.IsNull())
                return out;
            out.redirectTo = to;
            out.kind = ParsedLine::Kind::RedirectUpsert;
            return out;
        }

        // Asset delete record (v2): {"guid": ..., "deleted": true}
        bool deletedFlag = false;
        if (fields.guid.Present() && ParseBool(fields.deleted, deletedFlag) && deletedFlag)
        {
            GUID g(RequireString(fields.guid));
            if (g.IsNull())
                return out;
            out.asset.guid = g;
            out.kind = ParsedLine::Kind::AssetDelete;
            return out;
        }

        // Asset upsert (must have guid + path).
        if (!fields.guid.Present() || !fields.path.Present())
            return out;

        AssetRecord& r = out.asset;
        r.guid = GUID(RequireString(fields.guid));
        if (r.guid.IsNull())
            return out;
        r.path = AssetStore_TextJsonl::NormalizeCanonicalPath(std::move(RequireString(fields.path)));
        r.type = ParseAssetType(fields.type);
        if (fields.type.kind == ordered_json::value_t::string)
            r.typeId = std::move(fields.type.text);
        if (r.typeId.empty())
            r.typeId = AssetTypeToString(r.type);
        (void)ParseBool(fields.missing, r.missing);
        if (fields.kv.kind == ordered_json::value_t::object)
            r.kv = std::move(fields.kvEntries);

        out.kind = ParsedLine::Kind::AssetUpsert;
        return out;
    }
    catch (const std::exception& e)
    {
        out.parseError = e.what();
        if (namesFolderShipRule)
            MarkUnreadableFolderShipRule(out, trimmed);
        return out;
    }
}

// Sequential merge of one parsed line into the in-memory store. Caller
// holds the AssetStore_TextJsonl mutex. detectedVersion is updated when
// a FormatHeader is seen and gates v1/v2 conflict semantics for
// subsequent records. Both single- and parallel-load paths use this so
// merge ordering is identical between them. It takes an admitted record
// out of pl.
//
// Absolute-path upserts violate the canonical-relative contract and are
// quarantined instead of admitted: they never reach the live maps, so
// they can't hydrate the registry, be re-fingerprinted, or be journaled
// back (no tombstone churn in the on-disk file). Replay stays
// last-write-wins across the quarantine boundary — an absolute upsert
// supersedes an earlier relative row for the same GUID and vice versa,
// and a delete erases from both sides.
//
// Path keys are folded (AssetPaths::FoldStorePathKey), so a case-variant of a
// path already claimed is the SAME key. Replay arbitrates such a collision the
// way runtime writes do (CommitRecordLocked): the later line wins and the
// displaced record is evicted — but it is handed to `displaced` rather than
// dropped, because content may still reference the evicted GUID and the mount
// owes it a redirect.
static void ApplyParsedLine(
    ParsedLine& pl,
    FastHashMap<GUID, AssetRecord>& assets,
    FastHashMap<std::string, GUID>& pathToGuid,
    FastHashMap<GUID, GUID>& redirects,
    FlatMap<std::string, FolderShipRuleRecord>& folderShipRules,
    std::vector<std::string>& unreadableFolderShipRules,
    FastHashMap<GUID, AssetRecord>& quarantined,
    FastHashMap<GUID, AssetRecord>& displaced,
    std::vector<std::string>& loadConflicts,
    int& detectedVersion,
    std::optional<std::string>& contentVersion,
    const std::filesystem::path& filePath)
{
    if (!pl.parseError.empty())
    {
        Logger::Log::Warning("AssetStore_TextJsonl: failed to parse line {} in '{}': {}",
                             pl.lineNo, PathToUtf8(filePath), pl.parseError);
        loadConflicts.push_back("Parse error at line " + std::to_string(pl.lineNo) + ": " + pl.parseError);
        return;
    }

    switch (pl.kind)
    {
    case ParsedLine::Kind::Skipped:
    case ParsedLine::Kind::NoRow:
        return;

    case ParsedLine::Kind::FormatHeader:
        detectedVersion = pl.formatVersion;
        // A merge can leave the format lines of both sides. Then no version is true for all rows.
        contentVersion = !contentVersion || *contentVersion == pl.contentVersion ? std::move(pl.contentVersion) : "";
        return;

    case ParsedLine::Kind::MergeMarker:
        loadConflicts.push_back("Merge marker at line " + std::to_string(pl.lineNo));
        return;

    case ParsedLine::Kind::RedirectDelete:
        redirects.erase(pl.redirectFrom);
        return;

    case ParsedLine::Kind::FolderShipRuleSet:
    {
        const std::string key = AssetPaths::FoldStorePathKey(pl.folderShipRule.folder);
        folderShipRules.InsertOrAssign(key, std::move(pl.folderShipRule));
        return;
    }

    case ParsedLine::Kind::FolderShipRuleClear:
        folderShipRules.Erase(AssetPaths::FoldStorePathKey(pl.folderShipRule.folder));
        return;

    case ParsedLine::Kind::FolderShipRuleUnreadable:
        unreadableFolderShipRules.push_back(std::move(pl.unreadableText));
        return;

    case ParsedLine::Kind::RedirectUpsert:
    {
        // v1: each from-guid expected once → conflict on disagreement, keep first.
        // v2: last-write-wins.
        if (detectedVersion <= 1)
        {
            auto it = redirects.find(pl.redirectFrom);
            if (it != redirects.end() && it->second != pl.redirectTo)
            {
                loadConflicts.push_back("Redirect conflict at line " + std::to_string(pl.lineNo) +
                                        ": from " + pl.redirectFrom.ToString() + " maps to multiple targets");
                return;
            }
        }
        redirects[pl.redirectFrom] = pl.redirectTo;
        return;
    }

    case ParsedLine::Kind::AssetDelete:
    {
        quarantined.erase(pl.asset.guid);
        // A tombstone for a displaced GUID retires it for good: the journal
        // already carries whatever redirect a previous mount emitted.
        displaced.erase(pl.asset.guid);
        auto itA = assets.find(pl.asset.guid);
        if (itA != assets.end())
        {
            if (!itA->second.path.empty())
            {
                auto itP = pathToGuid.find(AssetPaths::FoldStorePathKey(itA->second.path));
                if (itP != pathToGuid.end() && itP->second == pl.asset.guid)
                    pathToGuid.erase(itP);
            }
            assets.erase(itA);
        }
        return;
    }

    case ParsedLine::Kind::AssetUpsert:
    {
        AssetRecord& r = pl.asset;
        if (AssetPaths::IsAbsoluteStorePath(r.path))
        {
            // Contract violation: quarantine, and retire any live row this
            // write supersedes (last-write-wins).
            auto itLive = assets.find(r.guid);
            if (itLive != assets.end())
            {
                if (!itLive->second.path.empty())
                {
                    auto itOld = pathToGuid.find(AssetPaths::FoldStorePathKey(itLive->second.path));
                    if (itOld != pathToGuid.end() && itOld->second == r.guid)
                        pathToGuid.erase(itOld);
                }
                assets.erase(itLive);
            }
            quarantined[r.guid] = r;
            return;
        }
        // A relative upsert supersedes any quarantined row for this GUID
        // (the on-disk shape a mount-time repair appends).
        quarantined.erase(r.guid);
        // This GUID is being written, so it is not a displaced casualty —
        // whatever evicted it earlier in the journal has been superseded.
        displaced.erase(r.guid);
        std::string pathKey = AssetPaths::FoldStorePathKey(r.path);
        const GUID guid = r.guid;
        if (detectedVersion >= 2)
        {
            // Last-write-wins. Drop the old path index entry if the key changed.
            auto itGuidV2 = assets.find(r.guid);
            if (itGuidV2 != assets.end() && !itGuidV2->second.path.empty())
            {
                const std::string oldKey = AssetPaths::FoldStorePathKey(itGuidV2->second.path);
                if (oldKey != pathKey)
                {
                    auto itOld = pathToGuid.find(oldKey);
                    if (itOld != pathToGuid.end() && itOld->second == r.guid)
                        pathToGuid.erase(itOld);
                }
            }
            // Path-key uniqueness: evict whoever held this key under another
            // GUID, and report it so the mount can redirect rather than orphan
            // its references.
            if (!pathKey.empty())
            {
                auto itP = pathToGuid.find(pathKey);
                if (itP != pathToGuid.end() && itP->second != r.guid)
                {
                    if (auto itOther = assets.find(itP->second); itOther != assets.end())
                    {
                        displaced[itOther->first] = itOther->second;
                        assets.erase(itOther);
                    }
                }
            }
            assets[guid] = std::move(r);
            if (!pathKey.empty())
                pathToGuid[std::move(pathKey)] = guid;
            return;
        }

        // v1 conflict-warn semantics: each GUID/path expected once; keep first.
        auto itGuid = assets.find(r.guid);
        if (itGuid != assets.end())
        {
            if (!itGuid->second.path.empty() && !r.path.empty() && itGuid->second.path != r.path)
            {
                loadConflicts.push_back("GUID conflict at line " + std::to_string(pl.lineNo) +
                                        ": " + r.guid.ToString() + " maps to multiple paths ('" +
                                        itGuid->second.path + "' vs '" + r.path + "')");
            }
            for (const auto& kv : r.kv)
            {
                auto itExisting = itGuid->second.kv.find(kv.first);
                if (itExisting == itGuid->second.kv.end())
                    itGuid->second.kv[kv.first] = kv.second;
                else if (itExisting->second != kv.second)
                    loadConflicts.push_back("KV conflict for GUID " + r.guid.ToString() +
                                            " key '" + kv.first + "' at line " + std::to_string(pl.lineNo));
            }
            return;
        }

        if (!pathKey.empty())
        {
            auto itPath = pathToGuid.find(pathKey);
            if (itPath != pathToGuid.end() && itPath->second != r.guid)
            {
                loadConflicts.push_back("Path conflict at line " + std::to_string(pl.lineNo) +
                                        ": '" + r.path + "' maps to multiple GUIDs (" +
                                        itPath->second.ToString() + " vs " + r.guid.ToString() + ")");
                // v1 keeps the first claimant, so this row is the casualty —
                // report it so the mount redirects it onto the survivor.
                displaced[r.guid] = r;
                return;
            }
        }

        assets[guid] = std::move(r);
        if (!pathKey.empty())
            pathToGuid[std::move(pathKey)] = guid;
        return;
    }
    }
}

} // namespace

std::string AssetStore_TextJsonl::NormalizeCanonicalPath(std::string s)
{
    // Forwards to the AssetCore helper. Kept as a static method for now to
    // avoid churning every call site (registry, reconciler, internal store
    // ops); new code should call AssetPaths::CanonicalizeStorePath directly.
    return AssetPaths::CanonicalizeStorePath(std::move(s));
}

AssetStore_TextJsonl::AssetStore_TextJsonl(JobSystem::WorkStealingThreadPool* parsePool) : m_ParsePool(parsePool)
{
}

// On a disk with a clock of whole seconds a second write within one second leaves the time as it was, so the text is
// compared for this long.
static constexpr std::chrono::seconds kCoarseClockTime{2};
static constexpr std::chrono::milliseconds kContentCompareInterval{250};

bool AssetStore_TextJsonl::HasCoarseTime(const SeenFile& seen)
{
    constexpr int64_t kTicksPerSecond =
        std::filesystem::file_time_type::period::den / std::filesystem::file_time_type::period::num;
    return seen.Facts && seen.Facts->WriteTime % kTicksPerSecond == 0;
}

void AssetStore_TextJsonl::KeepContentHashOnCoarseClock(SeenFile& seen, std::string_view text)
{
    if (!HasCoarseTime(seen))
        return;
    seen.ContentHash = Hashing::Fnv1a64(text);
    seen.NextContentCompare = std::chrono::steady_clock::now();
    seen.CompareContentUntil = seen.NextContentCompare + kCoarseClockTime;
}

bool AssetStore_TextJsonl::LoadFromFile(const std::filesystem::path& filePath, std::string* outError)
{
    std::lock_guard<std::mutex> fileLock(m_FileMutex);
    const bool isLoaded = LoadFromFileUnlocked(filePath, outError);
    std::lock_guard<std::mutex> lk(m_Mutex);
    if (!m_CutLastLine.empty() && m_SeenFile.State != StoreFileState::BrokenLine)
        Logger::Log::Warning("[AssetStore] '{}' ends in the middle of a line, as after a save that stopped. The line is "
                             "dropped, and the next save writes the file without it: {}",
                             PathToUtf8(filePath), m_CutLastLine);
    return isLoaded;
}

bool AssetStore_TextJsonl::IsFileOfNewerVersion(const std::filesystem::path& filePath)
{
    String text;
    if (!ReadFileTextShared(filePath, text))
        return false;
    for (const auto part : std::views::split(std::string_view(text), '\n'))
    {
        const std::string_view line(part.begin(), part.end());
        if (line.find("\"format\"") != std::string_view::npos && ParseJsonlLine(line, 0).formatVersion > kFormatVersion)
            return true;
    }
    return false;
}

std::string AssetStore_TextJsonl::DescribeNewerVersion(const std::filesystem::path& filePath)
{
    return std::format("'{}' was saved by a newer version of the engine. Update the engine, or load the page again "
                       "when the editor runs in a browser, then open the project again. Nothing was changed.",
                       PathToUtf8(filePath));
}

void AssetStore_TextJsonl::ResetLocked()
{
    m_Assets.clear();
    m_PathToGuid.clear();
    m_RemovedRows.clear();
    m_RemovedPathToGuid.clear();
    m_Redirects.clear();
    m_RedirectIndexStale = true;
    m_LoadConflicts.clear();
    m_LoadQuarantined.clear();
    m_DisplacedRecords.clear();
    m_Unsaved = {};
    m_WrittenRemovals.clear();
    m_FileChanges = {};
    m_FolderShipRules.Clear();
    m_UnreadableFolderShipRules.clear();
    m_ContentVersion.clear();
    m_SeenFile = {};
    m_CutLastLine.clear();
    m_AppendsSinceCompaction = 0;
    m_LastCompactionTime = std::chrono::steady_clock::time_point{};
}

bool AssetStore_TextJsonl::LoadFromFileUnlocked(const std::filesystem::path& filePath, std::string* outError)
{
    std::lock_guard<std::mutex> lk(m_Mutex);
    ResetLocked();
    m_SeenFile.Path = filePath;

    // Read the entire file into a single buffer in one shot. This wins
    // back the per-line allocations std::getline used to do, lets us
    // hand string_views to the JSON parser, and is a precondition for
    // the parallel parse path below.
    m_SeenFile.Facts = FileSystem::ReadFileFacts(filePath);
    String buffer;
    const OptionalFileRead read = ReadOptionalFileText(filePath, buffer);
    if (read == OptionalFileRead::Absent)
    {
        m_SeenFile.Facts.reset();
        return true; // empty store is ok
    }
    if (read == OptionalFileRead::Unreadable)
    {
        if (outError)
            *outError = "Failed to open asset database: " + PathToUtf8(filePath);
        return false;
    }

    // Facts that moved during the read belong to a write in progress, so the text can be a part of the file.
    const bool changedDuringRead = FileSystem::ReadFileFacts(filePath) != m_SeenFile.Facts;
    KeepContentHashOnCoarseClock(m_SeenFile, buffer);

    // Build a single pass of (begin, end) line offsets. Cheap — one
    // linear scan over the buffer, no allocations beyond the offsets
    // vector itself.
    std::vector<std::pair<size_t, size_t>> lineSpans;
    lineSpans.reserve(buffer.size() / 64);  // rough average line length guess
    // Some text editors write this mark at the start of a file that a person corrects.
    constexpr std::string_view kByteOrderMark = "\xEF\xBB\xBF";
    const bool hasByteOrderMark = buffer.starts_with(kByteOrderMark);
    {
        size_t lineBegin = hasByteOrderMark ? kByteOrderMark.size() : 0;
        for (size_t i = lineBegin; i < buffer.size(); ++i)
        {
            if (buffer[i] == '\n')
            {
                lineSpans.emplace_back(lineBegin, i);
                lineBegin = i + 1;
            }
        }
        if (lineBegin < buffer.size())
            lineSpans.emplace_back(lineBegin, buffer.size());
    }

    // F.7: parallelize the JSON-parse stage for large files on the parse pool.
    // ParseJsonlLine is pure, so lines parse concurrently. The merge into
    // m_Assets etc. stays sequential to preserve last-write-wins ordering. The
    // threshold keeps the fork's overhead off small projects.
    constexpr size_t kParallelLineThreshold = 4000;
    int detectedVersion = 1;
    int highestVersion = 1; // a merge can leave the format lines of two versions
    std::optional<std::string> contentVersion;

    // GUID-keyed during replay so last-write-wins holds across the
    // quarantine boundary; drained into m_LoadQuarantined below.
    FastHashMap<GUID, AssetRecord> quarantined;

    // Records evicted by a later line claiming their path key. GUID-keyed for
    // the same reason: a record that is displaced and then rewritten later in
    // the journal is not a casualty. Drained into m_DisplacedRecords below.
    FastHashMap<GUID, AssetRecord> displaced;

    // Journal debt already on disk. Replayed record lines minus the live state
    // they collapse to is what compaction would reclaim, and the threshold has
    // to see it or a session that appends a handful of lines and exits can never
    // reach it — which is how the file grows without bound across sessions.
    size_t journalRecordLines = 0;
    bool hasMergeMarkers = false;
    size_t brokenLineNo = 0; // the first one
    bool isLastLineBroken = false;

    // Applies one line in file order.
    const auto apply = [&](ParsedLine& pl)
    {
        isLastLineBroken = pl.kind == ParsedLine::Kind::NoRow;
        highestVersion = std::max(highestVersion, pl.formatVersion);
        if (pl.kind == ParsedLine::Kind::MergeMarker)
            hasMergeMarkers = true;
        else if (pl.kind != ParsedLine::Kind::Skipped && pl.kind != ParsedLine::Kind::NoRow &&
                 pl.kind != ParsedLine::Kind::FormatHeader)
            ++journalRecordLines;
        if (isLastLineBroken && brokenLineNo == 0)
        {
            brokenLineNo = pl.lineNo;
            m_SeenFile.BrokenLine = DescribeBrokenLine(pl);
        }
        ApplyParsedLine(pl, m_Assets, m_PathToGuid, m_Redirects, m_FolderShipRules, m_UnreadableFolderShipRules,
                        quarantined, displaced, m_LoadConflicts, detectedVersion, contentVersion, filePath);
    };

    if (!m_ParsePool || lineSpans.size() < kParallelLineThreshold)
    {
        // Single-threaded path: parse + apply each line in order.
        for (size_t idx = 0; idx < lineSpans.size(); ++idx)
        {
            const auto [b, e] = lineSpans[idx];
            const std::string_view raw(buffer.data() + b, e - b);
            ParsedLine pl = ParseJsonlLine(raw, idx + 1);
            apply(pl);
        }
    }
    else
    {
        // Parallel path: parse every line into its own slot, then apply the
        // slots in line order on this thread.
        std::vector<ParsedLine> parsed(lineSpans.size());
        JobSystem::ParallelFor(m_ParsePool, lineSpans.size(),
            [&buffer, &lineSpans, &parsed](size_t begin, size_t end) {
                for (size_t idx = begin; idx < end; ++idx)
                {
                    const auto [b, e] = lineSpans[idx];
                    parsed[idx] = ParseJsonlLine(std::string_view(buffer.data() + b, e - b), idx + 1);
                }
            },
            kParallelLineThreshold / 4);

        for (ParsedLine& pl : parsed)
            apply(pl);
    }

    if (highestVersion > kFormatVersion)
    {
        SeenFile seen = std::move(m_SeenFile);
        ResetLocked();
        m_SeenFile = std::move(seen);
        m_SeenFile.State = changedDuringRead ? StoreFileState::Busy : StoreFileState::NewerVersion;
        if (outError)
            *outError = std::format("{} The file has version {}, and this engine knows version {}.",
                                    DescribeNewerVersion(filePath), highestVersion, kFormatVersion);
        return false;
    }

    m_LoadQuarantined.reserve(quarantined.size());
    for (auto& entry : quarantined)
        m_LoadQuarantined.push_back(std::move(entry.second));

    // Journal-silent, exactly like the quarantine drain: the displaced rows
    // stay on disk until a compaction rewrites them away, so a store whose
    // mount never runs the merge pass (read-only manifest) is left
    // byte-identical. The redirect the merge pass emits is what dirties it.
    // Not while a merge is open: the person can still take the side of the other row.
    if (!hasMergeMarkers)
    {
        m_DisplacedRecords.reserve(displaced.size());
        for (auto& entry : displaced)
            m_DisplacedRecords.push_back(std::move(entry.second));
    }

    m_SeenFile.LacksLastLineEnd = !buffer.empty() && buffer.back() != '\n';
    if (isLastLineBroken && m_SeenFile.LacksLastLineEnd)
        m_CutLastLine = buffer.substr(lineSpans.back().first);
    m_ContentVersion = contentVersion.value_or(std::string());
    m_SeenFile.FormatVersion = detectedVersion;
    m_SeenFile.HasLoadConflicts = !m_LoadConflicts.empty() || brokenLineNo != 0 || hasByteOrderMark;
    // Only the last line can be cut by a save that stopped. No person knows of that one, so the next save heals it.
    const bool isForAPerson = brokenLineNo != 0 && (m_CutLastLine.empty() || brokenLineNo != lineSpans.size());
    m_SeenFile.State = changedDuringRead ? StoreFileState::Busy
                       : isForAPerson    ? StoreFileState::BrokenLine
                       : hasMergeMarkers ? StoreFileState::Conflicted
                                         : StoreFileState::Read;
    // Debt is what a compaction would reclaim: replayed lines beyond the live
    // state they collapse to. A freshly compacted snapshot replays one line per
    // live record and so carries none.
    const size_t liveRecords =
        m_Assets.size() + m_Redirects.size() + m_FolderShipRules.Size() + m_UnreadableFolderShipRules.size();
    m_AppendsSinceCompaction =
        journalRecordLines > liveRecords ? journalRecordLines - liveRecords : 0;
    // Arm the wall-clock trigger from the load. It is guarded on a non-zero
    // last-compaction time, so leaving it default-constructed disables age-driven
    // compaction for the entire lifetime of any process that only ever appends.
    m_LastCompactionTime = std::chrono::steady_clock::now();
    return true;
}

std::vector<std::string> AssetStore_TextJsonl::GetLoadConflicts() const
{
    std::lock_guard<std::mutex> lk(m_Mutex);
    return m_LoadConflicts;
}

std::vector<AssetRecord> AssetStore_TextJsonl::GetLoadQuarantinedRecords() const
{
    std::lock_guard<std::mutex> lk(m_Mutex);
    return m_LoadQuarantined;
}

std::vector<AssetRecord> AssetStore_TextJsonl::TakeDisplacedRecords()
{
    std::lock_guard<std::mutex> lk(m_Mutex);
    std::vector<AssetRecord> out;
    out.swap(m_DisplacedRecords);
    return out;
}

bool AssetStore_TextJsonl::HasLoadConflicts() const
{
    std::lock_guard<std::mutex> lk(m_Mutex);
    return !m_LoadConflicts.empty();
}

void AssetStore_TextJsonl::SetCrossProcessWriteLockFile(std::filesystem::path lockFile)
{
    m_CrossProcessWriteLockFile = std::move(lockFile);
}

bool AssetStore_TextJsonl::IsOwnFile(const std::filesystem::path& filePath) const
{
    std::lock_guard<std::mutex> lk(m_Mutex);
    std::error_code sameFileError;
    return m_SeenFile.Path == filePath ||
           (!m_SeenFile.Path.empty() && std::filesystem::equivalent(filePath, m_SeenFile.Path, sameFileError));
}

StoreFileLook AssetStore_TextJsonl::SeenLookLocked(bool isChanged) const
{
    return {.State = m_SeenFile.State,
            .BrokenLine = m_SeenFile.State == StoreFileState::BrokenLine ? m_SeenFile.BrokenLine : std::string(),
            .Changed = isChanged};
}

bool AssetStore_TextJsonl::IsFileChanged(const std::filesystem::path& filePath)
{
    return IsOwnFile(filePath) && LookForChange(filePath, ContentCompare::AtInterval);
}

bool AssetStore_TextJsonl::LookForChange(const std::filesystem::path& filePath, ContentCompare compare)
{
    const std::optional<FileSystem::FileFacts> facts = FileSystem::ReadFileFacts(filePath);
    std::optional<uint64> seenHash;
    {
        std::lock_guard<std::mutex> lk(m_Mutex);
        if (m_SeenFile.IsReplaced || facts != m_SeenFile.Facts)
            return true;
        if (compare == ContentCompare::AtInterval && std::chrono::steady_clock::now() < m_SeenFile.NextContentCompare)
            return false;
        seenHash = m_SeenFile.ContentHash;
    }
    if (!seenHash)
        return false;

    String text;
    if (!ReadFileTextShared(filePath, text))
        return true;
    const bool isSame = Hashing::Fnv1a64(text) == *seenHash;
    std::lock_guard<std::mutex> lk(m_Mutex);
    // A save of this store ended during the read: its file is the seen one now.
    if (m_SeenFile.ContentHash != seenHash)
        return false;
    const auto now = std::chrono::steady_clock::now();
    m_SeenFile.IsReplaced = !isSame;
    m_SeenFile.NextContentCompare = now + kContentCompareInterval;
    if (isSame && now >= m_SeenFile.CompareContentUntil)
        m_SeenFile.ContentHash.reset();
    return !isSame;
}

void AssetStore_TextJsonl::SetSeenFileAfterWriteLocked(const std::filesystem::path& filePath, int64_t writtenSize)
{
    m_SeenFile = {};
    m_SeenFile.Path = filePath;
    m_SeenFile.FormatVersion = kFormatVersion;
    m_SeenFile.Facts = FileSystem::ReadFileFacts(filePath);
    // Another size: another program wrote after this store did, and the next look reads its rows.
    m_SeenFile.IsReplaced = !m_SeenFile.Facts || m_SeenFile.Facts->Size != writtenSize;
    String text;
    if (HasCoarseTime(m_SeenFile) && ReadFileTextShared(filePath, text))
        KeepContentHashOnCoarseClock(m_SeenFile, text);
}

uint64 AssetStore_TextJsonl::GetUnsavedRevision() const
{
    std::lock_guard<std::mutex> lk(m_Mutex);
    return m_UnsavedRevision;
}

void AssetStore_TextJsonl::KeepSavedAssetLocked(const GUID& guid)
{
    ++m_UnsavedRevision;
    if (m_Unsaved.Assets.contains(guid))
        return;
    const auto it = m_Assets.find(guid);
    m_Unsaved.Assets.emplace(guid, it != m_Assets.end() ? std::optional(it->second) : std::nullopt);
}

void AssetStore_TextJsonl::KeepSavedRedirectLocked(const GUID& from)
{
    ++m_UnsavedRevision;
    if (m_Unsaved.Redirects.contains(from))
        return;
    const auto it = m_Redirects.find(from);
    m_Unsaved.Redirects.emplace(from, it != m_Redirects.end() ? std::optional(it->second) : std::nullopt);
}

void AssetStore_TextJsonl::KeepSavedFolderShipRuleLocked(const std::string& key)
{
    ++m_UnsavedRevision;
    if (m_Unsaved.FolderShipRules.Contains(key))
        return;
    const FolderShipRuleRecord* rule = m_FolderShipRules.Find(key);
    m_Unsaved.FolderShipRules.InsertOrAssign(key, rule ? std::optional(*rule) : std::nullopt);
}

void AssetStore_TextJsonl::ForgetUndoneChangesLocked()
{
    std::erase_if(m_Unsaved.Assets, [this](const auto& change) {
        const auto it = m_Assets.find(change.first);
        return it == m_Assets.end() ? !change.second.has_value() : change.second == it->second;
    });
    std::erase_if(m_Unsaved.Redirects, [this](const auto& change) {
        const auto it = m_Redirects.find(change.first);
        return it == m_Redirects.end() ? !change.second.has_value() : change.second == it->second;
    });
    m_Unsaved.FolderShipRules.EraseIf([this](const std::string& key, const std::optional<FolderShipRuleRecord>& saved) {
        const FolderShipRuleRecord* rule = m_FolderShipRules.Find(key);
        return rule ? saved == *rule : !saved.has_value();
    });
    if (m_Unsaved.ContentVersion == m_ContentVersion)
        m_Unsaved.ContentVersion.reset();
}

// The unsaved changes that one save takes from a store. Unless the save marks them written, the destructor puts them
// back under the store's mutex, so a save that returns false or throws leaves its changes for the next one. The
// saved form of the failed save is the one that the file still has, so it replaces that of a later change.
class AssetStore_TextJsonl::DrainedChanges
{
  public:
    explicit DrainedChanges(AssetStore_TextJsonl& store) : m_Store(store) {}
    DrainedChanges(const DrainedChanges&) = delete;
    DrainedChanges& operator=(const DrainedChanges&) = delete;

    ~DrainedChanges()
    {
        if (m_Written)
            return;
        std::lock_guard<std::mutex> lk(m_Store.m_Mutex);
        for (auto& [guid, saved] : Changes.Assets)
            m_Store.m_Unsaved.Assets.insert_or_assign(guid, std::move(saved));
        for (const auto& [from, saved] : Changes.Redirects)
            m_Store.m_Unsaved.Redirects.insert_or_assign(from, saved);
        for (auto& [key, saved] : Changes.FolderShipRules)
            m_Store.m_Unsaved.FolderShipRules.InsertOrAssign(key, std::move(saved));
        if (Changes.ContentVersion)
            m_Store.m_Unsaved.ContentVersion = std::move(Changes.ContentVersion);
    }

    // Requires the store's mutex. A change made after the drain is unsaved again, so the next save writes it.
    void Drain()
    {
        m_Store.ForgetUndoneChangesLocked();
        std::swap(Changes, m_Store.m_Unsaved);
    }

    void MarkWritten() { m_Written = true; }

    UnsavedChanges Changes;

  private:
    AssetStore_TextJsonl& m_Store;
    bool m_Written = false;
};

namespace
{
// The lines that an append adds to a v2 file.
struct StoreDeltas
{
    std::vector<AssetRecord> UpsertedAssets;
    std::vector<GUID> DeletedAssets;
    std::vector<std::pair<GUID, GUID>> UpsertedRedirects;
    std::vector<GUID> DeletedRedirects;
    std::vector<GUID> TakenBackRemovals; // rows that are there again: their removal lines go out of the file

    size_t Count() const
    {
        return UpsertedAssets.size() + DeletedAssets.size() + UpsertedRedirects.size() + DeletedRedirects.size();
    }
    bool HasOnlyRemovals() const { return Count() == DeletedAssets.size(); }
};

// Every row of a store, for a whole v2 file.
struct StoreRows
{
    std::vector<AssetRecord> Assets;
    std::vector<std::pair<GUID, GUID>> Redirects;
    std::vector<FolderShipRuleRecord> FolderShipRules;
    std::vector<std::string> UnreadableFolderShipRules;
    std::string ContentVersion;
};

std::string DescribeChangeDuringSave(const std::filesystem::path& filePath)
{
    return "Another program changed the asset database during the save: " + PathToUtf8(filePath);
}

std::string LinesOf(const StoreDeltas& deltas)
{
    std::string lines;
    // Rough size estimate: typical record ~120 bytes; reserve to avoid
    // mid-build reallocs.
    lines.reserve(deltas.Count() * 128);
    // Section order is a crash-prefix invariant, not taste: replay
    // semantics are identical for any order (disjoint keyspaces), but a
    // torn append persists a PREFIX of these lines. Redirect upserts
    // must precede asset deletes so a heal-carrying flush (new record +
    // redirect old->new + old record delete) can never durably lose the
    // redirect while keeping the ghost's delete — that would resolve
    // the old GUID to nothing, permanently. Losing a suffix here is
    // always recoverable: ghost record + redirect is the interrupted
    // heal shape the reconcile's completion sweep finishes.
    for (const AssetRecord& r : deltas.UpsertedAssets)
    {
        lines += MakeAssetJsonCanonical(r).dump();
        lines += '\n';
    }
    for (const auto& rr : deltas.UpsertedRedirects)
    {
        lines += MakeRedirectJsonCanonical(rr.first, rr.second).dump();
        lines += '\n';
    }
    for (const GUID& g : deltas.DeletedAssets)
    {
        lines += MakeAssetDeleteJson(g).dump();
        lines += '\n';
    }
    for (const GUID& f : deltas.DeletedRedirects)
    {
        lines += MakeRedirectDeleteJson(f).dump();
        lines += '\n';
    }
    return lines;
}

// Appends `deltas` to the file, after a line end when its last line has none. `facts` are those of the file before.
// Returns the number of bytes written, or nullopt with the error.
std::optional<int64_t> AppendDeltas(const std::filesystem::path& filePath, const StoreDeltas& deltas,
                                    const FileSystem::FileFacts& facts, bool lacksLastLineEnd, std::string* outError)
{
    // Build the entire delta block in memory first, then write it as
    // a single ofstream::write call. This shrinks the torn-append
    // window (where the end of the process could leave the on-disk file
    // with a partially-written last line) from "between any two line
    // writes" to "during the kernel-flush of the single write call".
    // The next load drops such a line; this just reduces how often it has to.
    const std::string buffer = (lacksLastLineEnd ? "\n" : "") + LinesOf(deltas);

    std::filesystem::path extendedPath;
    std::ofstream out(FileSystem::SystemPathOf(filePath, extendedPath), std::ios::binary | std::ios::app);
    if (!out.is_open())
    {
        if (outError)
            *outError = "Failed to open asset database for append: " + PathToUtf8(filePath);
        return std::nullopt;
    }
    out.write(buffer.data(), static_cast<std::streamsize>(buffer.size()));
    out.flush();
    if (!out.good())
    {
        if (outError)
            *outError = "Failed while appending to asset database: " + PathToUtf8(filePath);
        // Take back what a full disk let through, so nobody finds a cut line. Not in a file that another program put
        // in place meanwhile.
        out.close();
        std::error_code ec;
        const std::optional<FileSystem::FileFacts> now = FileSystem::ReadFileFacts(filePath);
        if (now && now->Id == facts.Id && now->Size > facts.Size &&
            now->Size <= facts.Size + static_cast<int64_t>(buffer.size()))
            std::filesystem::resize_file(FileSystem::SystemPathOf(filePath, extendedPath),
                                         static_cast<std::uintmax_t>(facts.Size), ec);
        return std::nullopt;
    }
    return static_cast<int64_t>(buffer.size());
}

// The text of the file without the removal lines that `deltas` takes back, and with its lines at the end. Nullopt with
// the error when the file cannot be read or has no such line.
std::optional<String> TextWithoutRemovals(const std::filesystem::path& filePath, const StoreDeltas& deltas,
                                          std::string* outError)
{
    String text;
    if (!ReadFileTextShared(filePath, text))
    {
        if (outError)
            *outError = "Failed to read asset database: " + PathToUtf8(filePath);
        return std::nullopt;
    }
    FastHashSet<std::string> removals;
    for (const GUID& guid : deltas.TakenBackRemovals)
        removals.insert(MakeAssetDeleteJson(guid).dump() + "\n");
    // From the end: a line before the present row can remove the same GUID, and that one stays.
    for (size_t end = text.size(); end > 0 && !removals.empty();)
    {
        const size_t begin = end < 2 ? 0 : text.rfind('\n', end - 2) + 1; // npos + 1 is 0
        if (removals.erase(text.substr(begin, end - begin)) != 0)
            text.erase(begin, end - begin);
        end = begin;
    }
    if (!removals.empty())
    {
        if (outError)
            *outError = DescribeChangeDuringSave(filePath);
        return std::nullopt;
    }
    text += LinesOf(deltas);
    return text;
}

// Writes `rows` as a sorted v2 snapshot.
void WriteSnapshot(std::ostream& out, StoreRows& rows)
{
    // Comment header. LoadFromFile() will ignore these.
    out << "# GameEngine AssetDatabase.assetdb (authoritative)\n";
    out << "# Format: JSON Lines (one JSON object per line). Lines starting with '#' are comments.\n";
    out << "# v2 (append-only journal + compaction): first non-comment line is a {format,version} record.\n";
    out << "# Asset upsert:    {\"guid\":\"...\",\"path\":\"...\",\"type\":\"Texture\",\"missing\":false,\"kv\":{...}}\n";
    out << "# Asset delete:    {\"guid\":\"...\",\"deleted\":true}\n";
    out << "# Redirect upsert: {\"redirect_from\":\"...\",\"redirect_to\":\"...\"}\n";
    out << "# Redirect delete: {\"redirect_from\":\"...\",\"redirect_to\":\"\"}\n";
    out << "#\n";

    // First non-comment line: v2 format header.
    out << MakeFormatHeaderJson(rows.ContentVersion).dump() << "\n";

    // Use GUID::operator< (raw 16-byte compare) rather than comparing
    // guid.ToString() — the latter allocates two std::strings per comparison
    // and dominates the flush time in Debug builds (~2s for 1000 records).
    std::sort(rows.Assets.begin(), rows.Assets.end(),
              [](const AssetRecord& a, const AssetRecord& b)
              { return a.guid < b.guid; });
    std::sort(rows.Redirects.begin(), rows.Redirects.end(),
              [](const auto& a, const auto& b)
              { return a.first < b.first; });
    std::ranges::sort(rows.FolderShipRules, {}, &FolderShipRuleRecord::folder);

    for (const AssetRecord& r : rows.Assets)
        out << MakeAssetJsonCanonical(r).dump() << "\n";
    for (const auto& rr : rows.Redirects)
        out << MakeRedirectJsonCanonical(rr.first, rr.second).dump() << "\n";
    for (const FolderShipRuleRecord& rule : rows.FolderShipRules)
        out << MakeFolderShipRuleJson(rule.folder, rule.ship).dump() << "\n";
    for (const std::string& line : rows.UnreadableFolderShipRules)
        out << line << "\n";
}

// Writes `text`, or a snapshot of `rows` when there is none. Returns the size; a write that fails sets the state of
// `out`.
int64_t WriteStoreText(std::ostream& out, const std::optional<String>& text, StoreRows& rows)
{
    if (text)
        out << *text;
    else
        WriteSnapshot(out, rows);

    out.flush();
    return static_cast<int64_t>(static_cast<std::streamoff>(out.tellp()));
}
} // namespace

bool AssetStore_TextJsonl::SaveToFile(const std::filesystem::path& filePath, std::string* outError,
                                      StoreSaveWait wait)
{
    using Clock = std::chrono::high_resolution_clock;
    auto msElapsed = [](Clock::time_point t) {
        return std::chrono::duration<double, std::milli>(Clock::now() - t).count();
    };
    const auto refuse = [outError](std::string reason)
    {
        if (outError)
            *outError = std::move(reason);
        return false;
    };
    const auto tTotal = Clock::now();
    std::lock_guard<std::mutex> fileLock(m_FileMutex);

    // Ownership of a store file several processes can write: one writer at a
    // time, and whether the loser waits or retries is the caller's call. The
    // lock is taken BEFORE the changes are drained below, so a save that cannot
    // take it returns with every change still unsaved.
    std::optional<FileSystem::ScopedFileLock> crossProcessLock;
    if (!m_CrossProcessWriteLockFile.empty())
    {
        crossProcessLock.emplace(m_CrossProcessWriteLockFile,
                                 FileSystem::ScopedFileLock::Mode::Exclusive,
                                 wait == StoreSaveWait::WaitForPeers);
        if (!crossProcessLock->IsLocked())
            return refuse("Another process is writing the asset database: " + PathToUtf8(filePath) + " (" +
                          crossProcessLock->FailureReason() + ")");
    }

    bool isFirstFile = false;
    {
        std::lock_guard<std::mutex> lk(m_Mutex);
        isFirstFile = m_SeenFile.Path.empty();
    }
    const bool isOwnFile = isFirstFile || IsOwnFile(filePath);

    // Another program can write the file at any time, so its rows are joined
    // before this store writes. A store that publishes its first file replaces
    // what is there, except under the cross-process lock: a peer wrote it.
    if (isOwnFile && (!isFirstFile || crossProcessLock))
    {
        const StoreFileLook look = JoinFileChangesUnlocked(filePath, ContentCompare::Now);
        const StoreFileState state = look.State;
        if (state == StoreFileState::Busy)
            return refuse("The asset database could not be read, or another program writes it now: " +
                          PathToUtf8(filePath));
        if (state == StoreFileState::Conflicted || state == StoreFileState::BrokenLine ||
            state == StoreFileState::NewerVersion)
        {
            std::lock_guard<std::mutex> lk(m_Mutex);
            ForgetUndoneChangesLocked();
            if (state == StoreFileState::NewerVersion)
                return m_Unsaved.Empty() || refuse(DescribeNewerVersion(filePath));
            return m_Unsaved.Empty() ||
                   refuse((state == StoreFileState::BrokenLine
                               ? "The asset database is not complete. Correct " + look.BrokenLine + ": "
                               : "The asset database has merge markers. Delete them and keep the lines of both sides: ") +
                          PathToUtf8(filePath));
        }
        if (state == StoreFileState::Damaged && crossProcessLock)
            return refuse("The asset database, read again under its write lock, has no records or no format header "
                          "and is damaged: " + PathToUtf8(filePath));
    }

    // Decide compact-vs-append. The append branch only fires when:
    //   - this store's own file is a v2 file (a missing or damaged one has no version) that loaded without conflicts
    //   - there are changes to write, and none is a folder ship rule or the
    //     content version: only a snapshot writes those, so the rules stay
    //     sorted in the file and the version stays in its first line
    //   - the save only removes rows or takes removals back, or else the journal
    //     debt plus this flush stays under the compaction threshold and the time
    //     since the last compaction is under kCompactionMaxAge
    // With no changes and an own v2 file that loaded without conflicts, there is
    // nothing to do; otherwise the save falls through to a full v2 snapshot
    // (first-time-write, v1-upgrade, a missing or damaged file, another file).
    bool canAppend = false;
    bool lacksLastLineEnd = false;
    size_t projectedAppends = 0; // journal debt + the changes
    std::optional<FileSystem::FileFacts> seenFacts;
    StoreDeltas deltas;
    StoreRows rows;
    // Declared before the drain's lock so a throw inside it unlocks first;
    // restored on every exit that does not mark it written.
    DrainedChanges drained(*this);
    {
        std::lock_guard<std::mutex> lk(m_Mutex);
        // A save to another file leaves the changes for the own file.
        if (isOwnFile)
            drained.Drain();
        for (const auto& [guid, saved] : drained.Changes.Assets)
        {
            const auto it = m_Assets.find(guid);
            const auto removal = m_WrittenRemovals.find(guid);
            if (it == m_Assets.end())
                deltas.DeletedAssets.push_back(guid);
            else if (removal != m_WrittenRemovals.end() && removal->second == it->second)
                deltas.TakenBackRemovals.push_back(guid);
            else
                deltas.UpsertedAssets.push_back(it->second);
        }
        for (const auto& [from, saved] : drained.Changes.Redirects)
        {
            if (const auto it = m_Redirects.find(from); it != m_Redirects.end())
                deltas.UpsertedRedirects.emplace_back(from, it->second);
            else
                deltas.DeletedRedirects.push_back(from);
        }

        const bool isOwnV2File = isOwnFile && m_SeenFile.FormatVersion >= 2;
        // A line that is no row is a cut last line here. Only a rewrite removes it, or a byte order mark.
        if (drained.Changes.Empty() && isOwnV2File && !m_SeenFile.HasLoadConflicts)
        {
            drained.MarkWritten();
            return true;
        }

        const size_t threshold = m_CompactionThresholdOverride.value_or(kCompactionThreshold);
        const auto maxAge = m_CompactionMaxAgeOverride.value_or(
            std::chrono::duration_cast<std::chrono::steady_clock::duration>(kCompactionMaxAge));
        const auto now = std::chrono::steady_clock::now();
        const bool ageExceeded = (m_LastCompactionTime.time_since_epoch().count() != 0)
                              && (now - m_LastCompactionTime >= maxAge);
        projectedAppends = m_AppendsSinceCompaction + deltas.Count() - deltas.TakenBackRemovals.size();
        canAppend = isOwnV2File && !m_SeenFile.HasLoadConflicts && drained.Changes.FolderShipRules.Empty() &&
                    !drained.Changes.ContentVersion && !m_RewritesFileOnNextSave &&
                    (deltas.HasOnlyRemovals() || (projectedAppends < threshold && !ageExceeded));
        lacksLastLineEnd = m_SeenFile.LacksLastLineEnd;
        seenFacts = m_SeenFile.Facts;

        // Copied with the drain, so the snapshot holds the drained rows and no later change.
        if (!canAppend)
        {
            rows.Assets.reserve(m_Assets.size());
            for (const auto& kv : m_Assets)
                rows.Assets.push_back(kv.second);
            rows.Redirects.assign(m_Redirects.begin(), m_Redirects.end());
            for (const auto& [key, rule] : m_FolderShipRules)
                rows.FolderShipRules.push_back(rule);
            rows.UnreadableFolderShipRules = m_UnreadableFolderShipRules;
            rows.ContentVersion = m_ContentVersion;
        }
    }
    // The last moment before a write: rows that another program wrote since the join are read by the next save.
    const auto changedSinceJoin = [&]
    { return isOwnFile && !isFirstFile && FileSystem::ReadFileFacts(filePath) != seenFacts; };

    // Requires m_Mutex.
    const auto noteRemovals = [&]
    {
        if (!deltas.HasOnlyRemovals() || !canAppend)
            return m_WrittenRemovals.clear();
        for (const GUID& guid : deltas.TakenBackRemovals)
            m_WrittenRemovals.erase(guid);
        for (const GUID& guid : deltas.DeletedAssets)
            m_WrittenRemovals.insert_or_assign(guid, *drained.Changes.Assets.at(guid));
    };

    if (canAppend && deltas.TakenBackRemovals.empty())
    {
        const auto tAppend = Clock::now();
        if (changedSinceJoin())
            return refuse(DescribeChangeDuringSave(filePath));
        const std::optional<int64_t> appended = AppendDeltas(filePath, deltas, *seenFacts, lacksLastLineEnd, outError);
        if (!appended)
            return false;
        drained.MarkWritten();
        {
            std::lock_guard<std::mutex> lk(m_Mutex);
            m_AppendsSinceCompaction = projectedAppends;
            noteRemovals();
            SetSeenFileAfterWriteLocked(filePath, seenFacts->Size + *appended);
        }
        const double appendMs = msElapsed(tAppend);
        if (appendMs > 50.0 || deltas.Count() > 100)
        {
            Logger::Log::Debug(
                "[AssetStore] SaveToFile (append) '{}' {} deltas: {:.1f}ms",
                PathToUtf8(filePath.filename()), deltas.Count(), appendMs);
        }
        return true;
    }

    // Ensure directory exists.
    std::error_code ec;
    std::filesystem::create_directories(FileSystem::ExtendedLengthPath(filePath.parent_path()), ec);

    // The sort and the text are made outside the mutex, so they do not block RegisterAsset.
    const auto tWrite = Clock::now();
    const std::optional<String> text = canAppend ? TextWithoutRemovals(filePath, deltas, outError) : std::nullopt;
    if (canAppend && !text)
        return false;
    int64_t written = 0;
    double writeMs = 0.0;
    bool changed = false;
    std::string cause;
    const bool replaced = FileSystem::ReplaceFileContents(
        filePath, [&](std::ostream& out) { written = WriteStoreText(out, text, rows); }, &cause,
        [&]
        {
            writeMs = msElapsed(tWrite);
            changed = changedSinceJoin();
            return !changed;
        });
    if (changed)
        return refuse(DescribeChangeDuringSave(filePath));
    if (!replaced)
        return refuse("Failed to replace asset database '" + PathToUtf8(filePath) + "': " + cause);
    const double publishMs = msElapsed(tWrite) - writeMs;

    drained.MarkWritten();
    if (isOwnFile)
    {
        std::lock_guard<std::mutex> lk(m_Mutex);
        // After a snapshot the file is v2 and the journal is reset.
        m_AppendsSinceCompaction = canAppend ? projectedAppends : 0;
        if (!canAppend)
        {
            m_LastCompactionTime = std::chrono::steady_clock::now();
            m_RewritesFileOnNextSave = false;
        }
        noteRemovals();
        SetSeenFileAfterWriteLocked(filePath, written);
    }
    const double totalMs = msElapsed(tTotal);
    if (totalMs > 100.0)
    {
        Logger::Log::Info(
            "[AssetStore] SaveToFile ({}) '{}' {} records: {:.1f}ms (write {:.1f}ms, publish {:.1f}ms)",
            canAppend ? "removals taken back" : "compact", PathToUtf8(filePath.filename()),
            canAppend ? deltas.TakenBackRemovals.size() : rows.Assets.size(), totalMs, writeMs, publishMs);
    }
    // Each rewrite has a temporary file of its own name, so a good one removes the file of a process that died.
    FileSystem::RemoveOrphanedTemporarySiblingsOf(filePath);
    return true;
}

bool AssetStore_TextJsonl::WriteUnsavedChanges(const std::filesystem::path& filePath, std::string* outError) const
{
    // Two lines for each change: the saved form, then the present one. The second line of a pair decides in a plain
    // replay, so the file is a v2 store file with the changed rows.
    std::string text = MakeFormatHeaderJson().dump() + "\n";
    const auto addAsset = [&text](const GUID& guid, const AssetRecord* row)
    { text += (row ? MakeAssetJsonCanonical(*row) : MakeAssetDeleteJson(guid)).dump() + "\n"; };
    const auto addRedirect = [&text](const GUID& from, const GUID* to)
    { text += (to ? MakeRedirectJsonCanonical(from, *to) : MakeRedirectDeleteJson(from)).dump() + "\n"; };
    const auto addRule = [&text](const std::string& key, const FolderShipRuleRecord* rule)
    { text += MakeFolderShipRuleJson(rule ? rule->folder : key, rule ? rule->ship : std::string()).dump() + "\n"; };
    {
        std::lock_guard<std::mutex> lk(m_Mutex);
        for (const auto& [guid, saved] : m_Unsaved.Assets)
        {
            const auto it = m_Assets.find(guid);
            addAsset(guid, saved ? &*saved : nullptr);
            addAsset(guid, it != m_Assets.end() ? &it->second : nullptr);
        }
        for (const auto& [from, saved] : m_Unsaved.Redirects)
        {
            const auto it = m_Redirects.find(from);
            addRedirect(from, saved ? &*saved : nullptr);
            addRedirect(from, it != m_Redirects.end() ? &it->second : nullptr);
        }
        for (const auto& [key, saved] : m_Unsaved.FolderShipRules)
        {
            addRule(key, saved ? &*saved : nullptr);
            addRule(key, m_FolderShipRules.Find(key));
        }
    }
    std::error_code ec;
    std::filesystem::create_directories(FileSystem::ExtendedLengthPath(filePath.parent_path()), ec);
    return FileSystem::ReplaceFileContents(filePath, text, outError);
}

bool AssetStore_TextJsonl::ReadUnsavedChanges(const std::filesystem::path& filePath, std::string* outError)
{
    String text;
    if (!ReadFileTextShared(filePath, text))
    {
        if (outError)
            *outError = "Failed to read " + PathToUtf8(filePath);
        return false;
    }

    // The first line of a pair is the saved form, the second the present one.
    AssetStore_TextJsonl changes(nullptr);
    const auto readPair = [](auto& saved, auto& present, const GUID& guid, auto form)
    {
        if (!saved.contains(guid))
            saved.emplace(guid, std::move(form));
        else if (form)
            present.insert_or_assign(guid, std::move(*form));
    };
    size_t lineNo = 0;
    for (const auto line : std::views::split(std::string_view(text), '\n'))
    {
        ParsedLine pl = ParseJsonlLine(std::string_view(line.begin(), line.end()), ++lineNo);
        switch (pl.kind)
        {
        case ParsedLine::Kind::FormatHeader:
            if (pl.formatVersion > kFormatVersion)
            {
                if (outError)
                    *outError = DescribeNewerVersion(filePath);
                return false;
            }
            break;
        case ParsedLine::Kind::AssetUpsert:
            readPair(changes.m_Unsaved.Assets, changes.m_Assets, pl.asset.guid, std::optional(pl.asset));
            break;
        case ParsedLine::Kind::AssetDelete:
            readPair(changes.m_Unsaved.Assets, changes.m_Assets, pl.asset.guid, std::optional<AssetRecord>());
            break;
        case ParsedLine::Kind::RedirectUpsert:
            readPair(changes.m_Unsaved.Redirects, changes.m_Redirects, pl.redirectFrom, std::optional(pl.redirectTo));
            break;
        case ParsedLine::Kind::RedirectDelete:
            readPair(changes.m_Unsaved.Redirects, changes.m_Redirects, pl.redirectFrom, std::optional<GUID>());
            break;
        case ParsedLine::Kind::FolderShipRuleSet:
        case ParsedLine::Kind::FolderShipRuleClear:
        {
            const std::string key = AssetPaths::FoldStorePathKey(pl.folderShipRule.folder);
            const bool isSet = pl.kind == ParsedLine::Kind::FolderShipRuleSet;
            if (!changes.m_Unsaved.FolderShipRules.Contains(key))
                changes.m_Unsaved.FolderShipRules.InsertOrAssign(key, isSet ? std::optional(pl.folderShipRule)
                                                                            : std::nullopt);
            else if (isSet)
                changes.m_FolderShipRules.InsertOrAssign(key, pl.folderShipRule);
            break;
        }
        default:
            break;
        }
    }

    {
        std::lock_guard<std::mutex> lk(m_Mutex);
        const bool holdsEachRow = m_SeenFile.Facts && m_SeenFile.FormatVersion >= 2 && m_CutLastLine.empty() &&
                                  (m_SeenFile.State == StoreFileState::Read ||
                                   m_SeenFile.State == StoreFileState::Conflicted);
        if (!holdsEachRow)
            TakeSavedFormsLocked(changes.m_Unsaved);
    }
    changes.ReplayUnsavedChangesOnto(*this, Winner::File);
    std::lock_guard<std::mutex> lk(m_Mutex);
    ForgetUndoneChangesLocked();
    return true;
}

void AssetStore_TextJsonl::TakeSavedFormsLocked(const UnsavedChanges& changes)
{
    const auto isRowOf = [this](const std::string& pathKey, const GUID& guid)
    {
        const auto atPath = m_PathToGuid.find(pathKey);
        return atPath != m_PathToGuid.end() && atPath->second == guid;
    };
    for (const auto& [guid, saved] : changes.Assets)
    {
        const std::string pathKey = saved ? AssetPaths::FoldStorePathKey(saved->path) : std::string();
        if (!saved || m_Unsaved.Assets.contains(guid) ||
            (m_PathToGuid.contains(pathKey) && !isRowOf(pathKey, guid)))
            continue;
        if (const auto row = m_Assets.find(guid); row != m_Assets.end())
        {
            if (const std::string oldKey = AssetPaths::FoldStorePathKey(row->second.path); isRowOf(oldKey, guid))
                m_PathToGuid.erase(oldKey);
        }
        m_Assets.insert_or_assign(guid, *saved);
        m_PathToGuid.insert_or_assign(pathKey, guid);
    }
    for (const auto& [from, saved] : changes.Redirects)
    {
        if (saved && !m_Unsaved.Redirects.contains(from))
            m_Redirects.insert_or_assign(from, *saved);
    }
    m_RedirectIndexStale = true;
    for (const auto& [key, saved] : changes.FolderShipRules)
    {
        if (saved && !m_Unsaved.FolderShipRules.Contains(key))
            m_FolderShipRules.InsertOrAssign(key, *saved);
    }
}

bool AssetStore_TextJsonl::UpsertAsset(const AssetRecord& record, std::string* outError)
{
    std::lock_guard<std::mutex> lk(m_Mutex);
    return CommitRecordLocked(record, outError) != StoreMergeResult::Failed;
}

StoreMergeResult AssetStore_TextJsonl::MergeObservation(const AssetObservation& observation,
                                                        AssetRecord& outMerged,
                                                        std::string* outError)
{
    std::lock_guard<std::mutex> lk(m_Mutex);

    AssetRecord merged{};
    if (auto it = m_Assets.find(observation.guid); it != m_Assets.end())
    {
        merged = it->second;
    }
    merged.guid = observation.guid;
    if (!observation.path.empty() && !AssetPaths::RowKeepsItsPath(merged.path, observation.path))
    {
        merged.path = observation.path;
    }
    if (!IsRecognizedAssetType(merged.type))
    {
        merged.type = AssetType::Unknown;
    }
    // The observation wins only where it has something to say. A registrar that
    // could not classify the asset reports Unknown; letting that land erases the
    // answer a registrar that could classify it already wrote.
    if (IsClassificationKnown(observation.type, observation.typeId))
    {
        merged.type = observation.type;
        merged.typeId = observation.typeId.empty() ? AssetTypeToString(observation.type)
                                                   : observation.typeId;
    }
    // Observing an asset is seeing its file.
    merged.missing = false;

    const StoreMergeResult result = CommitRecordLocked(merged, outError);
    if (result != StoreMergeResult::Failed)
    {
        if (auto it = m_Assets.find(observation.guid); it != m_Assets.end())
        {
            outMerged = it->second;
        }
    }
    return result;
}

// Requires m_Mutex. Shared by every write that lands a whole record, so the
// path-uniqueness arbitration and the re-journal suppression have one
// definition.
StoreMergeResult AssetStore_TextJsonl::CommitRecordLocked(const AssetRecord& record, std::string* outError)
{
    if (record.guid.IsNull())
        return StoreMergeResult::Failed;

    AssetRecord r = record;
    r.path = NormalizeCanonicalPath(r.path);
    if (AssetPaths::IsAbsoluteStorePath(r.path))
    {
        // Canonical-relative contract: absolute paths never enter the
        // journal. Callers own routing (project-relative vs mount-local);
        // an absolute path reaching the store is a caller bug.
        Logger::Log::Warning("AssetStore_TextJsonl: rejecting absolute-path upsert for {} ('{}')",
                             r.guid.ToString(), r.path);
        if (outError)
            *outError = "absolute path violates the canonical-relative store contract: " + r.path;
        return StoreMergeResult::Failed;
    }
    if (r.typeId.empty())
    {
        r.typeId = AssetTypeToString(r.type);
    }

    // A re-registration that changes nothing must not dirty the record: project
    // rescans re-upsert every unchanged asset, and journaling those appends a
    // byte-identical line per flush, per session, forever.
    if (auto itSame = m_Assets.find(r.guid);
        itSame != m_Assets.end() && itSame->second == r)
    {
        return StoreMergeResult::Unchanged;
    }

    // Identity is the folded key: a re-spelling of the same path updates the
    // row in place instead of forking a second identity for one file.
    const std::string pathKey = AssetPaths::FoldStorePathKey(r.path);

    // Remove old path mapping if changing.
    auto itExisting = m_Assets.find(r.guid);
    if (itExisting != m_Assets.end())
    {
        const std::string oldKey = AssetPaths::FoldStorePathKey(itExisting->second.path);
        if (!oldKey.empty() && oldKey != pathKey)
        {
            auto itP = m_PathToGuid.find(oldKey);
            if (itP != m_PathToGuid.end() && itP->second == r.guid)
            {
                m_PathToGuid.erase(itP);
            }
        }
    }

    // Enforce unique path -> guid mapping.
    if (!pathKey.empty())
    {
        auto itP = m_PathToGuid.find(pathKey);
        if (itP != m_PathToGuid.end() && itP->second != r.guid)
        {
            const GUID other = itP->second;
            // Mirror runtime AssetRegistry behaviour: override the mapping and drop the other record.
            // This prevents SaveToFile() from emitting duplicate path lines with different GUIDs.
            // The displaced guid needs a delete record on next flush.
            KeepSavedAssetLocked(other);
            auto itOther = m_Assets.find(other);
            AssetRecord displacedRec;
            if (itOther != m_Assets.end())
            {
                displacedRec = itOther->second;
                m_Assets.erase(itOther);
            }
            m_PathToGuid.erase(itP);

            // One path key is one file, so the displaced GUID is a second
            // identity for it, whatever spelling either row carries: it is
            // reported, as journal replay reports it, and the mount decides
            // whether a redirect is owed (AssetRegistry::DrainDisplacedIdentities).
            // Spelling is not the signal; the mount's identity scheme is.
            // Reported, not emitted here: the mount owns redirect emission
            // because it also mirrors the derived cache and re-arms the
            // registry's resolve seam.
            if (!displacedRec.guid.IsNull())
                m_DisplacedRecords.push_back(displacedRec);
        }
    }

    KeepSavedAssetLocked(r.guid);
    m_Assets[r.guid] = r;
    if (!pathKey.empty())
    {
        m_PathToGuid[pathKey] = r.guid;
    }
    return StoreMergeResult::Changed;
}

bool AssetStore_TextJsonl::RemoveAsset(const GUID& guid, std::string* outError)
{
    (void)outError;
    if (guid.IsNull())
        return false;
    std::lock_guard<std::mutex> lk(m_Mutex);
    std::optional<AssetRecord> row = TakeAssetLocked(guid);
    if (!row)
        return false;
    if (const std::string pathKey = AssetPaths::FoldStorePathKey(row->path); !pathKey.empty())
    {
        m_RemovedPathToGuid.insert_or_assign(pathKey, guid);
        m_RemovedRows.insert_or_assign(guid, std::move(*row));
    }
    return true;
}

std::optional<AssetRecord> AssetStore_TextJsonl::TakeAsset(const GUID& guid)
{
    std::lock_guard<std::mutex> lk(m_Mutex);
    std::optional<AssetRecord> row = TakeAssetLocked(guid);
    if (row)
        m_RemovedPathToGuid.erase(AssetPaths::FoldStorePathKey(row->path));
    return row;
}

std::optional<AssetRecord> AssetStore_TextJsonl::TakeAssetLocked(const GUID& guid)
{
    const auto it = m_Assets.find(guid);
    if (it == m_Assets.end())
        return std::nullopt;
    KeepSavedAssetLocked(guid); // delete record on next flush
    if (const auto path = m_PathToGuid.find(AssetPaths::FoldStorePathKey(it->second.path));
        path != m_PathToGuid.end() && path->second == guid)
        m_PathToGuid.erase(path);
    std::optional<AssetRecord> row(std::move(it->second));
    m_Assets.erase(it);
    return row;
}

std::optional<GUID> AssetStore_TextJsonl::RestoreRemovedAsset(const std::string& canonicalPath)
{
    std::lock_guard<std::mutex> lk(m_Mutex);
    const std::string pathKey = AssetPaths::FoldStorePathKey(NormalizeCanonicalPath(canonicalPath));
    const auto guid = m_RemovedPathToGuid.find(pathKey);
    if (guid == m_RemovedPathToGuid.end() || m_PathToGuid.contains(pathKey) || m_Assets.contains(guid->second))
        return std::nullopt;
    const auto removed = m_RemovedRows.find(guid->second);
    if (removed == m_RemovedRows.end() || AssetPaths::FoldStorePathKey(removed->second.path) != pathKey)
        return std::nullopt;
    const AssetRecord row = std::move(removed->second);
    m_RemovedRows.erase(removed);
    (void)CommitRecordLocked(row, nullptr);
    return row.guid;
}

bool AssetStore_TextJsonl::MarkMissing(const GUID& guid, bool missing, std::string* outError)
{
    (void)outError;
    if (guid.IsNull())
        return false;
    std::lock_guard<std::mutex> lk(m_Mutex);
    auto it = m_Assets.find(guid);
    if (it == m_Assets.end())
        return false;
    // Value-equality no-op: journaling an unchanged flag appends a
    // byte-identical line per flush (same class as the UpsertAsset guard).
    if (it->second.missing == missing)
        return true;
    KeepSavedAssetLocked(guid);
    it->second.missing = missing;
    return true;
}

bool AssetStore_TextJsonl::TryGetAsset(const GUID& guid, AssetRecord& outRecord) const
{
    std::lock_guard<std::mutex> lk(m_Mutex);
    auto it = m_Assets.find(guid);
    if (it == m_Assets.end())
        return false;
    outRecord = it->second;
    return true;
}

std::optional<GUID> AssetStore_TextJsonl::LookupGuidByPath(const std::string& canonicalPath) const
{
    std::lock_guard<std::mutex> lk(m_Mutex);
    const std::string key = AssetPaths::FoldStorePathKey(NormalizeCanonicalPath(canonicalPath));
    auto it = m_PathToGuid.find(key);
    if (it == m_PathToGuid.end())
        return std::nullopt;
    return it->second;
}

std::vector<AssetRecord> AssetStore_TextJsonl::EnumerateAssets() const
{
    std::lock_guard<std::mutex> lk(m_Mutex);
    std::vector<AssetRecord> out;
    out.reserve(m_Assets.size());
    for (const auto& kv : m_Assets)
        out.push_back(kv.second);
    return out;
}

void AssetStore_TextJsonl::IterateAssets(const std::function<void(const AssetRecord&)>& visit) const
{
    if (!visit)
        return;
    // m_Mutex is not recursive — the IAssetStore contract forbids the
    // visitor from re-entering the store for exactly this reason.
    std::lock_guard<std::mutex> lk(m_Mutex);
    for (const auto& kv : m_Assets)
        visit(kv.second);
}

size_t AssetStore_TextJsonl::CountAssets() const
{
    std::lock_guard<std::mutex> lk(m_Mutex);
    return m_Assets.size();
}

bool AssetStore_TextJsonl::SetKeyValue(const GUID& guid, const std::string& key, const std::string& value, std::string* outError)
{
    (void)outError;
    if (guid.IsNull() || key.empty())
        return false;
    std::lock_guard<std::mutex> lk(m_Mutex);
    auto it = m_Assets.find(guid);
    if (it == m_Assets.end())
        return false;
    // Value-equality no-op: an unchanged key/value must not dirty the record.
    if (auto itKv = it->second.kv.find(key);
        itKv != it->second.kv.end() && itKv->second == value)
    {
        return true;
    }
    KeepSavedAssetLocked(guid);
    it->second.kv[key] = value;
    return true;
}

bool AssetStore_TextJsonl::TryGetKeyValue(const GUID& guid, const std::string& key, std::string& outValue) const
{
    if (guid.IsNull() || key.empty())
        return false;
    std::lock_guard<std::mutex> lk(m_Mutex);
    auto it = m_Assets.find(guid);
    if (it == m_Assets.end())
        return false;
    auto it2 = it->second.kv.find(key);
    if (it2 == it->second.kv.end())
        return false;
    outValue = it2->second;
    return true;
}

bool AssetStore_TextJsonl::RemoveKeyValue(const GUID& guid, const std::string& key, std::string* outError)
{
    (void)outError;
    if (guid.IsNull() || key.empty())
        return false;
    std::lock_guard<std::mutex> lk(m_Mutex);
    auto it = m_Assets.find(guid);
    if (it == m_Assets.end())
        return false;
    // The save journals the whole record again without the key; the loader keeps the last record per GUID.
    if (it->second.kv.contains(key))
    {
        KeepSavedAssetLocked(guid);
        it->second.kv.erase(key);
    }
    return true;
}

bool AssetStore_TextJsonl::AddRedirect(const GUID& from, const GUID& to, std::string* outError)
{
    (void)outError;
    if (from.IsNull() || to.IsNull() || from == to)
        return false;
    std::lock_guard<std::mutex> lk(m_Mutex);
    // Value-equality no-op: re-emitting an existing redirect must not dirty
    // the store.
    if (auto itSame = m_Redirects.find(from);
        itSame != m_Redirects.end() && itSame->second == to)
    {
        return true;
    }
    KeepSavedRedirectLocked(from);
    DropFromRedirectIndexLocked(from);
    m_Redirects[from] = to;
    if (!m_RedirectIndexStale)
        m_RedirectSourcesByTarget[to].push_back(from);
    return true;
}

bool AssetStore_TextJsonl::RemoveRedirect(const GUID& from, std::string* outError)
{
    (void)outError;
    if (from.IsNull())
        return false;
    std::lock_guard<std::mutex> lk(m_Mutex);
    if (!m_Redirects.contains(from))
        return false;
    KeepSavedRedirectLocked(from);
    DropFromRedirectIndexLocked(from);
    m_Redirects.erase(from);
    return true;
}

void AssetStore_TextJsonl::DropFromRedirectIndexLocked(const GUID& from)
{
    const auto redirect = m_Redirects.find(from);
    if (m_RedirectIndexStale || redirect == m_Redirects.end())
        return;
    const auto sources = m_RedirectSourcesByTarget.find(redirect->second);
    std::erase(sources->second, from);
    if (sources->second.empty())
        m_RedirectSourcesByTarget.erase(sources);
}

std::optional<GUID> AssetStore_TextJsonl::ResolveRedirect(const GUID& from) const
{
    if (from.IsNull())
        return std::nullopt;
    std::lock_guard<std::mutex> lk(m_Mutex);
    auto it = m_Redirects.find(from);
    if (it == m_Redirects.end())
        return std::nullopt;
    return it->second;
}

std::vector<RedirectRecord> AssetStore_TextJsonl::EnumerateRedirects() const
{
    std::lock_guard<std::mutex> lk(m_Mutex);
    std::vector<RedirectRecord> out;
    out.reserve(m_Redirects.size());
    for (const auto& kv : m_Redirects)
    {
        out.push_back(RedirectRecord{kv.first, kv.second});
    }
    return out;
}

bool AssetStore_TextJsonl::VisitRedirectSourcesTo(const GUID& target, FunctionRef<bool(const GUID&)> visit) const
{
    if (target.IsNull())
        return false;
    std::lock_guard<std::mutex> lk(m_Mutex);
    if (m_Redirects.empty())
        return false;

    if (m_RedirectIndexStale)
    {
        m_RedirectSourcesByTarget.clear();
        for (const auto& [from, to] : m_Redirects)
            m_RedirectSourcesByTarget[to].push_back(from);
        m_RedirectIndexStale = false;
    }
    // Depth-first over the reverse edges: every chain head ResolveRedirect chasing would bring to
    // `target`. Each GUID has one redirect, so only `target` can come round again: skipping it
    // ends a cycle. GetAsset asks this: up to kRedirectWalkInlineDepth pending GUIDs, no allocation.
    InlineVector<GUID, kRedirectWalkInlineDepth> pending;
    GUID current = target;
    while (true)
    {
        if (const auto it = m_RedirectSourcesByTarget.find(current); it != m_RedirectSourcesByTarget.end())
        {
            for (const GUID& source : it->second)
            {
                if (source == target)
                    continue;
                if (visit(source))
                    return true;
                pending.PushBack(source);
            }
        }
        if (pending.Empty())
            return false;
        current = pending[pending.Size() - 1];
        pending.Resize(pending.Size() - 1, current);
    }
}

bool AssetStore_TextJsonl::SetFolderShipRule(const std::string& folder, const std::string& ship, std::string* outError)
{
    if (ship.empty())
    {
        if (outError)
            *outError = "A folder ship rule needs a rule text; clear the rule instead.";
        return false;
    }
    FolderShipRuleRecord record{AssetPaths::CanonicalizeStorePath(folder), ship};
    if (!IsFolderUnderRoot(record.folder))
    {
        if (outError)
            *outError = "A folder ship rule needs a folder under the asset root; '" + record.folder + "' is not.";
        return false;
    }
    std::string key = AssetPaths::FoldStorePathKey(record.folder);
    std::lock_guard<std::mutex> lk(m_Mutex);
    const FolderShipRuleRecord* stored = m_FolderShipRules.Find(key);
    if (stored && stored->folder == record.folder && stored->ship == ship)
        return true;
    KeepSavedFolderShipRuleLocked(key);
    m_FolderShipRules.InsertOrAssign(key, std::move(record));
    return true;
}

void AssetStore_TextJsonl::ClearFolderShipRule(const std::string& folder)
{
    const std::string key = AssetPaths::FoldStorePathKey(AssetPaths::CanonicalizeStorePath(folder));
    std::lock_guard<std::mutex> lk(m_Mutex);
    if (m_FolderShipRules.Contains(key))
    {
        KeepSavedFolderShipRuleLocked(key);
        m_FolderShipRules.Erase(key);
    }
}

std::vector<FolderShipRuleRecord> AssetStore_TextJsonl::ListFolderShipRules() const
{
    std::lock_guard<std::mutex> lk(m_Mutex);
    std::vector<FolderShipRuleRecord> out;
    out.reserve(m_FolderShipRules.Size());
    for (const auto& [key, rule] : m_FolderShipRules)
        out.push_back(rule);
    return out;
}

std::vector<std::string> AssetStore_TextJsonl::ListUnreadableFolderShipRules() const
{
    std::lock_guard<std::mutex> lk(m_Mutex);
    return m_UnreadableFolderShipRules;
}

std::string AssetStore_TextJsonl::GetContentVersion() const
{
    std::lock_guard<std::mutex> lk(m_Mutex);
    return m_ContentVersion;
}

bool AssetStore_TextJsonl::SetContentVersion(const std::string& version)
{
    std::lock_guard<std::mutex> lk(m_Mutex);
    if (m_ContentVersion == version)
        return false;
    if (!m_Unsaved.ContentVersion)
        m_Unsaved.ContentVersion = m_ContentVersion;
    m_ContentVersion = version;
    return true;
}

void AssetStore_TextJsonl::RewriteFileOnNextSave()
{
    std::lock_guard<std::mutex> lk(m_Mutex);
    m_RewritesFileOnNextSave = true;
}

// Test seams (Phase 3.5 step 3) — let tests exercise the compaction path
// without writing 1000+ records. Production code should not call these.

void AssetStore_TextJsonl::SetCompactionThresholdForTesting(std::optional<size_t> threshold)
{
    std::lock_guard<std::mutex> lk(m_Mutex);
    m_CompactionThresholdOverride = threshold;
}

void AssetStore_TextJsonl::SetCompactionMaxAgeForTesting(
    std::optional<std::chrono::steady_clock::duration> maxAge)
{
    std::lock_guard<std::mutex> lk(m_Mutex);
    m_CompactionMaxAgeOverride = maxAge;
}

size_t AssetStore_TextJsonl::GetAppendsSinceCompactionForTesting() const
{
    std::lock_guard<std::mutex> lk(m_Mutex);
    return m_AppendsSinceCompaction;
}

} // namespace GameEngine::AssetDatabase



#include "AssetOrders/OrderedProject.h"

#include "AssetCore/PathNormalization.h"
#include "FileSystem/FileSystem.h"
#include "FileSystem/RenameWithRetry.h"
#include "JobSystem/WorkStealingThreadPool.h"
#include "LaterFileWrite.h"
#include "Types/PathUtils.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <chrono>
#include <fstream>
#include <iterator>
#include <sstream>
#include <system_error>
#include <utility>

namespace GameEngine::AssetOrders
{
namespace fs = std::filesystem;

namespace
{
const std::map<char, fs::path> kFiles = {{'a', "p/rock.png"},     {'b', "p/moss.png"}, {'c', "q/rock.png"},
                                         {'d', "q/moss.png"},     {'e', "r/rock.png"}, {'f', "r/moss.png"},
                                         {'1', "p/rock.png.bak"}, {'2', "r/stone"},    {'3', "swap"}};
constexpr const char* kPictureExtension = ".png";
constexpr const char* kSettingKey = "tags";
constexpr const char* kPartKey = "material/0";
constexpr int kFirstPictureOfAColleague = 100;
constexpr std::chrono::seconds kPauseBeforeAClose{1};

std::string ReadText(const fs::path& file)
{
    std::ifstream in(file, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

void WriteText(const fs::path& file, std::string_view text)
{
    fs::create_directories(file.parent_path());
    std::ofstream out(file, std::ios::binary | std::ios::trunc);
    out << text;
    out.close();
    EXPECT_TRUE(out.good()) << "cannot write " << PathToUtf8(file);
}

// Another program can hold a file open for a moment.
void RenameOnDisk(const fs::path& from, const fs::path& to)
{
    std::error_code error;
    ASSERT_TRUE(FileSystem::RenameWithRetry(from, to, {}, error)) << PathToUtf8(from) << ": " << error.message();
}

// The lines make a renamed picture that is also edited similar enough for git. Each number gives another size: git for
// Windows compares the times of files by the second, and does not see two files of one size that swap their names.
std::string TextOf(const std::string& label, int number)
{
    const std::string own = label + " " + std::to_string(number);
    std::string text = own + "\n" + std::string(static_cast<size_t>(number), '.') + "\n";
    for (int line = 0; line < 10; ++line)
        text += "line " + std::to_string(line) + " of " + own + "\n";
    return text;
}

int NumberIn(const fs::path& picture)
{
    std::istringstream text(ReadText(picture));
    std::string label;
    int number = -1;
    text >> label >> number;
    return number;
}

std::vector<fs::path> FilesUnder(const fs::path& folder)
{
    std::vector<fs::path> files = FileSystem::ListFilesUnder(folder);
    for (fs::path& file : files)
        file = file.lexically_relative(folder);
    std::ranges::sort(files);
    return files;
}

// With workers a start runs the scan of the editor, which finds a moved file again. Without them it runs ScanDirectory.
JobSystem::WorkStealingThreadPool& Workers()
{
    static JobSystem::WorkStealingThreadPool workers(2);
    return workers;
}

void CopyFiles(const fs::path& from, const fs::path& to, std::span<const fs::path> files)
{
    for (const fs::path& file : files)
        WriteText(to / file, ReadText(from / file));
}

void RemoveFiles(const fs::path& folder, std::span<const fs::path> files)
{
    for (const fs::path& file : files)
        fs::remove(folder / file);
}

// A person closes the project some time after the last change. A start trusts the time of a folder only when it is older
// than the close by a step of the clock of the file system, so without this the result depends on the speed of the test.
void LetTheLastChangeBeEarlier(const fs::path& folder)
{
    const fs::file_time_type latest = fs::file_time_type::clock::now() - kPauseBeforeAClose;
    for (const fs::directory_entry& entry : fs::recursive_directory_iterator(folder))
        if (entry.is_directory() && fs::last_write_time(entry.path()) > latest)
            fs::last_write_time(entry.path(), latest);
}

bool IsPicture(char name)
{
    return kFiles.at(name).extension() == kPictureExtension;
}
} // namespace

const char* ToText(Arrival arrival)
{
    switch (arrival)
    {
    case Arrival::Closed:
        return "closed";
    case Arrival::TableFirst:
        return "table first";
    case Arrival::FilesFirst:
        return "files first";
    case Arrival::HalfOfTheFilesFirst:
        return "half of the files first";
    case Arrival::OldNamesLast:
        return "old names last";
    case Arrival::DeletesReportedLast:
        return "deletes reported last";
    case Arrival::TheirsBefore:
        return "theirs before";
    }
    return "";
}

const char* ToText(Outcome outcome)
{
    switch (outcome)
    {
    case Outcome::Right:
        return "right";
    case Outcome::LostPartOrSetting:
        return "a part or a setting is lost";
    case Outcome::SettingOfAnother:
        return "the setting of another picture";
    case Outcome::ShowsNothing:
        return "a scene shows nothing";
    case Outcome::ShowsAnotherPicture:
        return "a scene shows another picture";
    }
    return "";
}

OrderedProject::OrderedProject(fs::path folder, Identity identity, std::string label)
    : m_Folder(std::move(folder)), m_Identity(identity), m_Label(std::move(label))
{
    Open();
    for (const char name : {'a', 'b', 'd'})
        AddPicture(name);
    Close();
    Open(); // the first session does not record the contents by which a start finds a moved file
    SaveScenes();
    Close();
}

OrderedProject::OrderedProject(fs::path folder, const OrderedProject& original)
    : m_Folder(std::move(folder)), m_Identity(original.m_Identity), m_Label(original.m_Label),
      m_Pictures(original.m_Pictures), m_NextPicture(kFirstPictureOfAColleague)
{
}

OrderedProject::~OrderedProject()
{
    Close();
}

void OrderedProject::Open()
{
    if (m_Registry)
        return;
    AssetSourceDesc source;
    source.Alias = kAssetSourceAliasProject;
    source.Root = m_Assets;
    source.DerivedIdentity = m_Identity == Identity::FromName;
    source.AuthoritativeDbFile = m_Table;
    source.CacheRoot = m_Cache;
    fs::create_directories(m_Assets);
    m_Registry = std::make_unique<AssetRegistry>();
    ASSERT_TRUE(m_Registry->Initialize(&Workers()));
    ASSERT_TRUE(m_Registry->RegisterSource(source));
    m_Registry->WaitForStartupScan();
}

void OrderedProject::Close()
{
    if (!m_Registry)
        return;
    LetTheLastChangeBeEarlier(m_Assets);
    m_Registry->TickPersistence();
    m_Registry->Shutdown();
    m_Registry.reset();
}

void OrderedProject::Play(std::string_view steps)
{
    std::istringstream words{std::string(steps)};
    for (std::string step; words >> step;)
    {
        if (step.front() == '.')
        {
            Close();
            Change(std::string_view(step).substr(1));
            continue;
        }
        Open();
        Change(step);
        SaveScenes();
    }
}

void OrderedProject::StartBranch()
{
    for (auto& [number, picture] : m_Pictures)
        picture.IsMovedOnThisBranch = false;
}

void OrderedProject::MoveTo(int number, char name)
{
    if (!IsPicture(name))
        return;
    m_Pictures[number].LastNames = {name};
    m_Pictures[number].IsMovedOnThisBranch = true;
}

void OrderedProject::Change(std::string_view step)
{
    const char kind = step.front();
    if (kind == 'S' || kind == 'C')
    {
        Close();
        if (kind == 'C')
            fs::remove_all(m_Cache);
        return Open();
    }
    const char name = step[1];
    if (Has(name) == (kind == '+'))
    {
        ADD_FAILURE() << m_Label << ": the step " << step << " changes nothing, because "
                      << kFiles.at(name).generic_string() << (Has(name) ? " is there" : " is not there");
        return;
    }
    if (kind == '+')
        return AddPicture(name);
    if (kind == '~')
        return Edit(name);
    if (kind == '=')
        return EditThroughATemporaryFile(name);
    if (kind == '-')
    {
        fs::remove(PathOf(name));
        return ReportDeleted(PathOf(name));
    }
    const char target = step[2];
    if (kind == ']' || kind == '}')
        return MoveFolder(name, target, kind == '}');
    Rename(name, target, kind);
}

void OrderedProject::Rename(char from, char to, char report)
{
    const fs::path file = PathOf(from), target = PathOf(to);
    MoveTo(NumberIn(file), to);
    fs::create_directories(target.parent_path());
    ASSERT_NO_FATAL_FAILURE(RenameOnDisk(file, target));
    if (!m_Registry)
        return;
    switch (report)
    {
    case ')':
        ReportDeleted(file);
        ReportChanged(target);
        break;
    case '(':
        ReportChanged(target);
        ReportDeleted(file);
        break;
    case '{':
        m_Registry->ScanDirectory(m_Assets, true);
        m_Pictures[NumberIn(target)].InSavedScenes.push_back(m_Registry->GetAssetGUID(target));
        ReportRenamed(file, target);
        break;
    case '[':
        m_Registry->ScanDirectory(m_Assets, true);
        ReportRenamed(file, target);
        break;
    default:
        ReportRenamed(file, target);
        break;
    }
}

void OrderedProject::MoveFolder(char from, char to, bool isReportedFileByFile)
{
    const fs::path folder = PathOf(from).parent_path(), target = PathOf(to).parent_path();
    std::vector<std::pair<fs::path, fs::path>> moves;
    for (const auto& [name, relative] : kFiles)
    {
        const fs::path file = PathOf(name);
        if (Has(name) && file.parent_path() == target)
        {
            ADD_FAILURE() << m_Label << ": the folder " << kFiles.at(from).parent_path().generic_string()
                          << " cannot move, because " << relative.generic_string() << " is there";
            return;
        }
        if (Has(name) && file.parent_path() == folder)
            moves.emplace_back(file, target / file.filename());
    }
    fs::remove(target); // an empty folder can be there
    ASSERT_NO_FATAL_FAILURE(RenameOnDisk(folder, target));
    for (const auto& [file, moved] : moves)
    {
        MoveTo(NumberIn(moved), NameOf(moved));
        if (isReportedFileByFile)
            ReportDeleted(file);
        else
            ReportRenamed(file, moved);
    }
    if (isReportedFileByFile)
        for (const auto& [file, moved] : moves)
            ReportChanged(moved);
}

void OrderedProject::AddPicture(char name)
{
    const int number = m_NextPicture++;
    const fs::path file = PathOf(name);
    WriteText(file, TextOf(m_Label, number));
    m_Pictures[number].FirstName = name;
    MoveTo(number, name);
    if (!m_Registry)
        return;
    ReportChanged(file);
    (void)m_Registry->SetMetaValue(file, kSettingKey, std::to_string(number));
    (void)m_Registry->RegisterSubassetDeriveKeys(file, {kPartKey}); // the loader of a model does this
    m_Pictures[number].InOpenScene = m_Registry->GetAssetGUID(file);
}

void OrderedProject::Edit(char name)
{
    std::ofstream(PathOf(name), std::ios::binary | std::ios::app) << "edit " << ++m_EditCount << '\n';
    ReportChanged(PathOf(name));
}

void OrderedProject::EditThroughATemporaryFile(char name)
{
    const fs::path file = PathOf(name);
    fs::path temporary = file;
    temporary += ".tmp";
    WriteText(temporary, ReadText(file) + "edit " + std::to_string(++m_EditCount) + '\n');
    ASSERT_NO_FATAL_FAILURE(RenameOnDisk(temporary, file));
    ReportRenamed(temporary, file);
}

void OrderedProject::SaveScenes()
{
    for (auto& [number, picture] : m_Pictures)
    {
        if (picture.InOpenScene.IsNull())
            continue;
        AssetMetadata asset;
        const GUID guid = m_Registry->ResolveGuid(picture.InOpenScene);
        if (m_Registry->TryGetAssetMetadata(guid, asset) && fs::exists(asset.Path))
            picture.InOpenScene = guid;
        if (std::ranges::find(picture.InSavedScenes, picture.InOpenScene) == picture.InSavedScenes.end())
            picture.InSavedScenes.push_back(picture.InOpenScene);
    }
}

void OrderedProject::Take(const fs::path& folder, Arrival arrival)
{
    if (arrival == Arrival::Closed)
        Close();
    else
        Open();

    const fs::path source = folder / m_Assets.filename();
    std::vector<fs::path> gone, come;
    for (const fs::path& file : FilesUnder(m_Assets))
        if (!fs::exists(source / file))
            gone.push_back(file);
    for (const fs::path& file : FilesUnder(source))
        if (ReadText(m_Assets / file) != ReadText(source / file))
            come.push_back(file);
    const std::span<const fs::path> firstHalf = std::span(come).first(come.size() / 2);
    const std::span<const fs::path> secondHalf = std::span(come).subspan(come.size() / 2);

    switch (arrival)
    {
    case Arrival::Closed:
    case Arrival::TableFirst:
    case Arrival::TheirsBefore:
        RemoveFiles(m_Assets, gone);
        TakeTable(folder);
        ReportAllDeleted(gone);
        CopyFiles(source, m_Assets, come);
        ReportAllChanged(come);
        break;
    case Arrival::FilesFirst:
        RemoveFiles(m_Assets, gone);
        CopyFiles(source, m_Assets, come);
        ReportAllDeleted(gone);
        ReportAllChanged(come);
        TakeTable(folder);
        break;
    case Arrival::HalfOfTheFilesFirst:
        RemoveFiles(m_Assets, gone);
        CopyFiles(source, m_Assets, firstHalf);
        TakeTable(folder);
        ReportAllDeleted(gone);
        ReportAllChanged(firstHalf);
        CopyFiles(source, m_Assets, secondHalf);
        ReportAllChanged(secondHalf);
        break;
    case Arrival::OldNamesLast:
        TakeTable(folder);
        CopyFiles(source, m_Assets, come);
        ReportAllChanged(come);
        RemoveFiles(m_Assets, gone);
        ReportAllDeleted(gone);
        break;
    case Arrival::DeletesReportedLast:
        RemoveFiles(m_Assets, gone);
        CopyFiles(source, m_Assets, come);
        ReportAllChanged(come);
        TakeTable(folder);
        ReportAllDeleted(gone);
        break;
    }
}

void OrderedProject::TakeTable(const fs::path& folder)
{
    const std::string table = ReadText(folder / m_Table.filename());
    if (table == ReadText(m_Table))
        return; // git leaves a file alone that does not change
    {
        const TestUtils::LaterFileWrite later(m_Table);
        fs::remove(m_Table); // as git does: a new file
        WriteText(m_Table, table);
    }
    if (m_Registry)
        (void)m_Registry->JoinDatabaseFile();
}

void OrderedProject::TakeWorkOf(const OrderedProject& theirs)
{
    for (const auto& [number, other] : theirs.m_Pictures)
    {
        Picture& picture = m_Pictures[number];
        picture.FirstName = other.FirstName;
        picture.InSavedScenes.insert(picture.InSavedScenes.end(), other.InSavedScenes.begin(), other.InSavedScenes.end());
        if (!other.IsMovedOnThisBranch)
            continue;
        if (!picture.IsMovedOnThisBranch)
            picture.LastNames.clear();
        picture.LastNames.insert(other.LastNames.begin(), other.LastNames.end());
    }
}

// This function and the three reports do with the registry what AssetManager::ApplyFileChange does.
bool OrderedProject::TakeBackFromBackup(const fs::path& file, const fs::path& previousName)
{
    const fs::path backup = m_Registry->FindBackupOf(file, previousName);
    if (backup.empty() || !m_Registry->TryRenameAssetPath(backup, file))
        return false;
    if (fs::exists(backup) && m_Registry->GetAssetGUID(backup).IsNull())
        (void)m_Registry->RegisterAsset(backup, kAssetSourceAliasProject);
    return true;
}

void OrderedProject::ReportChanged(const fs::path& file)
{
    if (!m_Registry)
        return;
    (void)m_Registry->JoinDatabaseFile();
    (void)TakeBackFromBackup(file, {});
    if (m_Registry->GetAssetGUID(file).IsNull())
        (void)m_Registry->RegisterAsset(file, kAssetSourceAliasProject);
    (void)m_Registry->TryUpdateFilesystemMetadata(file);
}

void OrderedProject::ReportDeleted(const fs::path& file)
{
    if (!m_Registry)
        return;
    (void)m_Registry->JoinDatabaseFile();
    (void)m_Registry->TryUnregisterAssetByPath(file);
}

void OrderedProject::ReportRenamed(const fs::path& from, const fs::path& to)
{
    if (!m_Registry)
        return;
    (void)m_Registry->JoinDatabaseFile();
    const GUID moved = m_Registry->GetAssetGUID(from);
    const bool hasComeBack = TakeBackFromBackup(to, from);
    if (!m_Registry->TryRenameAssetPath(from, to))
    {
        if (m_Registry->GetAssetGUID(to).IsNull())
            (void)m_Registry->RegisterAsset(to, kAssetSourceAliasProject);
    }
    else if (hasComeBack && moved == m_Registry->GetDerivedAssetGUID(from))
        (void)m_Registry->AddRedirect(moved, m_Registry->GetAssetGUID(to));
}

void OrderedProject::ReportAllChanged(std::span<const fs::path> files)
{
    for (const fs::path& file : files)
        ReportChanged(m_Assets / file);
}

void OrderedProject::ReportAllDeleted(std::span<const fs::path> files)
{
    for (const fs::path& file : files)
        ReportDeleted(m_Assets / file);
}

bool OrderedProject::Has(char name) const
{
    return fs::exists(PathOf(name));
}

fs::path OrderedProject::PathOf(char name) const
{
    return m_Assets / kFiles.at(name);
}

// The registry can spell a path in small letters.
char OrderedProject::NameOf(const fs::path& file) const
{
    const auto isFile = [&](const auto& entry)
    { return AssetPaths::NormalizePathForMap(PathOf(entry.first)) == AssetPaths::NormalizePathForMap(file); };
    const auto entry = std::ranges::find_if(kFiles, isFile);
    return entry == kFiles.end() ? '?' : entry->first;
}

std::optional<char> OrderedProject::FindPicture(int number) const
{
    for (const auto& [name, relative] : kFiles)
        if (IsPicture(name) && Has(name) && NumberIn(PathOf(name)) == number)
            return name;
    return std::nullopt;
}

std::vector<Fault> OrderedProject::FindFaults() const
{
    std::vector<Fault> faults;
    for (const auto& [number, picture] : m_Pictures)
    {
        const std::string own = "picture " + std::to_string(number);
        for (const GUID& guid : picture.InSavedScenes)
            if (const std::optional<Fault> fault = FindFaultOf(number, guid))
                faults.push_back({fault->Kind, "a scene with " + own + " " + fault->Text});

        const std::optional<char> name = FindPicture(number);
        if (!name)
            continue;
        // Nobody gave a setting to a picture that came while the project was closed.
        const std::string expected = picture.InSavedScenes.empty() ? "" : std::to_string(number);
        std::string setting;
        (void)m_Registry->TryGetMetaValue(PathOf(*name), kSettingKey, setting);
        if (setting.empty() && !expected.empty())
            faults.push_back({Outcome::LostPartOrSetting, own + " has no import setting"});
        else if (setting != expected)
            faults.push_back({Outcome::SettingOfAnother, own + " has the import setting of picture " + setting});
    }
    return faults;
}

std::optional<Fault> OrderedProject::FindFaultOf(int number, const GUID& guid) const
{
    AssetMetadata asset;
    const bool isShown = m_Registry->TryGetAssetMetadata(m_Registry->ResolveGuid(guid), asset) && fs::exists(asset.Path) &&
                         asset.Path.OnDisk().extension() == kPictureExtension;
    const int shown = isShown ? NumberIn(asset.Path) : -1;
    if (isShown && shown == number)
    {
        const GUID part = GUID::Derive(m_Registry->GetAssetGUID(asset.Path), kPartKey);
        if (m_Registry->ResolveGuid(GUID::Derive(guid, kPartKey)) == part)
            return std::nullopt;
        return Fault{Outcome::LostPartOrSetting, "does not find its part"};
    }

    const Fault found = isShown ? Fault{Outcome::ShowsAnotherPicture, "shows picture " + std::to_string(shown)}
                                : Fault{Outcome::ShowsNothing, "shows nothing"};
    if (const std::optional<char> own = FindPicture(number))
        return Fault{found.Kind, found.Text + ", and its file is at " + PathToUtf8(kFiles.at(*own))};

    const std::set<char>& lastNames = m_Pictures.at(number).LastNames;
    if (isShown)
        return lastNames.contains(NameOf(asset.Path)) ? std::nullopt : std::optional(found);
    const auto isNewPicture = [&](char name)
    { return Has(name) && m_Pictures.at(NumberIn(PathOf(name))).FirstName == name; };
    const auto newPicture = std::ranges::find_if(lastNames, isNewPicture);
    if (newPicture == lastNames.end())
        return std::nullopt;
    return Fault{found.Kind, found.Text + ", and a new picture is at " + PathToUtf8(kFiles.at(*newPicture))};
}

} // namespace GameEngine::AssetOrders

#pragma once

#include "AssetCore/GUID.h"
#include "Assets/AssetRegistry.h"

#include <filesystem>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace GameEngine::AssetOrders
{

/// Where the registry takes the GUID of a file of the project from (AssetSourceDesc::DerivedIdentity).
enum class Identity
{
    FromName,
    FromRow
};

/// How the files and the table of a merge reach a project. The project is open, except for Closed.
enum class Arrival
{
    Closed,
    TableFirst,
    FilesFirst,
    HalfOfTheFilesFirst,
    OldNamesLast,        ///< the table, the new files, and then the old names go
    DeletesReportedLast, ///< all files, the table, and then the reports of the deleted ones
    TheirsBefore,        ///< a rebase: the state of the other branch, and then the merged one
};

/// What a scene or a picture finds, from the best to the worst.
enum class Outcome
{
    Right,
    LostPartOrSetting,
    SettingOfAnother,
    ShowsNothing,
    ShowsAnotherPicture
};

const char* ToText(Arrival arrival);
const char* ToText(Outcome outcome);

struct Fault
{
    Outcome Kind;
    std::string Text;
};

/// A project of a few pictures that plays steps like a person at work, and says what the scenes find after them.
///
/// The files are a p/rock.png, b p/moss.png, c q/rock.png, d q/moss.png, e r/rock.png, f r/moss.png, and 1 p/rock.png.bak,
/// 2 r/stone, 3 swap, which are no pictures by their names. A project begins with a, b and d.
///
///   >ac   a gets the name c              )ac   the same, reported as a deleted file and then a new one
///   (ac   the same, new file first       ]ac   the folder of a gets the name of the folder of c
///   [ac   as >ac, and a scan lists the new name before the report
///   {ac   as [ac, and a new scene gets the picture between the scan and the report
///   }ac   as ]ac, reported file by file  +c    a new picture
///   -a    a is deleted                   ~a    a is edited
///   =a    a is edited by a program that saves it through a temporary file
///   S     the project starts again       C     a new clone starts
///   .     before a step: the project is closed
///
/// A step that changes nothing fails the test. Each picture has an import setting and a part, as a model has materials. The
/// open scenes are saved after each step, and each saved state stays as an older scene of the project.
class OrderedProject
{
  public:
    /// Makes the project. `label` is in the text of each file, so git never takes a file of one project for one of another.
    OrderedProject(std::filesystem::path folder, Identity identity, std::string label);

    /// The project of a colleague: a clone of `original` in `folder`, where its files and its table are already.
    OrderedProject(std::filesystem::path folder, const OrderedProject& original);

    ~OrderedProject();
    OrderedProject(OrderedProject&&) = default;

    void Play(std::string_view steps);

    /// The steps from now on are the ones of a branch. Call it before a colleague gets the clone.
    void StartBranch();

    /// Brings the files and the table of `folder`.
    void Take(const std::filesystem::path& folder, Arrival arrival);

    /// The scenes of a colleague are in the project from now on, and a picture that only the colleague moved has its name there.
    void TakeWorkOf(const OrderedProject& theirs);

    void Open();
    void Close();
    bool IsOpen() const { return m_Registry != nullptr; }

    /// Each scene that does not find its picture or the part of it, and each picture without its own import setting.
    ///
    /// A scene must show its own picture. When that file is gone, it must show a new picture at the last name of its own. It can
    /// show one that was moved there, or nothing.
    std::vector<Fault> FindFaults() const;

  private:
    struct Picture
    {
        char FirstName = 0;
        std::set<char> LastNames; ///< as a picture; two when both sides of a merge moved it
        bool IsMovedOnThisBranch = false;
        std::vector<GUID> InSavedScenes;
        GUID InOpenScene;
    };

    void Change(std::string_view step);
    void Rename(char from, char to, char report);
    void MoveFolder(char from, char to, bool isReportedFileByFile);
    void AddPicture(char name);
    void Edit(char name);
    void EditThroughATemporaryFile(char name);
    void SaveScenes();
    void TakeTable(const std::filesystem::path& folder);

    /// The picture `number` has the name `name` now.
    void MoveTo(int number, char name);
    bool TakeBackFromBackup(const std::filesystem::path& file, const std::filesystem::path& previousName);
    void ReportChanged(const std::filesystem::path& file);
    void ReportDeleted(const std::filesystem::path& file);
    void ReportRenamed(const std::filesystem::path& from, const std::filesystem::path& to);
    void ReportAllChanged(std::span<const std::filesystem::path> files);
    void ReportAllDeleted(std::span<const std::filesystem::path> files);

    bool Has(char name) const;
    std::filesystem::path PathOf(char name) const;
    char NameOf(const std::filesystem::path& file) const;
    std::optional<char> FindPicture(int number) const;
    std::optional<Fault> FindFaultOf(int number, const GUID& guid) const;

    std::filesystem::path m_Folder;
    std::filesystem::path m_Assets = m_Folder / "Assets";
    std::filesystem::path m_Table = m_Folder / "AssetDatabase.assetdb";
    std::filesystem::path m_Cache = m_Folder / ".Cache";
    Identity m_Identity;
    std::string m_Label;
    std::map<int, Picture> m_Pictures;
    int m_NextPicture = 0;
    int m_EditCount = 0;
    std::unique_ptr<AssetRegistry> m_Registry; // null while the project is closed
};

} // namespace GameEngine::AssetOrders

#pragma once

#include "Assets/AssetRegistry.h"
#include "AssetDatabase/AssetSourceSnapshot.h"
#include "AssetDatabase/IAssetStore.h"

#include <string>
#include <string_view>
#include <vector>

namespace GameEngine
{

/**
 * The file of a source's store (SourceEntry::DbFile): saves, the project's looks at a file that another program can
 * write too (version control, a second editor, a tool), and the folder times for its snapshot. A function that writes
 * requires the source's FlushInProgress claim.
 */

/// Saves the store and clears StoreDirty. A refused save sets the flag again and gives the reason.
bool SaveSourceStore(AssetRegistry::SourceEntry& source, AssetDatabase::StoreSaveWait wait, std::string* outError);

/// The last save of a source. What its file does not take is written to a file for the next session.
void SaveSourceStoreAtClose(AssetRegistry::SourceEntry& source, std::string_view when);

/// After the load of the store: says when a person must correct the file (merge markers, a line that is no row), and
/// joins the changes that the last session could not save.
void FinishSourceStoreLoad(AssetRegistry::SourceEntry& source);

/// Joins the rows that another program wrote. One file-system call when nobody did.
void JoinSourceStoreFile(AssetRegistry::SourceEntry& source);

/// JoinSourceStoreFile, except for a file that processes share, then a save when the store is dirty and the file rests.
/// What the file does not take, also while a person must correct it, is written to a file for the next session.
void SyncSourceStore(AssetRegistry::SourceEntry& source);

/// True while no periodic save may start, because another program wrote the file a moment ago.
bool MustSourceStoreFileRest(AssetRegistry::SourceEntry& source);

/// The folders of a source with their write times, for its snapshot: each folder that holds an asset of `records`, and
/// each folder below one that the ignore rules leave, also without an asset. The next start skips a folder whose time
/// is the same, so a folder that is not in the list would hide each file that comes into it. A folder that holds a file
/// without a record or without a content hash, that lacks the file of a row, that gives no time, or that changed and
/// was not read by the scan, gets a time that no folder has, so the next start walks it. A row that is marked as
/// missing does not count.
/// Asks the disk once for each folder, and reads only a folder whose time is another one than in the last session, or
/// that has a file of the last list without a record or a hash.
std::vector<AssetDatabase::AssetSourceSnapshotDirectory> CollectFolderTimes(
    const AssetRegistry::SourceEntry& source, const std::vector<AssetDatabase::AssetSourceSnapshotRecord>& records);

} // namespace GameEngine

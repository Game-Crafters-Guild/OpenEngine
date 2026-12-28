#pragma once

#include "Scripting/ScriptingABI.h"

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// Both resolve pathUtf8 (pathLength bytes) as AssetManager::ResolveAssetPath does and copy out under the AbiTextOut
// contract. Any thread while the engine runs, a path with a package alias too. A package that the Editor takes away
// during a call gives the answer of a package that is there or of one that is not, or NotFound when its folder is gone.

// Both read the game's content only. A path is the asset root or a package's alias and a colon, then names separated
// by '/', each a name that Windows, macOS and Linux all take: not empty, not ending in '.' or ' ', no Windows device
// name (CON, NUL, COM1 and the like, with any extension), and with none of < > : " | ? * \ and no control character.
// "." names the root as the whole path or right after the colon. A folder's path may end in one '/', a file's path
// that ReadFile reads not. Any other path, or a package alias that the game does not have, is GE_Result_InvalidArg
// on every platform, with a last error that names the path, the name and the reason.

// GameContent.ReadFile: the whole file, read as ReadFileBytesShared reads it. A null buffer with bufferLen 0 asks the
// size only, from the packed file's index or the disk with no read. GE_Result_NotFound when no file is there;
// GE_Result_Fail, with the last error naming the file, when it does not read or is 2 GiB or more.
GE_API GE_Result GE_CDECL GE_Content_ReadFile(const char* pathUtf8, int32_t pathLength, uint8_t* buffer,
                                              int32_t bufferLen, int32_t* outLen);

// GameContent.ListFolder: the names that ListContentOrDiskFolder gives for the folder, each followed by a NUL: the
// files, then the folders with a '/' at the end of each name, each group in name order, ASCII letter case ignored. A
// folder that neither the content nor the disk has gives no names.
GE_API GE_Result GE_CDECL GE_Content_ListFolder(const char* pathUtf8, int32_t pathLength, char* buffer,
                                                int32_t bufferLen, int32_t* outLen);

#ifdef __cplusplus
} // extern "C"
#endif

// The write and the move of the browser's storage, in place of those of Emscripten 6.0.5 (libwasmfs_opfs.js), which give
// EIO for each refusal of the browser. These keep the two causes that a user can end.

#if EMSCRIPTEN_VERSION != '6.0.5'
#error This file replaces _wasmfs_opfs_write_access and _wasmfs_opfs_move_file of Emscripten 6.0.5.
#error Compare both with libwasmfs_opfs.js of this version, set the version here, then run WebStorageBrowserSmoke.
#endif

addToLibrary({
  // The negative errno for the exception of a refused call: the storage of the site is full, or something else, such as
  // another tab, has the file open for writing. The open of libwasmfs_opfs.js gives EACCES for the second one too. The
  // console gets the browser's words for each other one.
  $browserStorageError: (e) => {
    if (e.name === 'QuotaExceededError') {
      return -{{{ cDefs.ENOSPC }}};
    }
    if (e.name === 'NoModificationAllowedError') {
      return -{{{ cDefs.EACCES }}};
    }
    err(`The browser's storage refused a call: ${e.name}: ${e.message}`);
    return e.name === 'TypeError' ? -{{{ cDefs.EINVAL }}} : -{{{ cDefs.EIO }}};
  },

  _wasmfs_opfs_write_access__deps: ['$wasmfsOPFSAccessHandles', '$browserStorageError'],
  _wasmfs_opfs_write_access: {{{ asyncIf(!PTHREADS) }}}(accessID, bufPtr, len, pos) => {
    let accessHandle = wasmfsOPFSAccessHandles.get(accessID);
    let data = HEAPU8.subarray(bufPtr, bufPtr + len);
    try {
      return {{{ awaitIf(!PTHREADS) }}}accessHandle.write(data, {at: pos});
    } catch (e) {
      return browserStorageError(e);
    }
  },

  _wasmfs_opfs_move_file__deps: ['$wasmfsOPFSFileHandles', '$wasmfsOPFSDirectoryHandles', '$wasmfsOPFSProxyFinish',
                                 '$browserStorageError'],
  _wasmfs_opfs_move_file: async (ctx, fileID, newParentID, namePtr, errPtr) => {
    let name = UTF8ToString(namePtr);
    let fileHandle = wasmfsOPFSFileHandles.get(fileID);
    let newDirHandle = wasmfsOPFSDirectoryHandles.get(newParentID);
    try {
      await fileHandle.move(newDirHandle, name);
    } catch (e) {
      let error = browserStorageError(e);
      {{{ makeSetValue('errPtr', 0, 'error', 'i32') }}};
    }
    wasmfsOPFSProxyFinish(ctx);
  },
});

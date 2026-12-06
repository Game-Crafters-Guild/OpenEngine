# fbtBlend (Vendored)

Vendored copy of the fbtBlend-Header-Only library by Flix01.

## Upstream

- Repository: https://github.com/Flix01/fbtBlend-Header-Only
- License: Zlib (see `LICENSE` next to this file)
- Commit pinned: `ddb0d3616f4f5ee7b45f62647b269f56f888816d`
- Commit date: 2026-03-19
- Commit message: "Added Blender 5.1 support in folder 501."

## Files vendored

| File | Source path in upstream | Bytes |
|---|---|---|
| `fbtBlend.h` | `405_LTS/fbtBlend.h` (with the local modifications below) | 548 977 upstream |
| `Blender.h`  | `405_LTS/Blender.h` (with the local modifications below) | 221 515 upstream |
| `LICENSE`    | `LICENSE`            |     900 |
| `fbtBlend.cpp` | (added by us — implementation shim) | ~2.6k |

## Blender version coverage

fbtBlend's `405_LTS/` folder targets Blender 4.0.x through 4.5 LTS.
This is the right tier for our current sample bundles (Blender 4.0.0,
4.0.2). It uses the OLD 12-byte `.blend` header format (`'BLENDER-v405'`
style); the upstream `501/` folder (Blender 5.x) introduced an
INCOMPATIBLE 17-byte header format that rejects every Blender 4.x file
as "Unknown header format version". A binary that needs both Blender
4.x and 5.x files would have to compile two TUs (one per folder) and
dispatch on the file header — captured as a Phase B5+ follow-up; not
needed for the user's three sample bundles.

Once the user provides a Blender 5.x sample, switch to a dual-TU build
(or to the next upstream commit that unifies both header readers).
**Currently-vendored coverage: Blender 2.79 (via SDNA fallback) to
4.5 LTS. Blender 5.0 / 5.1 files are NOT supported.**

## Compression dependencies

- **zlib** (`FBT_USE_GZ_FILE=1`) is required for `.blend` files saved by
  Blender < 3.0 (PM_COMPRESSED, gzip).
- **zstd** (`FBT_USE_ZSTD_FILE=1`) is required for `.blend` files saved
  by Blender >= 3.0 (zstd).

Both libraries are present transitively in our vcpkg build (zlib via
`harfbuzz`/`curl`/`ktx`; zstd via `curl`/`ffmpeg`). `Engine/CMakeLists.txt`
detects them via `find_package(ZLIB)` / `find_package(zstd CONFIG)`,
sets `GE_FBTBLEND_HAVE_ZLIB` / `GE_FBTBLEND_HAVE_ZSTD` accordingly, and
links what is found. Uncompressed `.blend` files always parse.

## Bumping to a newer commit

1. Identify a new commit on the upstream `master` branch.
2. Replace `fbtBlend.h` and `Blender.h` from the latest version folder.
   Keep the file names the same.
3. Re-apply the changes under "Local modifications" below, or drop the
   ones upstream has fixed on the same paths.
4. Replace `LICENSE` only if upstream changed it (rare; pure Zlib).
5. Update the commit hash + date + message above.
6. Build `Engine` target and run `BlendSmokeParseTests` (Phase B1) to
   confirm the bump still parses our 3 sample bundles and still rejects
   the hostile inputs cleanly.

## Local modifications

`Blender.h` forward-declares the unused `raw_data` instead of defining it as an empty struct (an empty struct differs in size between C and C++).

`fbtBlend.h` has these strict-build changes:

- `fbtCharHashKey`, `fbtSizeHashKey` and `fbtFixedString` explicitly default
  their copy assignment operators alongside their existing copy constructors.
- `fbtFile::reflect` uses `snprintf` with the version buffer size instead of
  the unbounded `sprintf`.

`fbtMemoryStream` also differs from the pinned upstream commit:

- Every release of `m_buffer` outside a reallocation goes through
  `fbtMemoryStream::release()`, which `delete[]`s it, nulls it and zeroes
  size, capacity and position. Upstream left `m_buffer` dangling after a
  failed zstd decode and the gzip fallback freed it again, so any
  compressed `.blend` that was not valid zstd (a gzip legacy file, a
  truncated file, junk) corrupted the heap (0xC0000374). Upstream also
  `free()`d `new[]` memory when `inflateInit2` failed, and took the
  caller's input as its own buffer on empty zstd input.
- The memory-buffer `open(const void*, FBTsize, StreamMode, bool)`
  releases the previous buffer before loading a new one.
- `gzipInflate` sets `m_size` to the inflated byte count before it grows
  the buffer (upstream's growth copied zero bytes and lost everything
  inflated so far), and an inflate error is a failed decode instead of a
  success with partial output.
- `gzipInflate` grows its buffer geometrically (by half the capacity plus
  half the input) instead of by a fixed half of the input, so inflating
  a highly compressed file copies linearly, not quadratically.
- The copy constructor and copy assignment are deleted: the stream owns
  `m_buffer`, and upstream's implicit copies would free it twice.

The block and type-table readers also differ, so a truncated `.blend`, or
one whose type tables are corrupt, is refused instead of read past its
buffer:

- `fbtChunk::read` refuses a block header the file ends inside, and
  `fbtFile::parseStreamImpl` refuses a block longer than the rest of the
  file before it allocates the block's declared length, and a short read
  after it, freeing the block. Upstream accepted any non-empty read, so a
  short header left the block's fields uninitialised and a short block
  handed its unread, uninitialised tail to the readers.
- `fbtBinTables::read` bounds every read of the SDNA tables by the
  block's length: each table tag and count, every name and type string
  (its terminator must lie inside the block), the type lengths and every
  struct entry. A struct's type, member count, member types and member
  names must index the tables read before it. A name's array dimensions
  stop at the end of the name and at `FBT_ARRAY_SLOTS`, are decimal digits,
  never empty or zero, and multiply to at most 65535 elements (a struct's
  length is 16 bits). Upstream scanned for `]` and for terminators without
  a bound and wrote `m_slots` past its end (a heap overflow on a truncated
  uncompressed file), and a zero dimension divided by zero when a data
  block was linked.

`fbtBinTables::compile` and `fbtFile::link` also differ, so a file whose
type tables are in bounds but whose struct layout or data blocks are corrupt
is refused with `FS_INV_READ` instead of read past a block or a buffer:

- `compile` refuses a struct that nests structs by value more than
  `fbtMaxStructNesting` deep (a struct that holds itself nests without end;
  upstream recursed until the stack overflowed), and type tables whose
  structs together flatten to more than `fbtMaxFlatMembers` elements and
  members (one budget for the whole table). `compile` and `read` return the
  result. `putMember` computes a member's length in 64 bits and marks the
  struct `fbtStruct::PAST_LENGTH` when a member ends past the struct's
  length.
- `>=` replaces upstream's `>` in the struct index compare of `link` (both
  loops), of `compile` and of `writeData`.
- `link` refuses a block whose struct index is not less than the struct
  count, a block of a struct marked `PAST_LENGTH`, a block whose count times
  its file struct's length passes the bytes that were read, a block of a
  struct of length zero that states a count, and a block whose count times
  its struct's length in memory passes `fbtMaxBlockBytes`. Each refusal has
  its own message.
- `link` marks a block whose file struct its first loop links to a struct in
  memory (`MemoryChunk::BLK_LINKED`), a block that it converts to the memory
  layout (`MemoryChunk::BLK_CONVERTED`) and a block that it copies as a pointer
  array (struct `Link`, `MemoryChunk::BLK_POINTER_ARRAY`). The second loop
  converts and frees only linked blocks. A pointer-to-pointer member resolves
  into a pointer array: a block that the first loop copied, or an unlinked
  block (a file whose struct 0 has no struct in memory stores its pointer
  arrays so). It refuses a converted block, and it stays null for a linked
  block that the first loop skipped, whose new block the second loop frees.
  Upstream read an unlinked block's unset struct id as struct 0 in the second
  loop, so it could free an array that a pointer-to-pointer member held, and
  it converted any block that such a member named, also a converted block
  that other pointers already held.
- When a pointer-to-pointer member converts a pointer array, `link` keeps the
  first loop's copy in `MemoryChunk::m_fileBlock` and the destructor frees it.
  No address that `link` gives out points to memory freed before the file
  object: a pointer resolved before the conversion still reads the array as
  the file holds it. Upstream freed that copy while other pointers held it.
  `link` also checks the converted array's allocation (`FS_BAD_ALLOC`).
- `link` leaves a pointer member null when the file member it is linked to is
  not a pointer (`fbtLinkCompiler::find` links members by base name and type,
  and the test samples hold such a member in `Panel`; upstream read an
  address from the value), and reads a pointer's first slot at the file's
  pointer width (upstream read 8 bytes from the 4-byte slot of a 32-bit file).
- The cast path reads each source element through the 8-byte scratch buffer
  that the swap path uses, and `link` refuses a number member longer than that
  buffer (upstream copied the file's length into it on the swap path, and read
  the cast straight from the source element).
- `fbtFile::parseStreamImpl` returns `link`'s own status (`FS_BAD_ALLOC` or
  `FS_INV_READ`) instead of `FS_LINK_FAILED`.

`BlendSmokeParseTests` feeds junk, a truncated zstd blend, a gzip legacy
blend, truncations of a minimal blend (raw and inside a valid gzip or zstd
archive), type tables cut short inside their block, type tables with an
index or an array dimension out of range, a block longer than its file, a
data block whose count or struct index is out of range, whose struct is
shorter than its members or of length zero, or whose size in memory passes
the limit, a struct that holds itself, type tables that flatten past the
budget, a number longer than the cast buffer, and a pointer to pointers
into a block of structs, through the in-memory parse the model loader uses,
and checks that a pointer member held as a value stays null, that a pointer
to pointers into an unlinked block resolves, that every address into a
converted pointer array stays allocated while the file lives, and that a
pointer to pointers of a 32-bit file is read at the file's pointer width.
Its sample sweep checks that each mesh and object with material slots holds
its material array. Run it under the ASan preset (`vs2026-x64-local-asan`) as well to see an overread as a
failure; its parse-time budget is relaxed there. `BlendModelLoadTests` loads
one corrupt file through the model loader and checks the error's text.

## Why vendored, not vcpkg

fbtBlend is two header files plus a 50-byte `LICENSE` and is not on
vcpkg. Vendoring (a) pins a commit hash for DNA-version
reproducibility, (b) follows existing engine practice for
`stb_image`, `tinygltf`, `ufbx`, and (c) avoids a vcpkg port
maintenance burden for a library that is still effectively a single
maintainer's project.

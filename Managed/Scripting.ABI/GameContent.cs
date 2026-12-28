using System;
using System.Collections.Generic;
using System.Runtime.InteropServices;
using System.Text;
using GameEngine.ECS.Internal;

namespace GameEngine.Scripting
{
    /// <summary>
    /// The game's own content files, such as its data files, read and listed as the engine reads its assets: an
    /// exported game reads them from its packed file, and a game in the editor or in development reads them from the
    /// project's folders. System.IO does not see a packed file, so read and list content with this class. Callable
    /// from any thread while the engine runs, a path with a package alias too. A thread of your own finishes its reads
    /// before the engine shuts down.
    /// </summary>
    public static class GameContent
    {
        private const int kFirstListBytes = 4 * 1024;

        /// <summary>
        /// The bytes of the content file at <paramref name="path"/>. Decode text with
        /// <c>Encoding.UTF8.GetString(bytes)</c>.
        /// </summary>
        /// <param name="path">
        /// The file's path relative to the project's asset root, with forward slashes and no slash at the start,
        /// such as <c>Data/levels.json</c>, or under a package's root with its alias, such as
        /// <c>mypackage:Data/levels.json</c>.
        /// </param>
        /// <returns>The file's bytes, or null when the game has no file at the path.</returns>
        /// <exception cref="ArgumentNullException"><paramref name="path"/> is null.</exception>
        /// <exception cref="ArgumentException">
        /// <paramref name="path"/> is empty, or one of its names between two slashes is one that Windows, macOS or
        /// Linux does not take: an empty name, a name that ends in a dot or a space (so <c>.</c> and <c>..</c> too),
        /// a Windows device name such as <c>CON</c>, <c>NUL.json</c> or <c>COM1.txt</c>, or a name with one of
        /// <c>&lt; &gt; : " | ? * \</c> or a control character. Also when the path ends in a slash, which names a
        /// folder, when the name before the first colon is no package alias the game has, as in <c>a.b:Data/x</c>, or
        /// nothing follows it. The message names the path, the name and the reason. Read other files with System.IO.
        /// </exception>
        /// <exception cref="InvalidOperationException">
        /// No engine runs. Also, with the file named in the message: the file is there and does not read, is 2 GiB or
        /// more, or changed size while it was read.
        /// </exception>
        public static byte[]? ReadFile(string path)
        {
            byte[] pathUtf8 = PathBytes(path, nameof(ReadFile));
            // The size comes from the packed file's index or the disk with no read; then one read fills the array.
            int rc = Native.ReadFile(pathUtf8, pathUtf8.Length, null, 0, out int size);
            if (rc == (int)NativeResult.NotFound)
                return null;
            ThrowIfFailed(rc, nameof(ReadFile), path);
            if (size == 0)
                return Array.Empty<byte>();
            if (size > Array.MaxLength)
                throw new InvalidOperationException(
                    $"GameContent.ReadFile: the file \"{path}\" is {size} bytes, more than the largest array .NET " +
                    $"makes (Array.MaxLength, {Array.MaxLength} bytes).");
            byte[] bytes = new byte[size];
            rc = Native.ReadFile(pathUtf8, pathUtf8.Length, bytes, bytes.Length, out int read);
            if (rc == (int)NativeResult.NotFound)
                return null;
            ThrowIfFailed(rc, nameof(ReadFile), path);
            if (read != size)
                throw new InvalidOperationException(
                    $"GameContent.ReadFile: the file \"{path}\" changed size while it was read ({size} bytes, then " +
                    $"{read}); read it when nothing writes it.");
            return bytes;
        }

        /// <summary>
        /// The files and the folders directly in the content folder at <paramref name="path"/>: those of an
        /// exported game's packed file and those on the disk. Each path is <paramref name="path"/>, a slash and the
        /// name, in the form that <see cref="ReadFile"/> takes; the asset root, listed as <c>.</c>, gives the name
        /// alone, and a package's root, listed as <c>mypackage:.</c>, gives the alias and the name.
        /// </summary>
        /// <param name="path">The folder's path, in the form that <see cref="ReadFile"/> takes.</param>
        /// <returns>The listing; empty lists when the game has no folder at the path.</returns>
        /// <exception cref="ArgumentNullException"><paramref name="path"/> is null.</exception>
        /// <exception cref="ArgumentException">
        /// As <see cref="ReadFile"/> throws it, except that a folder's path may end in one slash.
        /// </exception>
        /// <exception cref="InvalidOperationException">
        /// No engine runs, or the listing fails.
        /// </exception>
        public static ContentFolderListing ListFolder(string path)
        {
            byte[] pathUtf8 = PathBytes(path, nameof(ListFolder));
            byte[] buffer = new byte[kFirstListBytes];
            for (int attempt = 0; attempt < 4; ++attempt)
            {
                int rc = Native.ListFolder(pathUtf8, pathUtf8.Length, buffer, buffer.Length, out int size);
                ThrowIfFailed(rc, nameof(ListFolder), path);
                if (size <= buffer.Length)
                    return ParseListing(path, buffer, size);
                buffer = new byte[size];
            }
            throw new InvalidOperationException(
                $"GameContent.ListFolder: the folder \"{path}\" changed at each listing; list it when nothing " +
                "writes it.");
        }

        private static byte[] PathBytes(string path, string call)
        {
            ArgumentNullException.ThrowIfNull(path);
            if (path.Length == 0)
                throw new ArgumentException($"GameContent.{call} needs a path, such as \"Data/levels.json\".",
                                            nameof(path));
            return Encoding.UTF8.GetBytes(path);
        }

        // What a listed name follows: nothing for the asset root ("."), "alias:" for a package's root ("alias:.").
        private static string ListedPathPrefix(string folder)
        {
            string trimmed = folder.TrimEnd('/');
            if (trimmed == ".")
                return string.Empty;
            if (trimmed.EndsWith(":.", StringComparison.Ordinal))
                return trimmed[..^1];
            return trimmed + "/";
        }

        // The listing text holds each name followed by a NUL; a folder's name ends in '/'.
        private static ContentFolderListing ParseListing(string folder, byte[] text, int size)
        {
            string prefix = ListedPathPrefix(folder);
            var files = new List<string>();
            var folders = new List<string>();
            int start = 0;
            for (int i = 0; i < size; ++i)
            {
                if (text[i] != 0)
                    continue;
                string name = Encoding.UTF8.GetString(text, start, i - start);
                if (name.EndsWith('/'))
                    folders.Add(prefix + name.TrimEnd('/'));
                else
                    files.Add(prefix + name);
                start = i + 1;
            }
            return new ContentFolderListing(files, folders);
        }

        private static void ThrowIfFailed(int rc, string call, string path)
        {
            if (rc == (int)NativeResult.Ok)
                return;
            if (rc == (int)NativeResult.NotInitialized)
                throw new InvalidOperationException(
                    $"GameContent.{call}: no engine runs; read and list content files while the engine runs.");
            string error = ScriptLastError.Read();
            if (rc == (int)NativeResult.InvalidArg)
                throw new ArgumentException(error.Length > 0 ? error : $"GameContent.{call} refused \"{path}\".",
                                            nameof(path));
            throw new InvalidOperationException(error.Length > 0
                ? error
                : $"GameContent.{call} failed for \"{path}\": {(NativeResult)rc}");
        }

        private static class Native
        {
            private const string DllName = "GameEngine.Native";

            [DllImport(DllName, EntryPoint = "GE_Content_ReadFile", CallingConvention = CallingConvention.Cdecl)]
            public static extern int ReadFile(byte[] pathUtf8, int pathLength, byte[]? buffer, int bufferLen,
                                              out int outLen);

            [DllImport(DllName, EntryPoint = "GE_Content_ListFolder", CallingConvention = CallingConvention.Cdecl)]
            public static extern int ListFolder(byte[] pathUtf8, int pathLength, byte[] buffer, int bufferLen,
                                                out int outLen);
        }
    }
}

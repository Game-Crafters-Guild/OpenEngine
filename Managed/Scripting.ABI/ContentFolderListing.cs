using System.Collections.Generic;

namespace GameEngine.Scripting
{
    /// <summary>
    /// The files and the folders directly in one content folder (<see cref="GameContent.ListFolder"/>), each list in
    /// name order, ASCII letter case ignored.
    /// </summary>
    public sealed class ContentFolderListing
    {
        internal ContentFolderListing(IReadOnlyList<string> files, IReadOnlyList<string> folders)
        {
            Files = files;
            Folders = folders;
        }

        /// <summary>The paths of the files, each in the form that <see cref="GameContent.ReadFile"/> takes.</summary>
        public IReadOnlyList<string> Files { get; }

        /// <summary>The paths of the folders, each in the form that <see cref="GameContent.ListFolder"/> takes.</summary>
        public IReadOnlyList<string> Folders { get; }
    }
}

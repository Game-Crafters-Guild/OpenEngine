using System;
using System.IO;
using System.Linq;
using System.Runtime.InteropServices;
using System.Text;
using GameEngine.Scripting;
using NUnit.Framework;

namespace GameEngine.ManagedBindingTests
{
    /// <summary>
    /// GameContent through the real GameEngine.Native: a script reads a file that only a mounted packed file holds, a
    /// missing file reads as null, a script lists a folder that only the packed file holds, a package lists and reads
    /// by its alias, and a path outside the game's content or with a bad alias is refused.
    /// </summary>
    [NonParallelizable]
    public class GameContentBindingTests
    {
        private const string kScene = "BindingTestScene";

        [DllImport(kScene, CallingConvention = CallingConvention.Cdecl)]
        private static extern int GE_TestScene_MountPackedFile(
            [MarshalAs(UnmanagedType.LPUTF8Str)] string? archivePath,
            [MarshalAs(UnmanagedType.LPUTF8Str)] string? entries, byte[]? bytes, int size);

        [DllImport(kScene, CallingConvention = CallingConvention.Cdecl)]
        private static extern int GE_TestScene_RegisterPackage([MarshalAs(UnmanagedType.LPUTF8Str)] string alias,
                                                               [MarshalAs(UnmanagedType.LPUTF8Str)] string? root);

        private string m_Folder = string.Empty;

        /// <summary>A folder of its own for each test's packed file.</summary>
        [SetUp]
        public void MakeFolder()
        {
            m_Folder = Path.Combine(Path.GetTempPath(), "ge-game-content-" + Guid.NewGuid().ToString("N"));
            Directory.CreateDirectory(m_Folder);
        }

        /// <summary>Unmounts the packed file and removes the folder.</summary>
        [TearDown]
        public void UnmountAndRemoveFolder()
        {
            GE_TestScene_MountPackedFile(null, null, null, 0);
            Directory.Delete(m_Folder, recursive: true);
        }

        // Mounts a packed file that holds `bytes` at each of `entries`.
        private void Mount(byte[]? bytes, params string[] entries)
        {
            string archive = Path.Combine(m_Folder, "Content.gepak");
            Assert.That(GE_TestScene_MountPackedFile(archive, string.Join('\n', entries), bytes, bytes?.Length ?? 0),
                        Is.EqualTo(0));
        }

        /// <summary>A script reads the bytes of a file that only the packed file holds.</summary>
        [Test]
        public void AScriptReadsAFileThatOnlyThePackedFileHolds()
        {
            const string path = "Data/GameContentBindingPackedOnly.json";
            Assert.That(GameContent.ReadFile(path), Is.Null, "the file is not on the disk and nothing is mounted");

            byte[] bytes = Encoding.UTF8.GetBytes("{\"levels\": \"" + new string('x', 40 * 1024) + "\"}");
            Mount(bytes, path);
            Assert.That(GameContent.ReadFile(path), Is.EqualTo(bytes));
            Assert.That(GameContent.ReadFile("Data/GameContentBindingNoSuchFile.json"), Is.Null);
        }

        /// <summary>
        /// A script lists a folder that only the packed file holds, one level at a time, and reads a listed file by
        /// its listed path.
        /// </summary>
        [Test]
        public void AScriptListsAFolderThatOnlyThePackedFileHolds()
        {
            const string root = "Data/GameContentBindingListed";
            byte[] bytes = Encoding.UTF8.GetBytes("{\"wave\": 1}");
            Mount(bytes, root + "/Waves/first.json");
            ContentFolderListing top = GameContent.ListFolder(root);
            Assert.That(top.Files, Is.Empty);
            Assert.That(top.Folders, Is.EqualTo(new[] { root + "/Waves" }));
            ContentFolderListing waves = GameContent.ListFolder(top.Folders[0]);
            Assert.That(waves.Files, Is.EqualTo(new[] { root + "/Waves/first.json" }));
            Assert.That(waves.Folders, Is.Empty);
            Assert.That(GameContent.ReadFile(waves.Files[0]), Is.EqualTo(bytes));
            Assert.That(GameContent.ListFolder("Data/GameContentBindingNoSuchFolder").Files, Is.Empty);
        }

        /// <summary>An empty packed file reads as an empty array, not as null.</summary>
        [Test]
        public void AScriptReadsAnEmptyPackedFileAsNoBytes()
        {
            const string path = "Data/GameContentBindingEmpty.json";
            Mount(null, path);
            Assert.That(GameContent.ReadFile(path), Is.Not.Null.And.Empty);
        }

        /// <summary>The asset root lists as "." and gives each path without a "./" at its start.</summary>
        [Test]
        public void AScriptListsTheAssetRootByADot()
        {
            const string folder = "GameContentBindingAtTheRoot";
            byte[] bytes = Encoding.UTF8.GetBytes("root");
            Mount(bytes, folder + "/first.json");
            ContentFolderListing root = GameContent.ListFolder(".");
            Assert.That(root.Folders, Does.Contain(folder));
            Assert.That(root.Files.Concat(root.Folders).Where(path => path.StartsWith("./", StringComparison.Ordinal)),
                        Is.Empty);
            Assert.That(GameContent.ReadFile(GameContent.ListFolder(folder).Files.Single()), Is.EqualTo(bytes));
        }

        /// <summary>A listing longer than the first buffer of 4 KiB is read whole.</summary>
        [Test]
        public void AScriptListsAFolderPastTheFirstBuffer()
        {
            const string folder = "Data/GameContentBindingLong";
            string[] entries = Enumerable.Range(0, 100)
                                   .Select(index => $"{folder}/{index:D3}-{new string('n', 60)}.json")
                                   .ToArray();
            Mount(new byte[] { 1 }, entries);
            ContentFolderListing listing = GameContent.ListFolder(folder);
            Assert.That(listing.Files.Sum(path => path.Length - folder.Length), Is.GreaterThan(4 * 1024));
            Assert.That(listing.Files, Is.EqualTo(entries));
        }

        /// <summary>A name with letters outside ASCII lists and reads by its listed path.</summary>
        [Test]
        public void AScriptListsAndReadsANameOutsideAscii()
        {
            const string folder = "Data/GameContentBindingÉtoile";
            const string path = folder + "/日本語-Ünïcode.json";
            byte[] bytes = Encoding.UTF8.GetBytes("{\"name\": \"é\"}");
            Mount(bytes, path);
            Assert.That(GameContent.ListFolder(folder).Files, Is.EqualTo(new[] { path }));
            Assert.That(GameContent.ReadFile(path), Is.EqualTo(bytes));
        }

        /// <summary>
        /// Names that Windows, macOS and Linux all take read and list, with a package alias and without: a leading
        /// dot, a space and two dots inside a name, a folder's path with one slash at its end, and an alias with one
        /// slash after its colon. A file's path with a slash at its end names a folder, and ReadFile refuses it.
        /// </summary>
        [Test]
        public void AScriptReadsAndListsAPathOfPlainNames()
        {
            const string folder = "Data/GameContentBindingPlain";
            byte[] bytes = Encoding.UTF8.GetBytes("{\"plain\": 1}");
            Mount(bytes, folder + "/.b c..d.json");
            Assert.That(GameContent.ReadFile(folder + "/.b c..d.json"), Is.EqualTo(bytes));
            Assert.That(GameContent.ReadFile("Assets/" + folder + "/.b c..d.json"), Is.EqualTo(bytes));
            Assert.That(GameContent.ListFolder(folder + "/").Files, Is.EqualTo(new[] { folder + "/.b c..d.json" }));
            var fileAsFolder = Assert.Throws<ArgumentException>(() => GameContent.ReadFile(folder + "/.b c..d.json/"));
            Assert.That(fileAsFolder!.Message, Does.Contain("ends in '/', which names a folder"));
            string alias = "gamecontentbinding" + Guid.NewGuid().ToString("N")[..8];
            string root = Path.Combine(m_Folder, "Package");
            Directory.CreateDirectory(Path.Combine(root, "Data"));
            File.WriteAllBytes(Path.Combine(root, "Data", "pkg.json"), bytes);
            Assert.That(GE_TestScene_RegisterPackage(alias, root), Is.EqualTo(0));
            try
            {
                Assert.That(GameContent.ReadFile(alias + ":/Data/pkg.json"), Is.EqualTo(bytes));
                Assert.That(GameContent.ListFolder(alias + ":./").Folders, Is.EqualTo(new[] { alias + ":Data" }));
            }
            finally
            {
                GE_TestScene_RegisterPackage(alias, null);
            }
        }

        /// <summary>
        /// Each spelling of a root or a folder that the calls take lists, and the first folder and the first file it
        /// gives list and read again. A package's root written with '/.' after the colon is refused, with the
        /// spelling to use.
        /// </summary>
        [Test]
        public void AScriptPassesBackTheFirstListedPathsOfEachRootSpelling()
        {
            const string folder = "Data/GameContentBindingRoundTrip";
            byte[] bytes = Encoding.UTF8.GetBytes("{\"round\": 1}");
            Mount(bytes, "GameContentBindingRoundTrip.json", folder + "/a.json", folder + "/Sub/b.json");
            string alias = "gamecontentbinding" + Guid.NewGuid().ToString("N")[..8];
            string root = Path.Combine(m_Folder, "Package");
            Directory.CreateDirectory(Path.Combine(root, "Data", "Sub"));
            File.WriteAllBytes(Path.Combine(root, "top.json"), bytes);
            File.WriteAllBytes(Path.Combine(root, "Data", "pkg.json"), bytes);
            File.WriteAllBytes(Path.Combine(root, "Data", "Sub", "c.json"), bytes);
            Assert.That(GE_TestScene_RegisterPackage(alias, root), Is.EqualTo(0));
            try
            {
                string[] spellings = { ".", "./", folder, folder + "/", alias + ":.", alias + ":./", alias + ":/Data",
                                       alias + ":Data/" };
                foreach (string spelling in spellings)
                {
                    ContentFolderListing listing = GameContent.ListFolder(spelling);
                    Assert.That(listing.Folders, Is.Not.Empty, spelling);
                    Assert.That(listing.Files, Is.Not.Empty, spelling);
                    Assert.DoesNotThrow(() => GameContent.ListFolder(listing.Folders[0]), spelling);
                    Assert.That(GameContent.ReadFile(listing.Files[0]), Is.Not.Null, spelling);
                }
                foreach (string spelling in new[] { alias + ":/.", alias + ":/./" })
                {
                    var refused = Assert.Throws<ArgumentException>(() => GameContent.ListFolder(spelling));
                    Assert.That(refused!.Message, Does.Contain($"write the root as '{alias}:.'"), spelling);
                }
            }
            finally
            {
                GE_TestScene_RegisterPackage(alias, null);
            }
        }

        /// <summary>
        /// A path with a name that Windows, macOS or Linux does not take, or with a bad alias, throws
        /// ArgumentException on every platform, with a message that names the path (control characters as \xNN)
        /// and the reason. The rule is the native one: the message is the native call's.
        /// </summary>
        [TestCase("/Data/levels.json", "", "has an empty name")]
        [TestCase("Data//levels.json", "", "has an empty name")]
        [TestCase("\\Data\\levels.json", "", "separate folders with '/'")]
        [TestCase("Data\\levels.json", "", "separate folders with '/'")]
        [TestCase("C:/Data/levels.json", "", "drive letter")]
        [TestCase("C:", "", "drive letter")]
        [TestCase("../levels.json", "", "ends in a dot or a space")]
        [TestCase("Data/../../levels.json", "", "ends in a dot or a space")]
        [TestCase("Assets/../levels.json", "", "ends in a dot or a space")]
        [TestCase("./../levels.json", "", "ends in a dot or a space")]
        [TestCase("Data/a/../levels.json", "", "ends in a dot or a space")]
        [TestCase("Data/levels.json ", "", "ends in a dot or a space")]
        [TestCase("Assets/C:../levels.json", "", "ends in a dot or a space")]
        [TestCase("Data/C:/levels.json", "", "which no Windows file name holds")]
        [TestCase("Data/a:b.json", "", "which no Windows file name holds")]
        [TestCase("Data/GameContentBinding:colon.json", "", "which no Windows file name holds")]
        [TestCase("Data/a?b.json", "", "which no Windows file name holds")]
        [TestCase("..\0x", "..\\x00x", "which no Windows file name holds")]
        [TestCase("Data/levels.json\0", "Data/levels.json\\x00", "which no Windows file name holds")]
        [TestCase("project:C:../levels.json", "", "ends in a dot or a space")]
        [TestCase("project://server/x/../../a.json", "", "has an empty name")]
        [TestCase("project:/??/x/../../a.json", "", "which no Windows file name holds")]
        [TestCase("project:", "", "nothing after it")]
        [TestCase("project:/", "", "nothing after it")]
        [TestCase("a.b:Data/levels.json", "", "no package alias")]
        [TestCase("Data/CON", "", "which Windows opens as a device")]
        [TestCase("Data/nul.json", "", "which Windows opens as a device")]
        [TestCase("Data/Com1 .txt", "", "which Windows opens as a device")]
        [TestCase("Data/conin$.log", "", "which Windows opens as a device")]
        public void AScriptGetsAPathOfNamesThatSomeSystemDoesNotTakeRefused(string path, string written, string reason)
        {
            string shown = $"'{(written.Length > 0 ? written : path)}'";
            var read = Assert.Throws<ArgumentException>(() => GameContent.ReadFile(path));
            Assert.That(read!.Message, Does.Contain(shown).And.Contain(reason).And.Contain("System.IO"));
            var list = Assert.Throws<ArgumentException>(() => GameContent.ListFolder(path));
            Assert.That(list!.Message, Does.Contain(shown).And.Contain(reason).And.Contain("GE_Content_ListFolder"));
        }

        /// <summary>A null path throws ArgumentNullException, and an empty one ArgumentException.</summary>
        [Test]
        public void AScriptGetsANullOrEmptyPathRefused()
        {
            Assert.Throws<ArgumentNullException>(() => GameContent.ReadFile(null!));
            Assert.Throws<ArgumentNullException>(() => GameContent.ListFolder(null!));
            Assert.Throws<ArgumentException>(() => GameContent.ReadFile(string.Empty));
            Assert.Throws<ArgumentException>(() => GameContent.ListFolder(string.Empty));
        }

        /// <summary>A folder's path reads as null, a folder of the packed file and a folder on the disk.</summary>
        [Test]
        public void AScriptReadsAFolderAsNull()
        {
            Mount(new byte[] { 1 }, "Data/GameContentBindingPackedFolder/a.json");
            Assert.That(GameContent.ReadFile("Data/GameContentBindingPackedFolder"), Is.Null);
            string alias = "gamecontentbinding" + Guid.NewGuid().ToString("N")[..8];
            string root = Path.Combine(m_Folder, "Package");
            Directory.CreateDirectory(Path.Combine(root, "Data"));
            Assert.That(GE_TestScene_RegisterPackage(alias, root), Is.EqualTo(0));
            try
            {
                Assert.That(GameContent.ReadFile(alias + ":Data"), Is.Null);
            }
            finally
            {
                GE_TestScene_RegisterPackage(alias, null);
            }
        }

        /// <summary>A path with a package alias that the game does not have throws, naming the alias.</summary>
        [Test]
        public void AScriptGetsTheUnknownPackageAliasNamed()
        {
            const string path = "nosuchpackage:Data/levels.json";
            var read = Assert.Throws<ArgumentException>(() => GameContent.ReadFile(path));
            Assert.That(read!.Message, Does.Contain("'nosuchpackage'"));
            var list = Assert.Throws<ArgumentException>(() => GameContent.ListFolder("nosuchpackage:Data"));
            Assert.That(list!.Message, Does.Contain("'nosuchpackage'"));
        }

        /// <summary>
        /// A package's root lists by its alias and a dot, and each listed path starts with the alias; a listed folder
        /// lists, and a listed file reads, through the alias.
        /// </summary>
        [Test]
        public void AScriptListsAndReadsAPackageByItsAlias()
        {
            string alias = "gamecontentbinding" + Guid.NewGuid().ToString("N")[..8];
            string root = Path.Combine(m_Folder, "Package");
            Directory.CreateDirectory(Path.Combine(root, "Data"));
            byte[] bytes = Encoding.UTF8.GetBytes("{\"package\": 1}");
            File.WriteAllBytes(Path.Combine(root, "Data", "pkg.json"), bytes);
            Assert.That(GE_TestScene_RegisterPackage(alias, root), Is.EqualTo(0));
            try
            {
                ContentFolderListing top = GameContent.ListFolder(alias + ":.");
                Assert.That(top.Files, Is.Empty);
                Assert.That(top.Folders, Is.EqualTo(new[] { alias + ":Data" }));
                ContentFolderListing data = GameContent.ListFolder(top.Folders[0]);
                Assert.That(data.Files, Is.EqualTo(new[] { alias + ":Data/pkg.json" }));
                Assert.That(GameContent.ReadFile(data.Files[0]), Is.EqualTo(bytes));
            }
            finally
            {
                GE_TestScene_RegisterPackage(alias, null);
            }
        }
    }
}

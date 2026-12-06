using System;
using System.Collections.Generic;
using System.IO;
using System.Reflection;
using NUnit.Framework;

namespace GameEngine.CoreBridgeTests
{
    /// <summary>
    /// The managed probes for the engine's assemblies and the trace file use the staged folders only: with a
    /// working directory of its own, that directory is never searched or written. The tests read the folder lists
    /// that the probes use, not the probes: a search added inside a probe itself is not caught here.
    /// </summary>
    [NonParallelizable]
    public class StagedFolderTests
    {
        private const string kCoreBridge = "GameEngine.CoreBridge.CoreBridge, GameEngine.CoreBridge";
        private const string kHotReloadManager = "GameEngine.HotReload.HotReloadManager, GameEngine.HotReload";

        private string m_SavedWorkingDirectory = string.Empty;
        private string m_WorkingDirectory = string.Empty;

        /// <summary>A fresh, empty working directory per test.</summary>
        [SetUp]
        public void SetUp()
        {
            m_SavedWorkingDirectory = Directory.GetCurrentDirectory();
            m_WorkingDirectory = Path.Combine(Path.GetTempPath(), "GE_StagedFolder_" + Guid.NewGuid().ToString("N"));
            Directory.CreateDirectory(m_WorkingDirectory);
            Directory.SetCurrentDirectory(m_WorkingDirectory);
        }

        /// <summary>The working directory restored and the folder removed.</summary>
        [TearDown]
        public void TearDown()
        {
            Directory.SetCurrentDirectory(m_SavedWorkingDirectory);
            try { Directory.Delete(m_WorkingDirectory, recursive: true); } catch { }
        }

        private static object? InvokePrivateStatic(string typeName, string methodName)
        {
            MethodInfo? method = Type.GetType(typeName, throwOnError: true)!.GetMethod(methodName, BindingFlags.Static | BindingFlags.NonPublic);
            Assert.That(method, Is.Not.Null, $"{typeName} has no private static {methodName}");
            return method!.Invoke(null, null);
        }

        private static string Normalized(string folder) => Path.TrimEndingDirectorySeparator(Path.GetFullPath(folder));

        private void AssertStagedOnly(IEnumerable<string> folders, string probe)
        {
            var list = new List<string>(folders);
            Assert.That(list, Is.Not.Empty, $"{probe} searches no folder");
            foreach (string folder in list)
                Assert.That(Normalized(folder), Is.Not.EqualTo(Normalized(m_WorkingDirectory)).IgnoreCase, $"{probe} searches the working directory");
        }

        /// <summary>The HotReload assembly probe searches the staged folders and not the working directory.</summary>
        [Test]
        public void HotReloadAssemblyProbeSkipsTheWorkingDirectory()
        {
            AssertStagedOnly((string[])InvokePrivateStatic(kCoreBridge, "StagedHotReloadFolders")!, "CoreBridge.StagedHotReloadFolders");
        }

        /// <summary>
        /// The probe for the shared engine assemblies and the editor assembly searches the staged folders and not
        /// the working directory.
        /// </summary>
        [Test]
        public void EngineAndEditorAssemblyProbeSkipsTheWorkingDirectory()
        {
            AssertStagedOnly((IReadOnlyList<string>)InvokePrivateStatic(kHotReloadManager, "StagedManagedFolders")!, "HotReloadManager.StagedManagedFolders");
        }

        /// <summary>The verbose trace file is beside the executable and not in the working directory.</summary>
        [Test]
        public void TraceFileIsNotInTheWorkingDirectory()
        {
            string tracePath = (string)InvokePrivateStatic(kCoreBridge, "DebugTracePath")!;
            Assert.That(tracePath, Is.Not.Empty);
            Assert.That(Normalized(Path.GetDirectoryName(tracePath)!), Is.EqualTo(Normalized(Path.GetDirectoryName(Environment.ProcessPath)!)).IgnoreCase);
            Assert.That(Normalized(Path.GetDirectoryName(tracePath)!), Is.Not.EqualTo(Normalized(m_WorkingDirectory)).IgnoreCase);
        }
    }
}

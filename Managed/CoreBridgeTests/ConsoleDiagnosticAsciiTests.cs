using System;
using System.Collections.Generic;
using System.IO;
using System.Linq;
using System.Reflection;
using System.Runtime.CompilerServices;
using System.Runtime.Loader;
using System.Text;
using Microsoft.CodeAnalysis;
using Microsoft.CodeAnalysis.CSharp;
using Microsoft.CodeAnalysis.CSharp.Syntax;
using NUnit.Framework;

namespace GameEngine.CoreBridgeTests
{
    /// <summary>
    /// The literal text of managed console diagnostics is ASCII, so that the Editor's faces and a console in any code page show it as written.
    /// </summary>
    [NonParallelizable]
    public class ConsoleDiagnosticAsciiTests
    {
        private static readonly Type s_CoreBridgeType =
            Type.GetType("GameEngine.CoreBridge.CoreBridge, GameEngine.CoreBridge", throwOnError: true)!;

        private static readonly Type s_HotReloadType =
            Type.GetType("GameEngine.HotReload.HotReloadManager, GameEngine.HotReload", throwOnError: true)!;

        private static string ManagedRoot([CallerFilePath] string sourcePath = "")
            => Path.GetFullPath(Path.Combine(Path.GetDirectoryName(sourcePath)!, ".."));

        private static void AssertAsciiOnly(string text, string context)
        {
            var violations = new List<string>();
            int lineNumber = 1;
            foreach (Rune rune in text.EnumerateRunes())
            {
                if (rune.Value == '\n')
                {
                    lineNumber++;
                    continue;
                }
                if (rune.Value > 0x7F)
                {
                    violations.Add($"line {lineNumber}: U+{rune.Value:X4}");
                }
            }

            Assert.That(violations, Is.Empty,
                $"{context} emitted non-ASCII characters: {string.Join(", ", violations)}\nOutput:\n{text}");
        }

        private static unsafe object BoxNullBytePointer() => Pointer.Box(null, typeof(byte*));

        private static void ClearPreloadedContext()
        {
            FieldInfo? lockField = s_HotReloadType.GetField("m_Lock", BindingFlags.Static | BindingFlags.NonPublic);
            FieldInfo? preloadedField = s_HotReloadType.GetField("m_Preloaded", BindingFlags.Static | BindingFlags.NonPublic);
            if (preloadedField == null)
                return;

            object? preloaded;
            object? sync = lockField?.GetValue(null);
            if (sync != null)
            {
                lock (sync)
                {
                    preloaded = preloadedField.GetValue(null);
                    preloadedField.SetValue(null, null);
                }
            }
            else
            {
                preloaded = preloadedField.GetValue(null);
                preloadedField.SetValue(null, null);
            }

            if (preloaded != null)
            {
                object? context = preloaded.GetType()
                    .GetField("Context", BindingFlags.Instance | BindingFlags.Public | BindingFlags.NonPublic)
                    ?.GetValue(preloaded);
                if (context is AssemblyLoadContext alc)
                {
                    try { alc.Unload(); } catch { }
                }
            }
        }

        private static bool IsConsoleWriteCall(InvocationExpressionSyntax invocation)
        {
            if (invocation.Expression is not MemberAccessExpressionSyntax access)
                return false;

            string methodName = access.Name.Identifier.ValueText;
            if (methodName != "Write" && methodName != "WriteLine")
                return false;

            return IsConsoleOrStandardStream(access.Expression);
        }

        private static bool IsConsoleOrStandardStream(ExpressionSyntax receiver)
        {
            if (IsConsoleType(receiver))
                return true;

            if (receiver is MemberAccessExpressionSyntax streamAccess)
            {
                string streamName = streamAccess.Name.Identifier.ValueText;
                if ((streamName == "Out" || streamName == "Error") && IsConsoleType(streamAccess.Expression))
                    return true;
            }

            return false;
        }

        private static bool IsConsoleType(ExpressionSyntax expr) => expr switch
        {
            IdentifierNameSyntax id => id.Identifier.ValueText == "Console",
            MemberAccessExpressionSyntax access => access.Name.Identifier.ValueText == "Console",
            _ => false,
        };

        private static bool IsExcludedManagedPath(string managedRoot, string filePath)
        {
            string relative = Path.GetRelativePath(managedRoot, filePath);
            string[] segments = relative.Split(Path.DirectorySeparatorChar, Path.AltDirectorySeparatorChar);
            for (int i = 0; i < segments.Length - 1; i++)
            {
                string segment = segments[i];
                if (segment.Equals("bin", StringComparison.OrdinalIgnoreCase) ||
                    segment.Equals("obj", StringComparison.OrdinalIgnoreCase) ||
                    segment.Equals("HostRuntime", StringComparison.OrdinalIgnoreCase) ||
                    segment.Equals("CompileServerStub", StringComparison.OrdinalIgnoreCase) ||
                    segment.Contains("Tests", StringComparison.OrdinalIgnoreCase) ||
                    segment.Contains("Smoke", StringComparison.OrdinalIgnoreCase))
                {
                    return true;
                }
            }

            return false;
        }

        /// <summary>
        /// CoreBridge.LoadFromBytesCore prints ASCII-only diagnostics when given an empty buffer.
        /// </summary>
        [Test]
        public void CoreBridgeLoadFromBytesEmptyBufferPrintsAsciiOnly()
        {
            MethodInfo ensureHrm = s_CoreBridgeType.GetMethod(
                "EnsureHotReloadTypeLoaded", BindingFlags.Static | BindingFlags.NonPublic)!;
            Assert.That((bool)ensureHrm.Invoke(null, null)!, Is.True, "HotReloadManager failed to load");

            MethodInfo loadFromBytes = s_CoreBridgeType.GetMethod(
                "LoadFromBytesCore", BindingFlags.Static | BindingFlags.NonPublic)!;

            TextWriter savedOut = Console.Out;
            var captured = new StringWriter();
            try
            {
                Console.SetOut(TextWriter.Synchronized(captured));
                int rc = (int)loadFromBytes.Invoke(null, new object[] { BoxNullBytePointer(), 0u })!;
                Assert.That(rc, Is.EqualTo(-2));
            }
            finally
            {
                Console.SetOut(savedOut);
            }

            string output = captured.ToString();
            Assert.That(output, Does.Contain("[CoreBridge]"));
            Assert.That(output, Does.Contain("LoadFromBytesCore got empty buffer"));
            AssertAsciiOnly(output, "CoreBridge.LoadFromBytesCore (empty buffer)");
        }

        /// <summary>
        /// CoreBridge prints ASCII-only diagnostics when HotReloadManager is unavailable.
        /// </summary>
        [Test]
        public void CoreBridgeMissingHotReloadDiagnosticsPrintAsciiOnly()
        {
            FieldInfo switchesField = s_CoreBridgeType.GetField(
                "s_hostSwitches", BindingFlags.Static | BindingFlags.NonPublic)!;
            MethodInfo loadFromBytes = s_CoreBridgeType.GetMethod(
                "LoadFromBytesCore", BindingFlags.Static | BindingFlags.NonPublic)!;
            MethodInfo callUserScripts = s_CoreBridgeType.GetMethod(
                "CallUserScriptsMethodCore", BindingFlags.Static | BindingFlags.NonPublic)!;
            MethodInfo callInDomain = s_CoreBridgeType.GetMethod(
                "CallUserScriptsMethodInDomain", BindingFlags.Static | BindingFlags.NonPublic)!;

            object previousSwitches = switchesField.GetValue(null)!;
            object forceFailure = Enum.Parse(switchesField.FieldType, "ForceHrmCapabilityFailure");

            TextWriter savedOut = Console.Out;
            var captured = new StringWriter();
            try
            {
                switchesField.SetValue(null, forceFailure);
                Console.SetOut(TextWriter.Synchronized(captured));

                Assert.That((int)loadFromBytes.Invoke(null, new object[] { BoxNullBytePointer(), 0u })!, Is.EqualTo(-3));
                Assert.That((int)callUserScripts.Invoke(null, new object[] { BoxNullBytePointer(), 0u })!, Is.EqualTo(-3));
                Assert.That((int)callInDomain.Invoke(null, new object[] { 0UL, BoxNullBytePointer(), 0u })!, Is.EqualTo(-3));
            }
            finally
            {
                Console.SetOut(savedOut);
                switchesField.SetValue(null, previousSwitches);
            }

            string output = captured.ToString();
            Assert.That(output, Does.Contain("HRM type not loaded in LoadFromBytesCore"));
            Assert.That(output, Does.Contain("HotReload type not found (EnsureHotReloadTypeLoaded failed)"));
            Assert.That(output, Does.Contain("EnsureHotReloadTypeLoaded returned false in InvokeInDomain"));
            AssertAsciiOnly(output, "CoreBridge missing-HotReload diagnostics");
        }

        /// <summary>
        /// HotReloadManager writes ASCII-only notices to Console.Out when preloading a zero-type assembly
        /// from bytes or from a file path.
        /// </summary>
        [Test]
        public void HotReloadPreloadZeroTypeAssemblyNoticesPrintAsciiOnly()
        {
            string tempDir = Path.Combine(Path.GetTempPath(), "GE_AsciiDiag_" + Guid.NewGuid().ToString("N"));
            Directory.CreateDirectory(tempDir);
            string dllPath = Path.Combine(tempDir, "EmptyTypes.dll");

            MethodInfo preloadBytes = s_HotReloadType.GetMethod(
                "PreloadAssemblyContext",
                BindingFlags.Public | BindingFlags.Static,
                binder: null,
                types: new[] { typeof(byte[]), typeof(byte[]) },
                modifiers: null)!;
            MethodInfo preloadPath = s_HotReloadType.GetMethod(
                "PreloadAssemblyContext",
                BindingFlags.Public | BindingFlags.Static,
                binder: null,
                types: new[] { typeof(string) },
                modifiers: null)!;

            TextWriter savedOut = Console.Out;
            var captured = new StringWriter();
            try
            {
                ScriptDependencyContextTests.Compile("EmptyTypes_" + Guid.NewGuid().ToString("N"), string.Empty, dllPath);
                byte[] emptyAssemblyBytes = File.ReadAllBytes(dllPath);

                Console.SetOut(TextWriter.Synchronized(captured));

                Assert.That((int)preloadBytes.Invoke(null, new object?[] { emptyAssemblyBytes, null })!, Is.EqualTo(0));
                Assert.That((int)preloadPath.Invoke(null, new object?[] { dllPath })!, Is.EqualTo(0));
            }
            finally
            {
                Console.SetOut(savedOut);
                ClearPreloadedContext();
                ScriptLifecycleTests.Unload();
                try { Directory.Delete(tempDir, recursive: true); } catch { }
            }

            string stdout = captured.ToString();
            Assert.That(stdout, Does.Contain("PreloadAssemblyContext(bytes): assembly defines no types"));
            Assert.That(stdout, Does.Contain($"PreloadAssemblyContext: '{dllPath}' defines no types - nothing will run"));
            AssertAsciiOnly(stdout.Replace(dllPath, string.Empty), "HotReloadManager zero-type preload notices");
            FieldInfo preloadedField = s_HotReloadType.GetField("m_Preloaded", BindingFlags.Static | BindingFlags.NonPublic)!;
            Assert.That(preloadedField, Is.Not.Null, "HotReloadManager.m_Preloaded field not found");
            Assert.That(preloadedField.GetValue(null), Is.Null, "Preloaded context should be unloaded and cleared in finally");
        }

        /// <summary>
        /// HotReloadManager.QueryExportInDomain prints ASCII-only token diagnostics on the fallback lookup path.
        /// </summary>
        [Test]
        public void HotReloadQueryExportInDomainDebugTokenDiagnosticPrintsAsciiOnly()
        {
            string scriptDll = Path.Combine(AppContext.BaseDirectory, "DomainRoutingTest.dll");
            Assert.That(File.Exists(scriptDll), Is.True, $"DomainRoutingTest.dll missing at {scriptDll}");

            MethodInfo queryExport = s_HotReloadType.GetMethod(
                "QueryExportInDomain",
                BindingFlags.Public | BindingFlags.Static)!;

            TextWriter savedOut = Console.Out;
            TextWriter savedErr = Console.Error;
            var captured = new StringWriter();
            try
            {
                Assert.That(ScriptLifecycleTests.ManagedPreload(scriptDll), Is.EqualTo(0));
                Assert.That(ScriptLifecycleTests.ManagedSwap(), Is.EqualTo(0));

                // Redirect after swap because SwapPreloadedContext may install EngineLogWriter.
                Console.SetOut(TextWriter.Synchronized(captured));

                // Lowercase name bypasses the ordinal fast-path dictionary and enters the fallback resolver,
                // which emits the debug [HRM Token] line.
                object?[] args = { 0UL, "gameengine.scripts.scriptsentrypoint.getvalue", 0UL };
                int rc = (int)queryExport.Invoke(null, args)!;
                Assert.That(rc, Is.EqualTo(0));
                Assert.That((ulong)args[2]!, Is.GreaterThan(0UL));
            }
            finally
            {
                Console.SetOut(savedOut);
                Console.SetError(savedErr);
                ClearPreloadedContext();
                ScriptLifecycleTests.Unload();
            }

            string stdout = captured.ToString();
#if DEBUG
            Assert.That(stdout, Does.Contain("[HRM Token]"));
            Assert.That(stdout, Does.Contain("token="));
#endif
            AssertAsciiOnly(stdout, "HotReloadManager.QueryExportInDomain token diagnostic");
        }

        /// <summary>
        /// Every Console.Write/WriteLine/Out/Error string or character literal in runtime Managed
        /// assemblies contains only ASCII characters, under both Debug and Release preprocessor sets.
        /// </summary>
        [Test]
        public void RuntimeManagedConsoleDiagnosticsContainOnlyAsciiLiterals()
        {
            string managedRoot = ManagedRoot();
            Assert.That(Directory.Exists(managedRoot), Is.True, $"Managed source root not found: {managedRoot}");

            var parseConfigurations = new[]
            {
                new CSharpParseOptions(LanguageVersion.Preview, preprocessorSymbols: new[] { "DEBUG" }),
                new CSharpParseOptions(LanguageVersion.Preview, preprocessorSymbols: Array.Empty<string>()),
            };

            var findings = new SortedSet<string>(StringComparer.Ordinal);
            int scannedFiles = 0;
            int checkedCalls = 0;

            foreach (string filePath in Directory.EnumerateFiles(managedRoot, "*.cs", SearchOption.AllDirectories)
                         .OrderBy(p => p, StringComparer.Ordinal))
            {
                if (IsExcludedManagedPath(managedRoot, filePath))
                    continue;

                scannedFiles++;
                string source = File.ReadAllText(filePath, Encoding.UTF8);
                string relativePath = Path.GetRelativePath(managedRoot, filePath).Replace('\\', '/');

                foreach (CSharpParseOptions options in parseConfigurations)
                {
                    SyntaxTree tree = CSharpSyntaxTree.ParseText(source, options, path: relativePath);
                    SyntaxNode root = tree.GetRoot();

                    foreach (InvocationExpressionSyntax invocation in root.DescendantNodes().OfType<InvocationExpressionSyntax>())
                    {
                        if (!IsConsoleWriteCall(invocation))
                            continue;

                        checkedCalls++;
                        foreach (SyntaxNode node in invocation.ArgumentList.DescendantNodes())
                        {
                            string? text = node switch
                            {
                                LiteralExpressionSyntax lit when lit.IsKind(SyntaxKind.StringLiteralExpression) ||
                                                                 lit.IsKind(SyntaxKind.CharacterLiteralExpression)
                                    => lit.Token.ValueText,
                                InterpolatedStringTextSyntax interp
                                    => interp.TextToken.ValueText,
                                _ => null,
                            };

                            if (string.IsNullOrEmpty(text))
                                continue;

                            int lineNumber = node.GetLocation().GetLineSpan().StartLinePosition.Line + 1;
                            foreach (Rune rune in text.EnumerateRunes())
                            {
                                if (rune.Value > 0x7F)
                                    findings.Add($"{relativePath}:{lineNumber}: U+{rune.Value:X4}");
                            }
                        }
                    }
                }
            }

            Assert.That(scannedFiles, Is.GreaterThan(10), "Source scan found too few runtime Managed files");
            Assert.That(checkedCalls, Is.GreaterThan(50), "Source scan found too few Console diagnostic calls");
            Assert.That(findings, Is.Empty,
                "Runtime Managed console diagnostics must be ASCII-only:\n  " + string.Join("\n  ", findings));
        }
    }
}

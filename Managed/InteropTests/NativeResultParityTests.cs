using System;
using System.Collections.Generic;
using System.Globalization;
using System.IO;
using System.Linq;
using System.Text.RegularExpressions;
using GameEngine.CoreBridge;
using GameEngine.ECS.Internal;
using NUnit.Framework;

namespace GameEngine.ManagedInteropTests
{
    /// <summary>
    /// Pins compiled managed ABI result enums against the native <c>GE_Result</c> enum in
    /// <c>Engine/Include/Scripting/ScriptingABI.h</c> via reflection. The duplicate-declaration
    /// source scan lives once in <c>Tests/Integration/ScriptingAbiResultParityTests.cpp</c>.
    /// </summary>
    public class NativeResultParityTests
    {
        private const string kNativeHeaderRelativePath = "Engine/Include/Scripting/ScriptingABI.h";
        private const string kNativePrefix = "GE_Result_";

        /// <summary>
        /// Every enumerator in <see cref="NativeResult"/> matches <c>GE_Result</c> in
        /// <c>ScriptingABI.h</c> by name and integer value.
        /// </summary>
        [Test]
        public void NativeResult_MatchesNativeGeResultHeader()
        {
            Dictionary<string, int> nativeValues = ReadNativeGeResultValues();
            AssertEnumMatches(typeof(NativeResult), nativeValues);
        }

        /// <summary>
        /// Every enumerator in <see cref="ScriptingOpResult"/> matches <c>GE_Result</c> in
        /// <c>ScriptingABI.h</c> by name and integer value.
        /// </summary>
        [Test]
        public void ScriptingOpResult_MatchesNativeGeResultHeader()
        {
            Dictionary<string, int> nativeValues = ReadNativeGeResultValues();
            AssertEnumMatches(typeof(ScriptingOpResult), nativeValues);
        }

        private static void AssertEnumMatches(Type enumType, Dictionary<string, int> nativeValues)
        {
            var managedValues = new Dictionary<string, int>(StringComparer.Ordinal);
            foreach (string name in Enum.GetNames(enumType))
            {
                int value = Convert.ToInt32(Enum.Parse(enumType, name), CultureInfo.InvariantCulture);
                managedValues[name] = value;
            }

            Assert.That(managedValues.Keys.OrderBy(key => key, StringComparer.Ordinal),
                Is.EqualTo(nativeValues.Keys.OrderBy(key => key, StringComparer.Ordinal)),
                $"{enumType.FullName} enumerator names differ from GE_Result in {kNativeHeaderRelativePath}");

            foreach (KeyValuePair<string, int> entry in nativeValues)
            {
                Assert.That(managedValues[entry.Key], Is.EqualTo(entry.Value),
                    $"{enumType.FullName}.{entry.Key} value differs from {kNativePrefix}{entry.Key}");
            }
        }

        private static Dictionary<string, int> ReadNativeGeResultValues()
        {
            string headerPath = Path.Combine(FindRepositoryRoot(), kNativeHeaderRelativePath);
            string headerText = File.ReadAllText(headerPath);

            Match enumMatch = Regex.Match(
                headerText,
                @"typedef\s+enum\s+GE_Result\s*\{(?<body>[^}]*)\}\s*GE_Result\s*;",
                RegexOptions.Singleline);
            Assert.That(enumMatch.Success, Is.True, $"Could not find typedef enum GE_Result in {headerPath}");

            var values = new Dictionary<string, int>(StringComparer.Ordinal);
            string body = enumMatch.Groups["body"].Value;
            foreach (string rawLine in body.Split('\n'))
            {
                string line = StripLineComment(rawLine).Trim().TrimEnd(',');
                if (line.Length == 0)
                    continue;

                Match entryMatch = Regex.Match(line, @"^GE_Result_(?<name>[A-Za-z0-9_]+)\s*=\s*(?<value>-?\d+)$");
                Assert.That(entryMatch.Success, Is.True,
                    $"Unrecognized GE_Result entry in {headerPath}: '{line}'");

                string name = entryMatch.Groups["name"].Value;
                int value = int.Parse(entryMatch.Groups["value"].Value, CultureInfo.InvariantCulture);
                values[name] = value;
            }

            Assert.That(values, Is.Not.Empty, $"No GE_Result entries parsed from {headerPath}");
            return values;
        }

        private static string StripLineComment(string line)
        {
            int commentIndex = line.IndexOf("//", StringComparison.Ordinal);
            return commentIndex >= 0 ? line.Substring(0, commentIndex) : line;
        }

        private static string FindRepositoryRoot()
        {
            string? directory = AppContext.BaseDirectory;
            while (!string.IsNullOrEmpty(directory))
            {
                if (File.Exists(Path.Combine(directory, kNativeHeaderRelativePath)))
                    return directory;
                directory = Directory.GetParent(directory)?.FullName;
            }

            Assert.Fail($"Could not locate {kNativeHeaderRelativePath} above {AppContext.BaseDirectory}");
            return string.Empty;
        }
    }
}

"""Tests the allowlist's file format: an entry's line depends on that entry alone, the writer's output reads back the same,
and the committed allowlist is in the form the writer writes."""
import os
import sys
import tempfile
import unittest

sys.dont_write_bytecode = True
kGateFolder = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, kGateFolder)

import cleanup_gate  # noqa: E402
from cleanup_gate import AllowlistLine  # noqa: E402

kLines = [
    AllowlistLine(None, None, 0, "# Boundaries that stay raw."),
    AllowlistLine(None, None, 0, ""),
    AllowlistLine("Apps/Editor/Source/Server.cpp", "std_thread", 1, "the socket thread"),
    AllowlistLine("Engine/Modules/Rendering/Source/Vulkan/VulkanCommandList.h", "raw_array", 2, "a GPU backend"),
]
kLongerLine = AllowlistLine("Engine/Modules/Rendering/Source/Vulkan/VulkanPipelineCache/VulkanPipelineCache.cpp", "malloc_free", 2,
                            "frees the buffer the C runtime allocated")


def written_lines(folder, name, lines):
    path = os.path.join(folder, name)
    allowlisted = {(line.file, line.pattern): line.count for line in lines if line.file is not None}
    cleanup_gate.write_allowlist(path, lines, allowlisted)
    with open(path, "r", encoding="utf-8") as file:
        return file.read().splitlines()


class AllowlistFormatTests(unittest.TestCase):
    def test_a_longer_entry_added_changes_only_its_own_line(self):
        with tempfile.TemporaryDirectory() as folder:
            before = written_lines(folder, "before.txt", kLines)
            after = written_lines(folder, "after.txt", kLines + [kLongerLine])
        self.assertEqual(after[:len(before)], before)
        self.assertEqual(len(after), len(before) + 1)

    def test_a_written_allowlist_reads_back_every_line(self):
        owners = cleanup_gate.pattern_classes()
        with tempfile.TemporaryDirectory() as folder:
            written_lines(folder, "first.txt", kLines + [kLongerLine])
            first = cleanup_gate.read_allowlist(os.path.join(folder, "first.txt"), owners)
            written_lines(folder, "second.txt", first)
            second = cleanup_gate.read_allowlist(os.path.join(folder, "second.txt"), owners)
        self.assertEqual(first, kLines + [kLongerLine])
        self.assertEqual(second, first)

    def test_the_committed_allowlist_is_what_the_writer_writes(self):
        path = os.path.join(kGateFolder, "allowlist.txt")
        committed = cleanup_gate.read_allowlist(path, cleanup_gate.pattern_classes())
        with tempfile.TemporaryDirectory() as folder:
            rewritten = written_lines(folder, "rewritten.txt", committed)
        with open(path, "r", encoding="utf-8") as file:
            self.assertEqual(rewritten, file.read().splitlines())


if __name__ == "__main__":
    unittest.main()

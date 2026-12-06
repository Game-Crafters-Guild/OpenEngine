"""Tests the rules of 11_load_step_disk over the fixtures in Fixtures/: the line of every site each pattern counts, and that a
file which is not a file of load steps counts none."""
import os
import sys
import unittest

sys.dont_write_bytecode = True
kGateFolder = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, kGateFolder)

import gate_common  # noqa: E402
import rule_load_steps  # noqa: E402


def site_lines(path, pattern):
    source = gate_common.load_source(os.path.join(kGateFolder, "Fixtures"), "load_step_disk.cpp")._replace(path=path)
    return [site.line for site in rule_load_steps.Rule([]).scan_file(source) if site.pattern == pattern]


class LoadStepRuleTests(unittest.TestCase):
    kStepFile = "Engine/Source/Assets/TextureAssetLoadStep.cpp"

    def test_a_step_file_counts_its_queries_its_walk_and_its_streams(self):
        self.assertEqual(site_lines(self.kStepFile, "load_step_filesystem_call"), [6, 7, 12])
        self.assertEqual(site_lines(self.kStepFile, "load_step_directory_walk"), [8])
        self.assertEqual(site_lines(self.kStepFile, "load_step_file_stream"), [10, 11, 13])

    def test_a_step_file_counts_its_direct_platform_file_calls(self):
        self.assertEqual(site_lines(self.kStepFile, "load_step_platform_file_call"), [15, 17, 18, 19, 21, 22])

    def test_another_file_counts_nothing(self):
        for pattern in rule_load_steps.PATTERNS:
            self.assertEqual(site_lines("Engine/Source/Assets/TextureAsset.cpp", pattern), [])


if __name__ == "__main__":
    unittest.main()

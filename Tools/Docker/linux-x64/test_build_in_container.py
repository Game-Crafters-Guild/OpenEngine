"""Tests that the package step of build-in-container.sh names the build that the configure step makes: the Editor zip
packager finds the staged build under build/<--preset>, and its default preset is the Windows one."""
import os
import shlex
import sys
import unittest

sys.dont_write_bytecode = True
kScript = os.path.join(os.path.dirname(os.path.abspath(__file__)), "build-in-container.sh")


def step_arguments(name):
    """Returns the arguments of the script's `Step <name> ...` command, with its continuation lines joined."""
    with open(kScript, "r", encoding="utf-8") as file:
        text = file.read().replace("\\\n", " ")
    for line in text.splitlines():
        if line.strip().startswith(f"Step {name} "):
            return shlex.split(line)[2:]
    raise AssertionError(f"build-in-container.sh has no `Step {name}` command")


def option_value(arguments, option):
    if option not in arguments:
        raise AssertionError(f"{option} is missing from {arguments}")
    return arguments[arguments.index(option) + 1]


class BuildInContainerTests(unittest.TestCase):
    def test_the_package_step_names_the_configured_release_build(self):
        configure = step_arguments("configure")
        preset = option_value(configure, "--preset")
        # The packager reads the staged build from bin/Release only.
        self.assertIn("-DCMAKE_BUILD_TYPE=Release", configure, "the configure step must build Release")
        package = step_arguments("package")
        self.assertEqual(option_value(package, "--preset"), preset)
        cli = option_value(package, "--cli")
        expectedFolder = f"build/{preset}/bin/Release/"
        self.assertTrue(cli.startswith(expectedFolder), f"--cli {cli} is not under {expectedFolder}")


if __name__ == "__main__":
    unittest.main()

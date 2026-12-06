"""Class 11, the disk in an asset load step: a std::filesystem query or change, a directory walk, a file stream or a direct
POSIX or Windows file call (open, stat, CreateFileW, GetFileAttributesW, _wopen, _wstat) in a file of load steps.

A load step (AssetParser::NextLoadStep) runs on a compute worker under FileSystem::NoFileIoScope and names its reads for the
read queue. The mark's asserts see only the FileSystem module's calls, so this rule sees the direct calls: it scans only the
files of load steps, Engine/Source/Assets/<Name>LoadStep.cpp, where every pattern has a baseline of zero.
"""
import re

from gate_common import Site, strip_strings

CLASS_ID = "11_load_step_disk"

kStepFile = re.compile(r"^Engine/Source/Assets/(?:\w+/)*\w+LoadStep\.cpp$")
kFilesystem = r"\b(?:std::filesystem|fs)::"
kPiece = "name the file in the step's AssetLoadStep: the read queue reads it and the next step gets the result"
kPatterns = [
    ("load_step_directory_walk", re.compile(kFilesystem + r"(?:recursive_)?directory_iterator\b")),
    ("load_step_filesystem_call", re.compile(
        kFilesystem + r"(?:exists|status|symlink_status|is_regular_file|is_directory|is_symlink|is_empty|file_size|"
        r"last_write_time|hard_link_count|canonical|weakly_canonical|equivalent|read_symlink|space|current_path|"
        r"create_directory|create_directories|remove|remove_all|rename|copy|copy_file|resize_file|permissions)\s*\("
        # A call without a qualifier: a std::filesystem::path argument finds the function by argument-dependent lookup.
        r"|(?<![\w:.>])(?:exists|is_regular_file|is_directory|is_symlink|file_size|last_write_time|symlink_status|"
        r"weakly_canonical)\s*\(")),
    ("load_step_file_stream", re.compile(r"\bstd::(?:basic_)?[io]?fstream\b|\b_?w?fopen(?:_s)?\s*\(")),
    # A POSIX or Windows file call, bare or with only the global qualifier; a member or a namespaced call is another API.
    ("load_step_platform_file_call", re.compile(
        r"(?<![\w:.>])(?:::)?(?:open|openat|stat|lstat|fstatat|_w?open|_w?stat(?:32|64|i64)?|CreateFile[AW2]?|"
        r"GetFileAttributes(?:Ex)?[AW]?)\s*\(")),
]
PATTERNS = [name for name, _ in kPatterns]


class Rule:
    def __init__(self, files):
        pass

    def scan_file(self, source):
        if not kStepFile.match(source.path):
            return []
        sites = []
        for line_number, code, _ in source.code:
            if not code.strip() or code.lstrip().startswith("#"):
                continue
            code = strip_strings(code)
            for name, pattern in kPatterns:
                if pattern.search(code):
                    sites.append(Site(source.path, line_number, name, kPiece))
                    break
        return sites

    def finish(self):
        return []

// The fixture of 11_load_step_disk. The test names the line of every site.
AssetLoadStep FixtureLoadStep(const std::filesystem::path& path, AssetLoadState& state)
{
    const std::filesystem::path sibling = path.parent_path() / "sibling.bin";
    std::error_code error;
    const bool there = std::filesystem::exists(sibling, error);
    const auto size = fs::file_size(sibling, error);
    for (const auto& entry : std::filesystem::directory_iterator(path.parent_path()))
        (void)entry;
    std::ifstream stream(sibling, std::ios::binary);
    FILE* file = fopen("sibling.bin", "rb");
    const bool found = exists(sibling);
    fopen_s(&file, "sibling.bin", "rb");
    const std::string text = "std::filesystem::exists(";
    const int handle = ::open("sibling.bin", O_RDONLY);
    struct stat facts;
    stat("sibling.bin", &facts);
    HANDLE windowsFile = CreateFileW(L"sibling.bin", GENERIC_READ, 0, nullptr, OPEN_EXISTING, 0, nullptr);
    const DWORD attributes = GetFileAttributesW(L"sibling.bin");
    struct _stat64 wideFacts;
    _wstat64(L"sibling.bin", &wideFacts);
    const int wideHandle = _wopen(L"sibling.bin", _O_RDONLY);
    stream.open(sibling);
    reader.Open(sibling);
    const bool member = state.stat(sibling) && Platform::open(sibling);
    return {.Files = {{.Path = sibling}}};
}

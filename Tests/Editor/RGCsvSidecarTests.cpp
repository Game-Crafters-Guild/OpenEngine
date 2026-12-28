// The Editor's render-graph CSV writer (--bench-rg-csv): where it writes.

#include "Telemetry/RGCsvSidecar.h"
#include "Types/PathUtils.h"

#include "../TestTempDir.h"

#include <gtest/gtest.h>

#include <filesystem>
#include <memory>

namespace GameEngine::Editor::Telemetry
{
// The folder name holds a Greek and a Hebrew letter, which no single-byte code page holds together.
TEST(RGCsvSidecarTests, WritesBothFilesAtAPathWithLettersOutsideTheCodePage)
{
    const GameEngine::TestUtils::ScopedTempDir root(GameEngine::TestUtils::MakeUniqueTempDirectory("RGCsvSidecar"));
    const std::filesystem::path folder = root.Path() / PathFromUtf8("\xCE\xA9\xD7\x90");
    std::filesystem::create_directories(folder);
    const std::filesystem::path csv = folder / "trace.csv";

    {
        const std::unique_ptr<RGCsvSidecar> sidecar = RGCsvSidecar::Open(csv, "commit", "workload");
        ASSERT_NE(sidecar, nullptr);
    }

    EXPECT_TRUE(std::filesystem::is_regular_file(csv));
    EXPECT_TRUE(std::filesystem::is_regular_file(folder / "trace.csv.passes.csv"));
}
} // namespace GameEngine::Editor::Telemetry

#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace GameEngine::Rendering
{

/// Counts, for the process, the shader compiles of the frame thread and the pipeline builds that a thread of the
/// frame runs or waits for: the frame thread, and any thread while it records a render graph pass. Before
/// SetFrameThread, only the builds of a pass that records count. Every function is thread-safe.
class FramePipelineWork
{
  public:
    /// How the thread of the frame got the pipeline.
    enum class BuildKind : uint8_t
    {
        /// It waited for the build of another thread.
        Waited,
        /// It ran the build.
        RanItself,
    };

    struct Build
    {
        /// The pass that the thread recorded, empty outside a record.
        std::string Pass;
        std::string Pipeline;
        double Milliseconds = 0.0;
        BuildKind Kind = BuildKind::Waited;
    };

    /// The count of builds that Counts::RecentBuilds keeps.
    static constexpr size_t kRecentBuilds = 64;

    struct Counts
    {
        /// Compiles that the frame thread started, or waited for on another thread. A compile that a cache on disk
        /// serves counts also: it composes the source and reads files.
        uint64_t Compiles = 0;
        std::string LastCompile;
        /// Pipeline builds that a thread of the frame ran or waited for.
        uint64_t Builds = 0;
        double LongestBuildMs = 0.0;
        /// The newest builds, oldest first.
        std::vector<Build> RecentBuilds;
    };

    /// Makes the calling thread the frame thread.
    static void SetFrameThread();

    /// Whether a build that this thread runs or waits for stops a frame.
    static bool IsThreadOfTheFrame();

    /// Counts a build of `milliseconds` for the pipeline `pipeline`, if this is a thread of the frame, and logs it.
    static void CountBuild(std::string_view pipeline, double milliseconds, BuildKind kind);

    static Counts Read();

    /// Marks the calling thread as recording the pass `name`, which must outlive the scope. No allocation.
    class PassScope
    {
      public:
        explicit PassScope(const char* name);
        ~PassScope();
        PassScope(const PassScope&) = delete;
        PassScope& operator=(const PassScope&) = delete;

      private:
        const char* m_Outer;
    };

    /// Counts one compile of the program `name` if this is the frame thread. A scope inside another scope is a
    /// step of the same compile and counts nothing.
    class CompileScope
    {
      public:
        explicit CompileScope(std::string_view name);
        ~CompileScope();
        CompileScope(const CompileScope&) = delete;
        CompileScope& operator=(const CompileScope&) = delete;
    };
};

} // namespace GameEngine::Rendering

// The root CMakeLists.txt compiles this file into every test executable of an AddressSanitizer tree built with
// clang or gcc. The runtime reads ASAN_OPTIONS after these defaults, so a value set there wins.

// detect_container_overflow=0: GoogleTest and the other vcpkg libraries are built without AddressSanitizer. A
// std::vector function then links from either side, and only the instrumented side marks the unused capacity, so
// the marks go stale and the check reports false errors. MSVC builds turn the marks off with _DISABLE_STL_ANNOTATION.

// allocator_may_return_null=1: malloc returns null for a size the process cannot hold, as it does without the
// sanitizer, so operator new throws std::bad_alloc. Tests that read a file larger than memory expect that throw.
extern "C" __attribute__((no_sanitize("address"), visibility("default"), used)) const char* __asan_default_options()
{
    return "detect_container_overflow=0:allocator_may_return_null=1";
}

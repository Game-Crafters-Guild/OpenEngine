cmake_minimum_required(VERSION 3.20)

project(Text LANGUAGES CXX)

add_library(Text OBJECT
    Source/FTUtils.cpp
    Source/FontAtlas.cpp
    Source/FontAtlas_Slug.cpp
    Source/FontAtlas_Measure.cpp
    Source/TextBidi.cpp
    Source/TextCodePoints.cpp
    Source/TextLayout.cpp
)

target_include_directories(Text PUBLIC Include)

# Unicode UAX #9 bidirectional properties for paragraph direction and BiDi run splitting.
# Text uses only utf8proc property lookups (Unicode version from utf8proc_unicode_version())
# and utf8proc_iterate, so no utf8proc heap allocations cross the DLL boundary.
find_package(utf8proc CONFIG REQUIRED)
target_link_libraries(Text PRIVATE utf8proc::utf8proc)

# Keep FreeType/HarfBuzz available for the text stack (public so consumers see defines)
find_package(Freetype CONFIG QUIET)
if (TARGET Freetype::Freetype)
    target_link_libraries(Text PUBLIC Freetype::Freetype)
    target_compile_definitions(Text PUBLIC GE_HAVE_FREETYPE=1)
    message(STATUS "Text module: FreeType found and linked")
endif()

find_package(harfbuzz CONFIG QUIET)
if (TARGET harfbuzz::harfbuzz)
    target_link_libraries(Text PUBLIC harfbuzz::harfbuzz)
    target_compile_definitions(Text PUBLIC GE_HAVE_HARFBUZZ=1)
    message(STATUS "Text module: HarfBuzz found and linked")
endif()

# C++ standard
set_target_properties(Text PROPERTIES CXX_STANDARD 20 CXX_STANDARD_REQUIRED YES)


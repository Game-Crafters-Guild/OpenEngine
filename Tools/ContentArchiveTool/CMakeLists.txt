# ContentArchiveTool: packs a folder into the content archive (.gepak) and lists, checks or unpacks one, for the
# web scripts (Tools/Web/content_archive.py). It links the FileSystem core objects, not Engine.
add_executable(ContentArchiveTool ContentArchiveTool.cpp)

set_target_properties(ContentArchiveTool PROPERTIES FOLDER "Tools")
target_compile_features(ContentArchiveTool PRIVATE cxx_std_20)
target_link_libraries(ContentArchiveTool PRIVATE FileSystemCore Logger Types)

# Output layout: bin/<Config>/Tools, beside MaterialVariantCook, where the web export finds it.
ge_set_output_tools(ContentArchiveTool)
# The tool runs from that folder: a dynamic triplet's zstd library is copied beside it.
ge_stage_runtime_dependencies(ContentArchiveTool)

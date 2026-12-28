# The input that tells a build rule that a file of a folder went away.
#
# A rule that reads a folder lists the folder's files in its DEPENDS. A deleted
# file leaves that list, and then every file that remains is older than the
# output: the build system runs CMake again for a CONFIGURE_DEPENDS glob, but
# not the rule. Its output keeps the deleted file.
include_guard(GLOBAL)

# Writes the files in ${listVar} to a list file and appends that file to
# ${listVar}. A rule with ${listVar} in its DEPENDS runs again when a file is
# added or removed. A configure that finds the same files does not touch the
# list file. ${name} is unique in the current binary directory.
function(ge_track_file_list listVar name)
    set(listFile "${CMAKE_CURRENT_BINARY_DIR}/file-lists/${name}.list")
    file(CONFIGURE OUTPUT "${listFile}" CONTENT "${${listVar}}" @ONLY)
    set(${listVar} ${${listVar}} "${listFile}" PARENT_SCOPE)
endfunction()

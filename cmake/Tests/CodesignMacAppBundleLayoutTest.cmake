# Contract test for cmake/CodesignMacAppBundle.cmake, run by ctest on macOS as
#   cmake -DSCRIPT=<codesign script> -DWORK=<scratch dir> -P <this file>
# A staged npm tree in Contents/MacOS (node_modules/.bin, a .github folder) is
# refused before codesign runs, with a message that names the directory and the
# fix. The same tree in Contents/Resources, beside a real nested app bundle in
# Contents/MacOS, signs and passes a strict deep verify.
if(NOT DEFINED SCRIPT OR NOT DEFINED WORK)
    message(FATAL_ERROR "CodesignMacAppBundleLayoutTest.cmake: SCRIPT and WORK are required")
endif()

find_program(_codesign codesign REQUIRED)
file(REMOVE_RECURSE "${WORK}")

# make_app(<bundle> <name>): a minimal signable app bundle that runs /usr/bin/true.
function(make_app bundle name)
    file(MAKE_DIRECTORY "${bundle}/Contents/MacOS" "${bundle}/Contents/Resources")
    file(COPY_FILE /usr/bin/true "${bundle}/Contents/MacOS/${name}")
    file(WRITE "${bundle}/Contents/Info.plist"
"<?xml version=\"1.0\" encoding=\"UTF-8\"?>
<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" \"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">
<plist version=\"1.0\"><dict>
<key>CFBundleExecutable</key><string>${name}</string>
<key>CFBundleIdentifier</key><string>io.gameengine.tests.${name}</string>
<key>CFBundlePackageType</key><string>APPL</string>
</dict></plist>
")
endfunction()

# stage_npm_tree(<directory>): the directory shapes npm ci leaves in a staged server.
function(stage_npm_tree directory)
    file(WRITE "${directory}/dist/index.js" "// server\n")
    file(WRITE "${directory}/node_modules/which/bin/node-which" "// bin\n")
    file(MAKE_DIRECTORY "${directory}/node_modules/.bin")
    file(CREATE_LINK ../which/bin/node-which "${directory}/node_modules/.bin/node-which" SYMBOLIC)
    file(WRITE "${directory}/node_modules/ipaddr.js/lib/ipaddr.js" "// lib\n")
    file(WRITE "${directory}/node_modules/es-errors/.github/FUNDING.yml" "github: []\n")
endfunction()

set(_refused "${WORK}/Refused.app")
make_app("${_refused}" Refused)
stage_npm_tree("${_refused}/Contents/MacOS/mcp")
execute_process(
    COMMAND ${CMAKE_COMMAND} -DGE_APP_BUNDLE=${_refused} -P ${SCRIPT}
    RESULT_VARIABLE _rc
    OUTPUT_VARIABLE _out
    ERROR_VARIABLE _err)
string(REGEX REPLACE "[ \t\r\n]+" " " _err_flat "${_err}")
if(_rc EQUAL 0)
    message(FATAL_ERROR "a staged npm tree in Contents/MacOS was signed; expected a refusal")
endif()
if(NOT _err_flat MATCHES "is a directory with an extension under Contents/MacOS"
   OR NOT _err_flat MATCHES "Stage content that is not code in Contents/Resources")
    message(FATAL_ERROR "the refusal does not name the cause and the fix:\n${_err}")
endif()

set(_signed "${WORK}/Signed.app")
make_app("${_signed}" Signed)
stage_npm_tree("${_signed}/Contents/Resources/mcp")
make_app("${_signed}/Contents/MacOS/SDK/templates/Nested.app" Nested)
execute_process(
    COMMAND ${CMAKE_COMMAND} -DGE_APP_BUNDLE=${_signed} -P ${SCRIPT}
    RESULT_VARIABLE _rc
    ERROR_VARIABLE _err)
if(NOT _rc EQUAL 0)
    message(FATAL_ERROR "the staged npm tree in Contents/Resources did not sign (rc=${_rc}):\n${_err}")
endif()
execute_process(
    COMMAND ${_codesign} --verify --deep --strict "${_signed}"
    RESULT_VARIABLE _rc
    ERROR_VARIABLE _err)
if(NOT _rc EQUAL 0)
    message(FATAL_ERROR "the signed bundle fails a strict deep verify (rc=${_rc}):\n${_err}")
endif()

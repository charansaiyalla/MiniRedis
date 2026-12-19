# Runs the real MiniRedis executable with a scripted stdin and compares its
# stdout with an expected transcript. Invoked by CTest in CMake script mode:
#
#   cmake -DEXE=<MiniRedis> -DSCENARIO=<dir/name> -DWORK_DIR=<dir> [-DCRLF=ON]
#         -P RunScenario.cmake
#
# <name>.in is the input and <name>.expected the expected stdout. Line endings
# of both files are normalised to LF first, so the checks do not depend on how
# Git checked the files out. With CRLF=ON the input is fed with CRLF line
# endings to exercise Windows-style input.
#
# The test fails if the exit code is not 0, anything is written to stderr,
# or stdout differs from the expected transcript.

foreach(required EXE SCENARIO WORK_DIR)
    if(NOT DEFINED ${required})
        message(FATAL_ERROR "RunScenario.cmake: ${required} is not set")
    endif()
endforeach()

get_filename_component(name "${SCENARIO}" NAME)

file(READ "${SCENARIO}.in" input)
string(REPLACE "\r\n" "\n" input "${input}")
if(CRLF)
    string(REPLACE "\n" "\r\n" input "${input}")
endif()

file(MAKE_DIRECTORY "${WORK_DIR}")
set(fed_input "${WORK_DIR}/${name}.fed")
file(WRITE "${fed_input}" "${input}")

execute_process(
    COMMAND "${EXE}"
    INPUT_FILE "${fed_input}"
    OUTPUT_VARIABLE actual
    ERROR_VARIABLE errors
    RESULT_VARIABLE exit_code
    TIMEOUT 30
)

# On Windows the C runtime writes "\n" to stdout as "\r\n". Undo exactly that
# translation; a stray '\r' produced by the program itself would still show
# up as a difference.
string(REPLACE "\r\n" "\n" actual "${actual}")

file(READ "${SCENARIO}.expected" expected)
string(REPLACE "\r\n" "\n" expected "${expected}")

set(failures "")
if(NOT exit_code STREQUAL "0")
    string(APPEND failures "  exit code: expected 0, got '${exit_code}'\n")
endif()
if(NOT errors STREQUAL "")
    string(APPEND failures "  unexpected stderr output:\n${errors}\n")
endif()
if(NOT actual STREQUAL expected)
    file(WRITE "${WORK_DIR}/${name}.actual" "${actual}")
    string(APPEND failures
        "  stdout differs from ${name}.expected (actual saved to ${WORK_DIR}/${name}.actual)\n"
        "----- expected -----\n${expected}\n"
        "----- actual -----\n${actual}\n")
endif()

if(NOT failures STREQUAL "")
    message(FATAL_ERROR "Scenario '${name}' failed:\n${failures}")
endif()
message(STATUS "Scenario '${name}' passed")

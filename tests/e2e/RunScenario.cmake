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
#
# In <name>.expected, the token <<number>> stands for one unsigned integer
# (digits only). Use it only for figures the implementation does not fix,
# such as estimated memory sizes, which follow the standard library's
# container layout; everything else on that line must still match exactly.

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

# Compares the transcripts line by line, expanding <<number>> placeholders.
# Sets `out_var` to an empty string on a match, or to a description of the
# first difference.
function(compare_transcripts expected actual out_var)
    # Protect the characters that CMake treats specially in lists.
    foreach(text_var expected actual)
        string(REPLACE ";" "<semicolon>" ${text_var} "${${text_var}}")
        string(REPLACE "[" "<lbracket>" ${text_var} "${${text_var}}")
        string(REPLACE "]" "<rbracket>" ${text_var} "${${text_var}}")
        string(REPLACE "\n" ";" ${text_var} "${${text_var}}")
    endforeach()
    list(LENGTH expected expected_count)
    list(LENGTH actual actual_count)
    if(NOT expected_count EQUAL actual_count)
        set(${out_var} "expected ${expected_count} lines, got ${actual_count}" PARENT_SCOPE)
        return()
    endif()
    set(line_number 0)
    foreach(expected_line actual_line IN ZIP_LISTS expected actual)
        math(EXPR line_number "${line_number} + 1")
        if(expected_line STREQUAL actual_line)
            continue()
        endif()
        string(FIND "${expected_line}" "<<number>>" placeholder)
        set(line_matches FALSE)
        if(NOT placeholder EQUAL -1)
            string(REGEX REPLACE "([.*+?^$(){}|\\\\])" "\\\\\\1" pattern "${expected_line}")
            string(REPLACE "<<number>>" "[0-9]+" pattern "${pattern}")
            if(actual_line MATCHES "^${pattern}$")
                set(line_matches TRUE)
            endif()
        endif()
        if(NOT line_matches)
            set(${out_var} "line ${line_number}: expected '${expected_line}', got '${actual_line}'" PARENT_SCOPE)
            return()
        endif()
    endforeach()
    set(${out_var} "" PARENT_SCOPE)
endfunction()

set(failures "")
if(NOT exit_code STREQUAL "0")
    string(APPEND failures "  exit code: expected 0, got '${exit_code}'\n")
endif()
if(NOT errors STREQUAL "")
    string(APPEND failures "  unexpected stderr output:\n${errors}\n")
endif()
compare_transcripts("${expected}" "${actual}" difference)
if(NOT difference STREQUAL "")
    file(WRITE "${WORK_DIR}/${name}.actual" "${actual}")
    string(APPEND failures
        "  stdout differs from ${name}.expected (actual saved to ${WORK_DIR}/${name}.actual)\n"
        "  first difference: ${difference}\n"
        "----- expected -----\n${expected}\n"
        "----- actual -----\n${actual}\n")
endif()

if(NOT failures STREQUAL "")
    message(FATAL_ERROR "Scenario '${name}' failed:\n${failures}")
endif()
message(STATUS "Scenario '${name}' passed")

# Writes the commit the checkout is at into a header, for src/rl_commit.cpp. Runs at
# every build (CMakeLists.txt, rally_commit); the file changes only when the answer
# does, so that a build with nothing new compiles nothing.
#   cmake -DROOT=<checkout> -DOUT=<header> -P scripts/write_commit.cmake
# "+changed" behind the id: the checkout, or a submodule, was not exactly that commit.
set(id "unknown")
find_program(GIT git)
if(GIT)
    execute_process(COMMAND "${GIT}" rev-parse --verify HEAD WORKING_DIRECTORY "${ROOT}"
        OUTPUT_VARIABLE head OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_QUIET RESULT_VARIABLE no_head)
    # (No optional locks: a commit made at that moment must not fail for this.)
    execute_process(COMMAND "${GIT}" --no-optional-locks status --porcelain WORKING_DIRECTORY "${ROOT}"
        OUTPUT_VARIABLE changed ERROR_QUIET RESULT_VARIABLE no_status)
    if(NOT no_head AND head MATCHES "^[0-9a-f]+$")
        set(id "${head}")
        if(no_status OR NOT changed STREQUAL "")
            string(APPEND id "+changed")
        endif()
    endif()
endif()
set(text "// Written by scripts/write_commit.cmake.\n#define RALLY_COMMIT \"${id}\"\n")
set(was "")
if(EXISTS "${OUT}")
    file(READ "${OUT}" was)
endif()
if(NOT was STREQUAL text)
    file(WRITE "${OUT}" "${text}")
endif()

# Keep source identity independent from PROJECT_VER and the separately published mirror.
set(root "${CMAKE_CURRENT_LIST_DIR}/../../..")
execute_process(COMMAND git rev-parse --verify HEAD WORKING_DIRECTORY "${root}"
                RESULT_VARIABLE result OUTPUT_VARIABLE sha OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_QUIET)
set(state unknown)
if(result EQUAL 0 AND sha MATCHES "^[0-9a-f]+$")
    execute_process(COMMAND git status --porcelain --untracked-files=normal WORKING_DIRECTORY "${root}"
                    RESULT_VARIABLE result OUTPUT_VARIABLE changes ERROR_QUIET)
    if(result EQUAL 0)
        if(changes STREQUAL "")
            set(state clean)
        else()
            set(state dirty)
        endif()
    endif()
else()
    set(sha unknown)
endif()
string(LENGTH "${CLOUD}" size)
if(NOT CLOUD STREQUAL "" AND (NOT size EQUAL 40 OR NOT CLOUD MATCHES "^[0-9a-fA-F]+$"))
    message(FATAL_ERROR "MCP_CLOUD_REVISION requires a full 40-digit Git commit")
endif()
set(ref "main")
if(NOT CLOUD STREQUAL "")
    set(ref "${CLOUD}")
endif()
file(CONFIGURE OUTPUT "${OUTPUT}" CONTENT [=[
#define MCP_SOURCE_COMMIT "@sha@"
#define MCP_SOURCE_STATE "@state@"
#define MCP_CLOUD_REF "@ref@"
#define MCP_CLOUD_COMMIT "@CLOUD@"
]=] @ONLY)

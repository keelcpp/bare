cmake_minimum_required(VERSION 3.21)

if(NOT DEFINED QEMU_EXE OR NOT EXISTS "${QEMU_EXE}")
    message(FATAL_ERROR "QEMU_EXE not found: '${QEMU_EXE}'")
endif()
if(NOT DEFINED QEMU_ARGS)
    message(FATAL_ERROR "QEMU_ARGS must be provided (pipe-separated)")
endif()
if(NOT DEFINED EXPECTED_SUBSTRING)
    set(EXPECTED_SUBSTRING "[KEEL-BARE] ALL TESTS PASSED")
endif()
if(NOT DEFINED EXPECTED_EXIT_CODE)
    set(EXPECTED_EXIT_CODE 0)
endif()
if(NOT DEFINED QEMU_TIMEOUT_SECONDS)
    set(QEMU_TIMEOUT_SECONDS 30)
endif()

string(REPLACE "|" ";" _ARGS_LIST "${QEMU_ARGS}")

message(STATUS "Running QEMU: ${QEMU_EXE} ${_ARGS_LIST}")
execute_process(
    COMMAND "${QEMU_EXE}" ${_ARGS_LIST}
    RESULT_VARIABLE _RES
    OUTPUT_VARIABLE _OUT
    ERROR_VARIABLE _ERR
    TIMEOUT "${QEMU_TIMEOUT_SECONDS}"
)

if(NOT _OUT STREQUAL "")
    message(STATUS "=== QEMU STDOUT ===\n${_OUT}")
endif()
if(NOT _ERR STREQUAL "")
    message(STATUS "=== QEMU STDERR ===\n${_ERR}")
endif()

set(_COMBINED "${_OUT}\n${_ERR}")

if(_RES MATCHES "timeout")
    message(FATAL_ERROR "QEMU timed out after ${QEMU_TIMEOUT_SECONDS}s")
endif()

if(NOT "${_RES}" STREQUAL "${EXPECTED_EXIT_CODE}")
    message(FATAL_ERROR "Unexpected QEMU exit code: got '${_RES}', expected '${EXPECTED_EXIT_CODE}'")
endif()

string(FIND "${_COMBINED}" "${EXPECTED_SUBSTRING}" _MATCH_POS)
if(_MATCH_POS EQUAL -1)
    message(FATAL_ERROR "Expected marker '${EXPECTED_SUBSTRING}' not found in QEMU output")
endif()

message(STATUS "QEMU test passed (exit code ${_RES}, marker found).")

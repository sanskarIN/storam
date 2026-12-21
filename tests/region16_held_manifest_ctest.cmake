cmake_minimum_required(VERSION 3.20)

# Refuse to run without a trusted prebuilt Windows target and a local build directory.
foreach(arg IN ITEMS REGION16 PWSH FIXTURE_BASE)
  if(NOT DEFINED ${arg} OR NOT IS_ABSOLUTE "${${arg}}" OR NOT EXISTS "${${arg}}")
    message(FATAL_ERROR "Expected an existing absolute ${arg}")
  endif()
endforeach()
if(NOT CMAKE_HOST_WIN32 OR NOT IS_DIRECTORY "${FIXTURE_BASE}" OR
   IS_DIRECTORY "${REGION16}" OR IS_DIRECTORY "${PWSH}")
  message(FATAL_ERROR "Expected Windows, a fixture directory, and executable paths")
endif()
cmake_host_system_information(RESULT free_mib QUERY AVAILABLE_PHYSICAL_MEMORY)
if(NOT free_mib MATCHES "^[0-9]+$" OR free_mib LESS 2048)
  message("STORAM_HELD_MANIFEST_SKIPPED_LOW_MEMORY: need 2048 MiB; measured '${free_mib}' MiB")
  return()
endif()

file(REAL_PATH "${FIXTURE_BASE}" base)
string(RANDOM LENGTH 32 ALPHABET 0123456789abcdef nonce)
set(fixture "${base}/region16-held-ctest-${nonce}")
if(EXISTS "${fixture}" OR IS_SYMLINK "${fixture}")
  message(FATAL_ERROR "Refusing to reuse fixture directory: ${fixture}")
endif()
file(MAKE_DIRECTORY "${fixture}")
execute_process(
  COMMAND "${PWSH}" -NoLogo -NoProfile -NonInteractive
          -File "${CMAKE_CURRENT_LIST_DIR}/region16_held_manifest_rollback.ps1"
          -Region16 "${REGION16}" -FixtureRoot "${fixture}"
  WORKING_DIRECTORY "${fixture}" TIMEOUT 100
  RESULT_VARIABLE status)
if(NOT status STREQUAL "0")
  message(FATAL_ERROR "Held-manifest rollback failed (${status}); retained fixture: ${fixture}")
endif()
file(REAL_PATH "${fixture}" actual)
if(NOT actual STREQUAL fixture OR IS_SYMLINK "${fixture}")
  message(FATAL_ERROR "Unexpected cleanup path; fixture not removed: ${fixture}")
endif()
file(REMOVE_RECURSE "${fixture}")
if(EXISTS "${fixture}")
  message(FATAL_ERROR "Successful test, but could not remove fixture: ${fixture}")
endif()

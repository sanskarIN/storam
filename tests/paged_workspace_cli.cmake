if(NOT DEFINED PAGED_CLI OR NOT EXISTS "${PAGED_CLI}")
  message(FATAL_ERROR "Pass the native PAGED_CLI executable")
endif()
if(NOT DEFINED MODE)
  set(MODE ntfs)
endif()
if(NOT DEFINED SCRATCH_BASE)
  set(SCRATCH_BASE "$ENV{TEMP}")
endif()
if(NOT IS_DIRECTORY "${SCRATCH_BASE}")
  message(FATAL_ERROR "Pass an existing private scratch base")
endif()
string(RANDOM LENGTH 20 ALPHABET "0123456789abcdef" nonce)
set(fixture "${SCRATCH_BASE}/storam-paged-init-${nonce}")
if(EXISTS "${fixture}")
  message(FATAL_ERROR "Scratch fixture already exists")
endif()
file(MAKE_DIRECTORY "${fixture}")
find_program(POWERSHELL_EXE NAMES powershell.exe REQUIRED)
function(remove_empty private_path)
  execute_process(COMMAND "${CMAKE_COMMAND}" -E env "STORAM_TEST_EMPTY=${private_path}"
      "${POWERSHELL_EXE}" -NoProfile -NonInteractive -Command
      "$ErrorActionPreference='Stop'; $p=[IO.Path]::GetFullPath($env:STORAM_TEST_EMPTY); $i=Get-Item -LiteralPath $p; if($i.FullName -ne $p -or ($i.Attributes -band [IO.FileAttributes]::ReparsePoint)){throw 'Not the expected plain empty fixture directory'}; [IO.Directory]::Delete($p,$false)"
    RESULT_VARIABLE remove_exit ERROR_VARIABLE remove_error TIMEOUT 15)
  if(NOT remove_exit STREQUAL "0")
    message(FATAL_ERROR "Could not remove exact empty fixture directory: ${remove_error}")
  endif()
endfunction()


function(run expected diagnostic)
  execute_process(COMMAND "${PAGED_CLI}" ${ARGN}
    RESULT_VARIABLE exit OUTPUT_VARIABLE out ERROR_VARIABLE err
    OUTPUT_STRIP_TRAILING_WHITESPACE TIMEOUT 30)
  if(NOT exit STREQUAL expected)
    message(FATAL_ERROR "Unexpected exit ${exit}, expected ${expected}: ${out}${err}")
  endif()
  if(expected STREQUAL "0")
    if(NOT err STREQUAL "")
      message(FATAL_ERROR "Successful command wrote stderr: ${err}")
    endif()
  elseif(NOT out STREQUAL "" OR NOT err MATCHES "${diagnostic}")
    message(FATAL_ERROR "Expected failure with diagnostic ${diagnostic}: ${out}${err}")
  endif()
  set(output "${out}" PARENT_SCOPE)
endfunction()

if(MODE STREQUAL "exfat")
  set(path "${fixture}/must-not-exist.stor")
  run(1 "volume that supports sparse files" init "${path}" --capacity-gib 16)
  file(GLOB remnants "${fixture}/*")
  if(remnants)
    message(FATAL_ERROR "Unsupported volume left backing or sidecar files: ${remnants}")
  endif()
  remove_empty("${fixture}")
  message(STATUS "PagedRegion init rejected an unsupported volume, zero files")
  return()
elseif(NOT MODE STREQUAL "ntfs")
  message(FATAL_ERROR "Unknown test mode")
endif()

run(0 "" --help)
if(NOT output MATCHES "does not add system RAM")
  message(FATAL_ERROR "Help must distinguish backing files from RAM")
endif()
set(path "${fixture}/invalid.stor")
run(2 "Usage:" init "${path}")
run(1 "--capacity-gib" init "${path}" --capacity-gib 512)
run(1 "--cache-mib" init "${path}" --capacity-gib 16 --cache-mib 65)
run(1 "--cache-mib" init "${path}" --capacity-gib 16 --cache-mib +1)
run(1 "ambiguous or reserved" init "${path}:data" --capacity-gib 16)
run(1 "ambiguous or reserved" init "${fixture}/AUX.txt" --capacity-gib 16)
if(EXISTS "${path}")
  message(FATAL_ERROR "Invalid arguments unexpectedly created backing data")
endif()

set(traverse_from "${fixture}/parent-subdir")
file(MAKE_DIRECTORY "${traverse_from}")
run(1 "parent traversal" init "${traverse_from}/../must-not-traverse.stor" --capacity-gib 16)
if(EXISTS "${fixture}/must-not-traverse.stor")
  message(FATAL_ERROR "Parent traversal unexpectedly created backing data")
endif()

# Use a real Windows junction within this private fixture. It requires a
# sparse NTFS test volume, but not the privilege used to create symlinks.
set(junction_target "${fixture}/junction-target")
set(junction_path "${fixture}/workspace-junction")
file(MAKE_DIRECTORY "${junction_target}")
execute_process(COMMAND "${CMAKE_COMMAND}" -E env
    "STORAM_TEST_JUNCTION=${junction_path}" "STORAM_TEST_TARGET=${junction_target}"
    "${POWERSHELL_EXE}" -NoProfile -NonInteractive -Command
    "$ErrorActionPreference='Stop'; New-Item -ItemType Junction -Path $env:STORAM_TEST_JUNCTION -Target $env:STORAM_TEST_TARGET | Out-Null"
  RESULT_VARIABLE link_exit ERROR_VARIABLE link_error TIMEOUT 15)
if(NOT link_exit STREQUAL "0")
  message(FATAL_ERROR "Could not create the private NTFS junction control: ${link_error}")
endif()
execute_process(COMMAND "${PAGED_CLI}" init "${junction_path}/must-not-follow.stor" --capacity-gib 16
  RESULT_VARIABLE probe_exit OUTPUT_VARIABLE probe_out ERROR_VARIABLE probe_error TIMEOUT 30)
# Delete only the confirmed private junction itself; never recursively delete
# or traverse its target. Clean up before asserting the CLI result.
execute_process(COMMAND "${CMAKE_COMMAND}" -E env "STORAM_TEST_JUNCTION=${junction_path}"
    "${POWERSHELL_EXE}" -NoProfile -NonInteractive -Command
    "$ErrorActionPreference='Stop'; $p=[IO.Path]::GetFullPath($env:STORAM_TEST_JUNCTION); $i=Get-Item -LiteralPath $p; if($i.FullName -ne $p -or -not ($i.Attributes -band [IO.FileAttributes]::ReparsePoint)){throw 'Not the expected test junction'}; [IO.Directory]::Delete($p,$false)"
  RESULT_VARIABLE unlink_exit ERROR_VARIABLE unlink_error TIMEOUT 15)
if(NOT unlink_exit STREQUAL "0")
  message(FATAL_ERROR "Could not remove the private NTFS junction control: ${unlink_error}")
endif()
if(NOT probe_exit STREQUAL "1" OR NOT probe_out STREQUAL "" OR NOT probe_error MATCHES "plain directory without reparse points"
   OR EXISTS "${junction_target}/must-not-follow.stor")
  message(FATAL_ERROR "CLI did not reject a real junction before creating a backing: ${probe_error}")
endif()

set(taken "${fixture}/already-here.stor")
file(WRITE "${taken}" "existing backing sentinel")
file(SHA256 "${taken}" before)
run(1 "already exists" init "${taken}" --capacity-gib 16)
file(SHA256 "${taken}" after)
if(NOT before STREQUAL after)
  message(FATAL_ERROR "Existing backing file was modified")
endif()
file(REMOVE "${taken}")

foreach(sidecar IN ITEMS .wal .wal.tmp .tx.tmp)
  string(MAKE_C_IDENTIFIER "${sidecar}" safe)
  set(foreign "${fixture}/sidecar-${safe}.stor")
  file(WRITE "${foreign}${sidecar}" "foreign sidecar")
  file(SHA256 "${foreign}${sidecar}" before)
  run(1 "existing workspace sidecar" init "${foreign}" --capacity-gib 16)
  file(SHA256 "${foreign}${sidecar}" after)
  if(EXISTS "${foreign}" OR NOT before STREQUAL after)
    message(FATAL_ERROR "Existing sidecar was modified or unexpected backing created")
  endif()
  file(REMOVE "${foreign}${sidecar}")
endforeach()

foreach(cap IN ITEMS 16 128)
  set(workspace "${fixture}/workspace Ω with spaces-${cap}.stor")
  if(cap EQUAL 16)
    run(0 "" init "${workspace}" --capacity-gib "${cap}")
    set(expected_cache 4194304)
  else()
    run(0 "" init "${workspace}" --capacity-gib "${cap}" --cache-mib 8)
    set(expected_cache 8388608)
  endif()
  foreach(field IN ITEMS schema logical_bytes committed_generation page_cache_budget_bytes backing_allocated_bytes reopen_verified windows_ram_added)
    string(JSON ${field} GET "${output}" "${field}")
  endforeach()
  math(EXPR expected_logical "${cap} * 1073741824")
  if(NOT schema STREQUAL "storam-paged-init-v1" OR NOT logical_bytes EQUAL expected_logical
     OR NOT committed_generation EQUAL 0 OR NOT page_cache_budget_bytes EQUAL expected_cache
     OR NOT reopen_verified OR windows_ram_added)
    message(FATAL_ERROR "Unexpected initialization report: ${output}")
  endif()
  if(NOT backing_allocated_bytes MATCHES "^[1-9][0-9]*$" OR backing_allocated_bytes GREATER 8388608)
    message(FATAL_ERROR "Fresh workspace allocation missing, zero, or over 8 MiB: ${output}")
  endif()
  if(NOT EXISTS "${workspace}")
    message(FATAL_ERROR "Creation report did not leave an actual backing")
  endif()
  # Use a genuinely 64-bit Windows length source instead of the bundled
  # MinGW CMake file(SIZE) implementation for these multi-GiB sparse files.
  execute_process(COMMAND "${CMAKE_COMMAND}" -E env "STORAM_TEST_BACKING=${workspace}"
      "${POWERSHELL_EXE}" -NoProfile -NonInteractive -Command
      "$ErrorActionPreference='Stop'; (Get-Item -LiteralPath $env:STORAM_TEST_BACKING).Length"
    RESULT_VARIABLE length_exit OUTPUT_VARIABLE apparent ERROR_VARIABLE length_error
    OUTPUT_STRIP_TRAILING_WHITESPACE TIMEOUT 15)
  math(EXPR expected_apparent "${expected_logical} + 8192")
  if(NOT length_exit STREQUAL "0" OR NOT apparent MATCHES "^[1-9][0-9]*$"
     OR NOT apparent EQUAL expected_apparent)
    message(FATAL_ERROR "Invalid backing file length (expected=${expected_apparent}, apparent=${apparent}): ${length_error}")
  endif()
  foreach(sidecar IN ITEMS .wal .wal.tmp .tx.tmp)
    if(EXISTS "${workspace}${sidecar}")
      message(FATAL_ERROR "Initialization unexpectedly left a sidecar")
    endif()
  endforeach()
  file(REMOVE "${workspace}")
  message(STATUS "Native PagedRegion init ${cap} GiB: ${output}")
endforeach()
remove_empty("${traverse_from}")
remove_empty("${junction_target}")
remove_empty("${fixture}")
message(STATUS "PagedRegion init CLI passed traversal, junction, no-clobber, preserved-sidecar and sparse reopen controls")

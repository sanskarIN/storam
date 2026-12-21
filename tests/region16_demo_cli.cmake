if(NOT DEFINED REGION16 OR NOT EXISTS "${REGION16}")
  message(FATAL_ERROR "Missing native region16 executable")
endif()

# Never operate on an existing dataset. Leave this bounded fixture for review.
string(RANDOM LENGTH 16 ALPHABET "0123456789abcdef" fixture_id)
set(fixture "${CMAKE_CURRENT_BINARY_DIR}/region16-ctest-${fixture_id}")
if(EXISTS "${fixture}")
  message(FATAL_ERROR "Fixture destination already exists")
endif()
file(MAKE_DIRECTORY "${fixture}")
set(manifest "${fixture}/fresh.region")
set(id 941824)
set(final 17179869183)

function(cli expected)
  execute_process(COMMAND "${REGION16}" ${ARGN}
    RESULT_VARIABLE result OUTPUT_VARIABLE output ERROR_VARIABLE error
    OUTPUT_STRIP_TRAILING_WHITESPACE)
  if(NOT result STREQUAL "0" OR NOT output STREQUAL expected OR NOT error STREQUAL "")
    message(FATAL_ERROR "region16 ${ARGN}: status=${result}, stdout=${output}, stderr=${error}, expected=${expected}")
  endif()
endfunction()

function(reject expected)
  execute_process(COMMAND "${REGION16}" ${ARGN}
    RESULT_VARIABLE result OUTPUT_VARIABLE output ERROR_VARIABLE error)
  if(NOT result STREQUAL "1" OR NOT output STREQUAL "" OR NOT error MATCHES "${expected}")
    message(FATAL_ERROR "region16 ${ARGN}: expected rejection ${expected}; status=${result}, stdout=${output}, stderr=${error}")
  endif()
endfunction()

cli("created id=${id} logical_bytes=17179869184 segment_bytes=8388608" create "${manifest}" "${id}")
cli("00" read "${manifest}" "${id}" "${final}" 1)
cli("wrote_bytes=4" set "${manifest}" "${id}" 0 1234abcd)
cli("wrote_bytes=4" set "${manifest}" "${id}" 4294967296 89abcdef)
cli("wrote_bytes=4" set "${manifest}" "${id}" 8589934592 edcb9012)
cli("1234abcd" read "${manifest}" "${id}" 0 4)
cli("89abcdef" read "${manifest}" "${id}" 4294967296 4)
cli("edcb9012" read "${manifest}" "${id}" 8589934592 4)
cli("wrote_bytes=1" set "${manifest}" "${id}" "${final}" fe)
cli("fe" read "${manifest}" "${id}" "${final}" 1)
reject("byte range outside" read "${manifest}" "${id}" "${final}" 2)
reject("identity" read "${manifest}" 941825 0 1)

# Missing backing data must fail closed and identify the exact referenced pack.
set(missing_manifest "${fixture}/missing.region")
cli("created id=${id} logical_bytes=17179869184 segment_bytes=8388608" create "${missing_manifest}" "${id}")
cli("wrote_bytes=1" set "${missing_manifest}" "${id}" 0 aa)
file(REMOVE "${missing_manifest}.seg0.gen1")
reject("segment 0 generation 1: could not open snapshot" read "${missing_manifest}" "${id}" 0 1)

file(SHA256 "${manifest}" before_noop)
cli("wrote_bytes=4" set "${manifest}" "${id}" 8589934592 edcb9012)
file(SHA256 "${manifest}" after_noop)
if(NOT before_noop STREQUAL after_noop)
  message(FATAL_ERROR "No-op write changed manifest")
endif()

# 8 MiB boundary crossing via the actual CLI import/export entry points.
file(WRITE "${fixture}/input.bin" "boundary-marker")
cli("wrote_bytes=15" import "${manifest}" "${id}" 8388605 "${fixture}/input.bin")
cli("exported_bytes=15" export "${manifest}" "${id}" 8388605 15 "${fixture}/output.bin")
file(SHA256 "${fixture}/input.bin" input_hash)
file(SHA256 "${fixture}/output.bin" output_hash)
if(NOT input_hash STREQUAL output_hash)
  message(FATAL_ERROR "Cross-segment export differs from input")
endif()
reject("already exists" export "${manifest}" "${id}" 0 4 "${fixture}/output.bin")
file(SHA256 "${fixture}/output.bin" kept_hash)
if(NOT output_hash STREQUAL kept_hash)
  message(FATAL_ERROR "Existing export was modified")
endif()


# Stream past the 8 MiB single-export limit on a sparse fixture that starts
# three bytes below 4 GiB. The oracle is a 25,165,841-byte zero buffer with
# bytes 0..3=1234abcd, 4097..4098=fe41, 16777226..16777229=deb9c004.
set(stream_manifest "${fixture}/stream test.region")
set(stream_out "${fixture}/streamed output.bin")
set(stream_start 4294967293)
set(stream_length 25165841)
set(stream_sha 71714d6739debef911136361f5440ca4a22a1bf559b34645abc2164a74ee9743)
cli("created id=${id} logical_bytes=17179869184 segment_bytes=8388608" create "${stream_manifest}" "${id}")
cli("wrote_bytes=4" set "${stream_manifest}" "${id}" "${stream_start}" 1234abcd)
cli("wrote_bytes=2" set "${stream_manifest}" "${id}" 4294971390 fe41)
cli("wrote_bytes=4" set "${stream_manifest}" "${id}" 4311744519 deb9c004)
reject("read range" export "${stream_manifest}" "${id}" "${stream_start}" "${stream_length}" "${stream_out}")
cli("exported_bytes=${stream_length}" export-range "${stream_manifest}" "${id}" "${stream_start}" "${stream_length}" "${stream_out}")
file(SIZE "${stream_out}" streamed_size)
file(SHA256 "${stream_out}" streamed_sha)
if(NOT streamed_size STREQUAL stream_length OR NOT streamed_sha STREQUAL stream_sha OR EXISTS "${stream_out}.staging")
  message(FATAL_ERROR "Streamed export bytes, length or staging invariant failed")
endif()
reject("already exists" export-range "${stream_manifest}" "${id}" "${stream_start}" 1 "${stream_out}")
file(SHA256 "${stream_out}" streamed_kept_sha)
if(NOT streamed_kept_sha STREQUAL stream_sha)
  message(FATAL_ERROR "Streamed export modified an existing destination")
endif()
set(rejected_out "${fixture}/rejected streaming.bin")
reject("range outside region" export-range "${stream_manifest}" "${id}" "${final}" 2 "${rejected_out}")
reject("range outside region" export-range "${stream_manifest}" "${id}" 0 0 "${rejected_out}")
if(EXISTS "${rejected_out}" OR EXISTS "${rejected_out}.staging")
  message(FATAL_ERROR "Invalid stream range left output")
endif()
cli("exported_bytes=1" export-range "${stream_manifest}" "${id}" "${final}" 1 "${rejected_out}")
file(READ "${rejected_out}" terminal HEX)
if(NOT terminal STREQUAL "00")
  message(FATAL_ERROR "Streamed export could not read last region byte")
endif()
set(collision_out "${fixture}/collision streaming.bin")
file(WRITE "${collision_out}.staging" "must preserve existing stage")
file(SHA256 "${collision_out}.staging" collision_sha)
reject("staging path occupied" export-range "${stream_manifest}" "${id}" "${stream_start}" 1 "${collision_out}")
file(SHA256 "${collision_out}.staging" kept_collision_sha)
if(EXISTS "${collision_out}" OR NOT kept_collision_sha STREQUAL collision_sha)
  message(FATAL_ERROR "Streamed export changed a pre-existing stage")
endif()
# Damage the last touched nonempty pack. Earlier slices have already been
# written when this pack fails verification; no partial output may remain.
file(APPEND "${stream_manifest}.seg514.gen1" "corrupt")
set(corrupt_out "${fixture}/corrupt streaming.bin")
reject("segment 514 generation 1:" export-range "${stream_manifest}" "${id}" "${stream_start}" "${stream_length}" "${corrupt_out}")
if(EXISTS "${corrupt_out}" OR EXISTS "${corrupt_out}.staging")
  message(FATAL_ERROR "Late pack corruption published or stranded partial output")
endif()
message(STATUS "region16 streamed export passed: >8 MiB, cross-4 GiB, holes, exact digest, no-clobber, and late corruption")

# A clear removes the last page in segment 2047. Recreation must neither
# reuse the old generation nor alter untouched addresses.
cli("wrote_bytes=1" set "${manifest}" "${id}" "${final}" 00)
cli("00" read "${manifest}" "${id}" "${final}" 1)
cli("wrote_bytes=1" set "${manifest}" "${id}" "${final}" ab)
cli("ab" read "${manifest}" "${id}" "${final}" 1)
if(NOT EXISTS "${manifest}.seg2047.gen1" OR NOT EXISTS "${manifest}.seg2047.gen2")
  message(FATAL_ERROR "Generation did not advance after clearing a segment")
endif()
cli("89abcdef" read "${manifest}" "${id}" 4294967296 4)
message(STATUS "region16 CLI passed: boundary, reopen, no-op, import/export, overwrite refusal, generation after clear")

# Process-level failure controls in a new bounded fixture. Preplacing a
# staging file deterministically fails the final manifest install after both
# replacement packs are staged. This is not a power-loss simulation.
set(recovery "${fixture}/recovery.region")
cli("created id=${id} logical_bytes=17179869184 segment_bytes=8388608" create "${recovery}" "${id}")
cli("wrote_bytes=2" set "${recovery}" "${id}" 8388607 aabb)
file(SHA256 "${recovery}" pre_failure_manifest)
file(WRITE "${recovery}.staging" "occupied by the fixture")
file(SHA256 "${recovery}.staging" pre_failure_stage)
reject("staging path occupied" set "${recovery}" "${id}" 8388607 ccdd)
file(SHA256 "${recovery}" post_failure_manifest)
file(SHA256 "${recovery}.staging" post_failure_stage)
if(NOT pre_failure_manifest STREQUAL post_failure_manifest OR
   NOT pre_failure_stage STREQUAL post_failure_stage OR
   EXISTS "${recovery}.seg0.gen2" OR EXISTS "${recovery}.seg1.gen2" OR
   EXISTS "${recovery}.writer")
  message(FATAL_ERROR "Failed publication modified authoritative state or stranded owned files")
endif()
cli("aabb" read "${recovery}" "${id}" 8388607 2)
# Remove only interference created by this fixture; users must not edit paths to force recovery.
file(REMOVE "${recovery}.staging")
cli("wrote_bytes=2" set "${recovery}" "${id}" 8388607 ccdd)
cli("ccdd" read "${recovery}" "${id}" 8388607 2)

set(partial "${fixture}/unpublished-export.bin")
file(WRITE "${recovery}.seg1.gen2" "malformed")
reject("segment 1 generation 2: snapshot file size/type" export "${recovery}" "${id}" 8388607 2 "${partial}")
if(EXISTS "${partial}" OR EXISTS "${partial}.staging")
  message(FATAL_ERROR "Second-pack corruption published partial export")
endif()
cli("cc" read "${recovery}" "${id}" 8388607 1)
message(STATUS "region16 publication failure and cross-pack export forensic controls passed")

# Emulate process exit after a partial pack was staged or after a complete
# pack was installed but before its manifest committed. Neither is authoritative.
set(orphan "${fixture}/orphan.region")
cli("created id=${id} logical_bytes=17179869184 segment_bytes=8388608" create "${orphan}" "${id}")
cli("wrote_bytes=1" set "${orphan}" "${id}" 6 aa)
file(WRITE "${orphan}.seg0.gen2.staging" "incomplete process fixture")
file(WRITE "${orphan}.seg0.gen3" "unreferenced final fixture")
file(SHA256 "${orphan}.seg0.gen2.staging" before_orphan_stage)
file(SHA256 "${orphan}.seg0.gen3" before_orphan_final)
cli("aa" read "${orphan}" "${id}" 6 1)
cli("wrote_bytes=1" set "${orphan}" "${id}" 6 bb)
cli("bb" read "${orphan}" "${id}" 6 1)
file(SHA256 "${orphan}.seg0.gen2.staging" after_orphan_stage)
file(SHA256 "${orphan}.seg0.gen3" after_orphan_final)
if(NOT before_orphan_stage STREQUAL after_orphan_stage OR
   NOT before_orphan_final STREQUAL after_orphan_final OR
   EXISTS "${orphan}.seg0.gen2" OR
   NOT EXISTS "${orphan}.seg0.gen4")
  message(FATAL_ERROR "Staged or final orphan was reused or changed")
endif()
message(STATUS "region16 continued at a fresh generation past staged and final orphans")

# Emulate process termination after installing pack files and beginning a
# manifest update. A fresh CLI write must leave those entries untouched.
set(manifest_orphan "${fixture}/manifest-orphan.region")
cli("created id=${id} logical_bytes=17179869184 segment_bytes=8388608" create "${manifest_orphan}" "${id}")
cli("wrote_bytes=2" set "${manifest_orphan}" "${id}" 8388607 aabb)
file(WRITE "${manifest_orphan}.manifest-update-0.staging" "uncommitted manifest fixture")
file(WRITE "${manifest_orphan}.seg0.gen2" "uncommitted left pack")
file(WRITE "${manifest_orphan}.seg1.gen2" "uncommitted right pack")
file(SHA256 "${manifest_orphan}.manifest-update-0.staging" manifest_stage_before)
file(SHA256 "${manifest_orphan}.seg0.gen2" manifest_left_before)
file(SHA256 "${manifest_orphan}.seg1.gen2" manifest_right_before)
cli("aabb" read "${manifest_orphan}" "${id}" 8388607 2)
cli("wrote_bytes=2" set "${manifest_orphan}" "${id}" 8388607 ccdd)
cli("ccdd" read "${manifest_orphan}" "${id}" 8388607 2)
file(SHA256 "${manifest_orphan}.manifest-update-0.staging" manifest_stage_after)
file(SHA256 "${manifest_orphan}.seg0.gen2" manifest_left_after)
file(SHA256 "${manifest_orphan}.seg1.gen2" manifest_right_after)
if(NOT manifest_stage_before STREQUAL manifest_stage_after OR
   NOT manifest_left_before STREQUAL manifest_left_after OR
   NOT manifest_right_before STREQUAL manifest_right_after OR
   EXISTS "${manifest_orphan}.manifest-update-1.staging" OR
   NOT EXISTS "${manifest_orphan}.seg0.gen3" OR
   NOT EXISTS "${manifest_orphan}.seg1.gen3")
  message(FATAL_ERROR "Manifest publication reused an orphan or stranded owned staging")
endif()
message(STATUS "region16 manifest update survived an emulated interrupted publication")

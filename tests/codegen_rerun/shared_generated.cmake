# Two build folders of one project share its generated folder. Each runs codegen again after the
# other one rewrote the code, and stays idle while nothing changed. The rexglue tool generates a
# made-up project with two variants. The folders pass it another MAX_FILE_SIZE, which is part of the
# fingerprint of a module as the revision of the emitted code is, so they act as two SDKs.
# Run with cmake -DREXGLUE_ROOT=<root> -DWORK_DIR=<folder> -DGENERATOR=<name> -DMAKE_PROGRAM=<path>
# -DCONFIG=<name> -DTOOL=<path> -DUNIT_TESTS=<path> -P shared_generated.cmake

cmake_minimum_required(VERSION 3.25)

set(_project "${WORK_DIR}/project")
set(_stamps "${_project}/generated/global/codegen.stamp" "${_project}/generated/asia/codegen.stamp")

# run_step(<out_var> <command>...) fails the test when the command fails.
function (run_step out_var)
  execute_process(
    COMMAND ${ARGN}
    RESULT_VARIABLE _result
    OUTPUT_VARIABLE _output
    ERROR_VARIABLE _output
  )
  if (NOT _result EQUAL 0)
    message(FATAL_ERROR "${ARGN} failed with ${_result}\n${_output}")
  endif ()
  set(${out_var}
      "${_output}"
      PARENT_SCOPE
  )
endfunction ()

# configure(<build> <max file size>)
function (configure build size)
  run_step(
    _output
    ${CMAKE_COMMAND}
    -S
    "${REXGLUE_ROOT}/tests/codegen_rerun/shared_project"
    -B
    "${WORK_DIR}/${build}"
    -G
    "${GENERATOR}"
    "-DCMAKE_MAKE_PROGRAM=${MAKE_PROGRAM}"
    "-DCMAKE_BUILD_TYPE=${CONFIG}"
    "-DCMAKE_CONFIGURATION_TYPES=${CONFIG}"
    "-DREXGLUE_ROOT=${REXGLUE_ROOT}"
    "-DPROJECT_FOLDER=${_project}"
    "-DTOOL=${TOOL}"
    "-DMAX_FILE_SIZE=${size}"
  )
endfunction ()

# build(<build> <what> <runs>) builds the step. Runs is TRUE when codegen must run, FALSE when the
# build must be idle. Leaves the fingerprints of the modules in _fingerprints.
function (build build what runs)
  run_step(_output ${CMAKE_COMMAND} -E sleep 0.1)
  run_step(
    _output ${CMAKE_COMMAND} --build "${WORK_DIR}/${build}" --config "${CONFIG}" --target
    demo_codegen
  )
  if (_output MATCHES "Generating recompiled code")
    set(_ran TRUE)
  else ()
    set(_ran FALSE)
  endif ()
  if (NOT _ran STREQUAL "${runs}")
    message(SEND_ERROR "${what}: codegen ran is ${_ran}, expected ${runs}\n${_output}")
  endif ()
  set(_all "")
  foreach (_stamp IN LISTS _stamps)
    file(READ "${_stamp}" _text)
    string(JSON _fingerprint GET "${_text}" fingerprint)
    list(APPEND _all "${_fingerprint}")
  endforeach ()
  set(_fingerprints
      "${_all}"
      PARENT_SCOPE
  )
endfunction ()

# expect_code(<what> <fingerprints>)
function (expect_code what fingerprints)
  if (NOT "${_fingerprints}" STREQUAL "${fingerprints}")
    message(SEND_ERROR "${what}: the generated code is that of the other build folder")
  endif ()
endfunction ()

file(REMOVE_RECURSE "${WORK_DIR}")
set(ENV{REX_VARIANT_PROJECT_DIR} "${_project}")
get_filename_component(_unit_folder "${UNIT_TESTS}" DIRECTORY)
execute_process(
  COMMAND "${UNIT_TESTS}" "The project with two variants is written*"
  WORKING_DIRECTORY "${_unit_folder}"
  RESULT_VARIABLE _written
  OUTPUT_QUIET
)
if (NOT _written EQUAL 0)
  message(FATAL_ERROR "the project was not written (${_written})")
endif ()

# The first run writes sdk_version into the manifest, whose content is in the fingerprint.
run_step(_output "${TOOL}" codegen "${_project}/demo_manifest.toml")

configure(first 200000)
configure(second 300000)
build(first "first build" TRUE)
build(first "nothing changed" FALSE)
set(_first "${_fingerprints}")

build(second "first build of the second folder" TRUE)
set(_second "${_fingerprints}")
if (_first STREQUAL _second)
  message(FATAL_ERROR "the two folders generate with the same fingerprint")
endif ()
build(second "nothing changed in the second folder" FALSE)

build(first "the second folder rewrote the code" TRUE)
expect_code("the first folder after the second" "${_first}")
build(first "nothing changed after it" FALSE)
build(second "the first folder rewrote the code" TRUE)
expect_code("the second folder after the first" "${_second}")
build(second "nothing changed after that" FALSE)

# One module is enough.
list(GET _stamps 1 _stamp)
file(REMOVE "${_stamp}")
build(second "a module without a stamp" TRUE)
expect_code("a module without a stamp" "${_second}")
build(second "nothing changed after a lost stamp" FALSE)

file(REMOVE_RECURSE "${_project}/generated")
run_step(_output ${CMAKE_COMMAND} --build "${WORK_DIR}/second" --config "${CONFIG}")
build(second "nothing changed after a lost generated folder" FALSE)
expect_code("a lost generated folder" "${_second}")
build(first "the generated folder was lost and written by the second folder" TRUE)
expect_code("the first folder after a lost generated folder" "${_first}")
build(first "nothing changed at the end" FALSE)

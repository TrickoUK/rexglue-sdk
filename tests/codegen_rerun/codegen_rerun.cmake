# The codegen step runs again when its tool changed, and not when nothing did. The command line is
# the same in both cases, as it is after an SDK install over the old one. Covers a tool of the same
# build and an imported one.
# Run with cmake -DREXGLUE_ROOT=<root> -DWORK_DIR=<folder> -DGENERATOR=<name> -DMAKE_PROGRAM=<path>
# -DC_COMPILER=<path> -DCONFIG=<name> -P codegen_rerun.cmake

cmake_minimum_required(VERSION 3.25)

# run_step(<command>...) fails the test when the command fails.
function (run_step)
  execute_process(
    COMMAND ${ARGN}
    RESULT_VARIABLE _result
    OUTPUT_VARIABLE _output
    ERROR_VARIABLE _output
  )
  if (NOT _result EQUAL 0)
    message(FATAL_ERROR "${ARGN} failed with ${_result}\n${_output}")
  endif ()
endfunction ()

# configure(<build> <revision> <imported tool>)
function (configure build revision imported)
  run_step(
    ${CMAKE_COMMAND}
    -S
    "${REXGLUE_ROOT}/tests/codegen_rerun/project"
    -B
    "${build}"
    -G
    "${GENERATOR}"
    "-DCMAKE_MAKE_PROGRAM=${MAKE_PROGRAM}"
    "-DCMAKE_C_COMPILER=${C_COMPILER}"
    "-DCMAKE_BUILD_TYPE=${CONFIG}"
    "-DCMAKE_CONFIGURATION_TYPES=${CONFIG}"
    "-DREXGLUE_ROOT=${REXGLUE_ROOT}"
    "-DMANIFEST=${WORK_DIR}/manifest.toml"
    "-DTOOL_REVISION=${revision}"
    "-DIMPORTED_TOOL=${imported}"
  )
endfunction ()

# build_and_expect(<build> <what> <runs>) builds the step and checks which tools ran so far.
function (build_and_expect build what runs)
  run_step(${CMAKE_COMMAND} -E sleep 1.1)
  run_step(${CMAKE_COMMAND} --build "${build}" --config "${CONFIG}" --target demo_codegen)
  file(STRINGS "${build}/work/runs.txt" _runs)
  if (NOT "${_runs}" STREQUAL "${runs}")
    message(SEND_ERROR "${what}: the tools that ran are '${_runs}', expected '${runs}'")
  endif ()
endfunction ()

file(REMOVE_RECURSE "${WORK_DIR}")
file(WRITE "${WORK_DIR}/manifest.toml" "# made up\n")
foreach (_build IN ITEMS in_tree imported)
  # rexglue_project writes both lists empty when they are missing.
  file(WRITE "${WORK_DIR}/${_build}/work/generated/sources.cmake" "")
  file(WRITE "${WORK_DIR}/${_build}/work/generated/shaders.cmake" "")
endforeach ()

set(_in_tree "${WORK_DIR}/in_tree")
configure("${_in_tree}" one "")
build_and_expect("${_in_tree}" "first build in tree" "one")
build_and_expect("${_in_tree}" "nothing changed in tree" "one")
file(GLOB_RECURSE _first "${_in_tree}/tool" "${_in_tree}/tool.exe")
file(COPY_FILE "${_first}" "${WORK_DIR}/first")
configure("${_in_tree}" two "")
build_and_expect("${_in_tree}" "a rebuilt tool in tree" "one;two")
build_and_expect("${_in_tree}" "nothing changed after it" "one;two")

# The imported tool is a file outside the build that is replaced with the build files left alone.
file(GLOB_RECURSE _second "${_in_tree}/tool" "${_in_tree}/tool.exe")
set(_installed "${WORK_DIR}/installed/rexglue")
file(MAKE_DIRECTORY "${WORK_DIR}/installed")
file(COPY_FILE "${WORK_DIR}/first" "${_installed}")
set(_imported "${WORK_DIR}/imported")
configure("${_imported}" unused "${_installed}")
build_and_expect("${_imported}" "first build with an installed tool" "one")
build_and_expect("${_imported}" "nothing changed" "one")
file(COPY_FILE "${_second}" "${_installed}")
file(TOUCH_NOCREATE "${_installed}")
build_and_expect("${_imported}" "another tool installed at the same path" "one;two")
build_and_expect("${_imported}" "nothing changed after the install" "one;two")

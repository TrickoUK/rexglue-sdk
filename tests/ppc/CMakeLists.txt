set(CMAKE_FOLDER "tests/ppc")

include(ppc_test_pipeline)

# The tests expect VMX float arithmetic to round to nearest whatever FPSCR RN holds: documented for
# AltiVec (AltiVec PEM, Motorola/Freescale), Xenia does the same (fixed VMX MXCSR), unverified on
# Xenon VMX128 (needs a console run of rand_vmx_under_rn.s, as the NaN rules do). Games get it only
# with the codegen key vmx_round_nearest. OFF recompiles the tests with the
# default codegen: then the VMX cases under a scalar RN (rand_vmx_under_rn.s, instr_fpscr_rn.s) fail.
option(REXGLUE_PPC_TESTS_VMX_ROUND_NEAREST "Recompile the PPC tests with vmx_round_nearest" ON)

set(PPC_OBJ_DIR ${CMAKE_BINARY_DIR}/tests/ppc/obj)
set(PPC_BIN_DIR ${CMAKE_BINARY_DIR}/tests/ppc/bin)
set(PPC_GEN_DIR ${CMAKE_BINARY_DIR}/tests/ppc/generated)

file(MAKE_DIRECTORY ${PPC_OBJ_DIR})
file(MAKE_DIRECTORY ${PPC_BIN_DIR})
file(MAKE_DIRECTORY ${PPC_GEN_DIR})

file(GLOB ASM_FILES ${CMAKE_CURRENT_SOURCE_DIR}/asm/*.s)
list(LENGTH ASM_FILES NUM_TESTS)

if (NUM_TESTS EQUAL 0)
  message(WARNING "No test files found in ${CMAKE_CURRENT_SOURCE_DIR}/asm/")
  return()
endif ()

message(STATUS "Found ${NUM_TESTS} PPC instruction test files")

foreach (asm_file ${ASM_FILES})
  ppc_add_test_binary(${asm_file} ${PPC_OBJ_DIR} ${PPC_BIN_DIR})
endforeach ()

get_property(TEST_BINS GLOBAL PROPERTY PPC_TEST_BINS)
get_property(TEST_MAPS GLOBAL PROPERTY PPC_TEST_MAPS)

# The cases split into one file per entry so they compile in parallel
set(PPC_CASE_SOURCES
    ${PPC_GEN_DIR}/ppc_test_cases_0.cpp
    ${PPC_GEN_DIR}/ppc_test_cases_1.cpp
    ${PPC_GEN_DIR}/ppc_test_cases_2.cpp
    ${PPC_GEN_DIR}/ppc_test_cases_3.cpp
    ${PPC_GEN_DIR}/ppc_test_cases_4.cpp
    ${PPC_GEN_DIR}/ppc_test_cases_5.cpp
    ${PPC_GEN_DIR}/ppc_test_cases_6.cpp
    ${PPC_GEN_DIR}/ppc_test_cases_7.cpp
)
list(LENGTH PPC_CASE_SOURCES PPC_CASE_FILES)

# Generate Catch2 test code from recompiled binaries
add_custom_command(
  OUTPUT ${PPC_GEN_DIR}/ppc_test_functions.cpp ${PPC_CASE_SOURCES} ${PPC_GEN_DIR}/ppc_test_decls.h
  COMMAND $<TARGET_FILE:rexglue> recompile-tests --output=${PPC_GEN_DIR} --bin-dir=${PPC_BIN_DIR}
          --asm-dir=${CMAKE_CURRENT_SOURCE_DIR}/asm --case-files=${PPC_CASE_FILES}
          --vmx-round-nearest=$<IF:$<BOOL:${REXGLUE_PPC_TESTS_VMX_ROUND_NEAREST}>,true,false>
  DEPENDS ${TEST_BINS} ${TEST_MAPS} ${ASM_FILES} rexglue
  COMMENT "Generating Catch2 test code with rexglue"
  VERBATIM
)

add_executable(ppc_tests ${PPC_GEN_DIR}/ppc_test_functions.cpp ${PPC_CASE_SOURCES})
rexglue_link_host_allocator(ppc_tests)
rex_target_pch(ppc_tests)

set_source_files_properties(
  ${PPC_GEN_DIR}/ppc_test_functions.cpp ${PPC_CASE_SOURCES} ${PPC_GEN_DIR}/ppc_test_decls.h
  PROPERTIES GENERATED TRUE
)

target_include_directories(ppc_tests PRIVATE ${PPC_GEN_DIR})

target_link_libraries(ppc_tests PRIVATE simde rexkernel Catch2::Catch2WithMain)

set_target_properties(ppc_tests PROPERTIES RUNTIME_OUTPUT_DIRECTORY $<TARGET_FILE_DIR:rexkernel>)
if (UNIX AND NOT APPLE)
  rexglue_set_rpath(ppc_tests "$ORIGIN")
endif ()

target_compile_options(
  ppc_tests PRIVATE -UTRACY_ENABLE -UREXGLUE_ENABLE_PROFILING -UREXGLUE_ENABLE_PERF_COUNTERS
)

include(Catch)
catch_discover_tests(
  ppc_tests
  DISCOVERY_MODE
  PRE_TEST
  TEST_PREFIX
  "ppc."
  PROPERTIES
  LABELS
  "ppc;instructions"
  TIMEOUT
  60
)

# The generated rand_*.s files are committed; these two checks keep them honest (model facts, and generator output equal
# to the committed files). See gen/README.md.
find_package(Python3 COMPONENTS Interpreter QUIET)
if (Python3_FOUND)
  add_test(NAME ppc.random_model_selftest COMMAND ${Python3_EXECUTABLE}
                                                   ${CMAKE_CURRENT_SOURCE_DIR}/gen/ppc_model_test.py)
  add_test(NAME ppc.random_tests_current
           COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/gen/gen_random_instr.py --check --out
                   ${CMAKE_CURRENT_SOURCE_DIR}/asm
  )
  # The left-out cases can be emitted (rand_gaps_*.s) to see which pass once the recompiler is fixed
  add_test(NAME ppc.random_gaps_emit
           COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/gen/gen_random_instr.py --emit-gaps
                   ${CMAKE_CURRENT_BINARY_DIR}/gaps
  )
  set_tests_properties(ppc.random_model_selftest ppc.random_tests_current ppc.random_gaps_emit
                       PROPERTIES LABELS "ppc;generator")
else ()
  message(WARNING "Python 3 not found: the generated PPC tests (asm/rand_*.s) still build and run, but the checks that keep "
                  "them honest (ppc.random_model_selftest, ppc.random_tests_current, ppc.random_gaps_emit) are not registered")
endif ()

message(STATUS "Configured PPC test suite with ${NUM_TESTS} test files")

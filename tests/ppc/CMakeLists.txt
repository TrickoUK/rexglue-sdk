set(CMAKE_FOLDER "tests/ppc")

include(ppc_test_pipeline)

set(PPC_OBJ_DIR ${CMAKE_BINARY_DIR}/tests/ppc/obj)
set(PPC_BIN_DIR ${CMAKE_BINARY_DIR}/tests/ppc/bin)

file(MAKE_DIRECTORY ${PPC_OBJ_DIR})
file(MAKE_DIRECTORY ${PPC_BIN_DIR})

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

include(Catch)

# One test set: the asm cases recompiled with one codegen setting, as their own executable and ctest prefix.
#   ppc.*      the default codegen, what games ship (vmx_round_nearest on since 2026-12-18): VMX float arithmetic
#              rounds to nearest whatever FPSCR RN holds. Every case runs. That rule is documented for AltiVec
#              (AltiVec PEM, Motorola/Freescale) and Xenia does the same (fixed VMX MXCSR); it is unverified on Xenon
#              VMX128 (needs a console run of rand_vmx_under_rn.s, as the NaN rules do).
#   ppc_off.*  vmx_round_nearest = false, the opt-out a title can still set: VMX float code rounds by FPSCR RN. Cases
#              marked `#_ REQUIRES vmx_round_nearest` are left out: they are the known gaps of the opt-out
#              (gen/known_gaps.txt `requires` entries).
function(ppc_add_test_set target prefix gen_dir vmx_round_nearest)
  file(MAKE_DIRECTORY ${gen_dir})
  # The cases split into one file per entry so they compile in parallel
  set(case_sources)
  foreach (part RANGE 7)
    list(APPEND case_sources ${gen_dir}/ppc_test_cases_${part}.cpp)
  endforeach ()
  list(LENGTH case_sources case_files)

  # Generate Catch2 test code from recompiled binaries
  add_custom_command(
    OUTPUT ${gen_dir}/ppc_test_functions.cpp ${case_sources} ${gen_dir}/ppc_test_decls.h
    COMMAND $<TARGET_FILE:rex::rexglue> recompile-tests --output=${gen_dir} --bin-dir=${PPC_BIN_DIR}
            --asm-dir=${CMAKE_CURRENT_SOURCE_DIR}/asm --case-files=${case_files}
            --vmx-round-nearest=${vmx_round_nearest}
    DEPENDS ${TEST_BINS} ${TEST_MAPS} ${ASM_FILES} rex::rexglue
    COMMENT "Generating Catch2 test code with rexglue (${prefix})"
    VERBATIM
  )

  add_executable(${target} ${gen_dir}/ppc_test_functions.cpp ${case_sources})
  rexglue_link_host_allocator(${target})
  rex_target_pch(${target})

  set_source_files_properties(
    ${gen_dir}/ppc_test_functions.cpp ${case_sources} ${gen_dir}/ppc_test_decls.h
    PROPERTIES GENERATED TRUE
  )

  target_include_directories(${target} PRIVATE ${gen_dir})

  target_link_libraries(${target} PRIVATE simde rexkernel Catch2::Catch2WithMain)

  set_target_properties(${target} PROPERTIES RUNTIME_OUTPUT_DIRECTORY $<TARGET_FILE_DIR:rexkernel>)
  if (UNIX AND NOT APPLE)
    rexglue_set_rpath(${target} "$ORIGIN")
  endif ()

  target_compile_options(
    ${target} PRIVATE -UTRACY_ENABLE -UREXGLUE_ENABLE_PROFILING -UREXGLUE_ENABLE_PERF_COUNTERS
  )

  catch_discover_tests(
    ${target}
    DISCOVERY_MODE
    PRE_TEST
    TEST_PREFIX
    "${prefix}."
    PROPERTIES
    LABELS
    "ppc;instructions"
    TIMEOUT
    60
  )
endfunction()

ppc_add_test_set(ppc_tests ppc ${CMAKE_BINARY_DIR}/tests/ppc/generated true)
ppc_add_test_set(ppc_tests_off ppc_off ${CMAKE_BINARY_DIR}/tests/ppc/generated_off false)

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

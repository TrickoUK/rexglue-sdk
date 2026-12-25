set(CMAKE_FOLDER "tests")

add_subdirectory(modules)

# The provider modules hold no dynamic initializer
rexglue_audit_provider_init(rexfilesystem)
rexglue_audit_provider_init(rexfilesystem-objects)
rexglue_audit_provider_init(rexapu)
rexglue_audit_provider_init(rexhid)
rexglue_audit_provider_init(rexui)
rexglue_audit_provider_init(rexgpu)
rexglue_audit_provider_init(rexxam)
rexglue_audit_provider_init(rexxbdm)
rexglue_audit_provider_init(rexapu-sdl3)
rexglue_audit_provider_init(rexhid-sdl3)
rexglue_audit_provider_init(rexui-sdl3)
if (WIN32)
  rexglue_audit_provider_init(rexhid-xinput)
endif ()

# The shared Xenos code reaches a title only through the title context
add_test(NAME gpu_no_runtime_include
         COMMAND ${CMAKE_COMMAND} -DGPU_SOURCE_DIR=${PROJECT_SOURCE_DIR}/src/gpu -P
                 ${PROJECT_SOURCE_DIR}/cmake/check_gpu_includes.cmake
)

# Arguments rexglue_configure_target refuses fail configure and name the cause
function (add_configure_target_args_test name arguments expected)
  add_test(NAME ${name}
           COMMAND ${CMAKE_COMMAND} -DREXGLUE_ROOT=${PROJECT_SOURCE_DIR} "-DARGS=${arguments}" -P
                   ${CMAKE_CURRENT_SOURCE_DIR}/configure_target_args.cmake
  )
  set_tests_properties(${name} PROPERTIES PASS_REGULAR_EXPRESSION "${expected}")
endfunction ()

add_configure_target_args_test(
  configure_target_rejects_gpu_plugins "GPU_PLUGINS$<SEMICOLON>xenos"
  "'GPU_PLUGINS'[ \n]+is[ \n]+not[ \n]+accepted"
)
add_configure_target_args_test(
  configure_target_rejects_no_copy_with_exclude "NO_COPY$<SEMICOLON>EXCLUDE$<SEMICOLON>rexapu"
  "cannot[ \n]+be[ \n]+combined[ \n]+with[ \n]+EXCLUDE"
)
add_configure_target_args_test(
  configure_target_rejects_unknown_exclude_name "EXCLUDE$<SEMICOLON>rexnothing"
  "'rexnothing'[ \n]+is[ \n]+not[ \n]+copied.*Valid[ \n]+names:[ \n]+rexfilesystem"
)
add_configure_target_args_test(
  configure_target_rejects_empty_exclude "EXCLUDE"
  "EXCLUDE[ \n]+needs[ \n]+at[ \n]+least[ \n]+one[ \n]+name"
)

# The CPU flags: Zen 3 by default with the small code model, the kill switches restore the old flags
function (add_cpu_flags_test name arguments expected)
  add_test(NAME ${name}
           COMMAND ${CMAKE_COMMAND} -DREXGLUE_ROOT=${PROJECT_SOURCE_DIR} ${arguments} -P
                   ${CMAKE_CURRENT_SOURCE_DIR}/cpu_flags.cmake
  )
  set_tests_properties(${name} PROPERTIES PASS_REGULAR_EXPRESSION "${expected}")
endfunction ()
add_cpu_flags_test(cpu_flags_default "" "cpu flags: \\[-mcmodel=small -march=znver3 -ffp-contract=off\\]")
add_cpu_flags_test(cpu_flags_sse41_kill_switch "-DREXGLUE_X86_MARCH=" "cpu flags: \\[-mcmodel=small -msse4.1\\]")
add_cpu_flags_test(
  cpu_flags_large_kill_switch "-DREXGLUE_CODE_MODEL=large"
  "cpu flags: \\[-mcmodel=large -march=znver3 -ffp-contract=off\\].*large code model: ON"
)
add_cpu_flags_test(cpu_flags_rejects_unknown_model "-DREXGLUE_CODE_MODEL=tiny" "must be small, medium or large")

# The flags of this build: a guest fmul and fadd stay unfused, and a guest fused op is the FMA
# instruction when the -march has it (not a libm call)
if (CMAKE_SYSTEM_PROCESSOR MATCHES "x86_64|AMD64" AND NOT MSVC)
  add_test(NAME cpu_flags_no_contraction
           COMMAND ${CMAKE_CXX_COMPILER} ${REXGLUE_CPU_FLAGS} -O3 -S -o -
                   ${CMAKE_CURRENT_SOURCE_DIR}/cpu_flags/separate_mul_add.cpp
  )
  set_tests_properties(
    cpu_flags_no_contraction PROPERTIES PASS_REGULAR_EXPRESSION "mulsd" FAIL_REGULAR_EXPRESSION "fmadd|fmsub"
  )
  if (REXGLUE_X86_MARCH)
    add_test(NAME cpu_flags_guest_fma_inline
             COMMAND ${CMAKE_CXX_COMPILER} ${REXGLUE_CPU_FLAGS} -O3 -S -o -
                     ${CMAKE_CURRENT_SOURCE_DIR}/cpu_flags/guest_fused.cpp
    )
    set_tests_properties(
      cpu_flags_guest_fma_inline PROPERTIES PASS_REGULAR_EXPRESSION "vfmadd" FAIL_REGULAR_EXPRESSION "call.*fma"
    )
  endif ()
endif ()

# The rexglue tool ends with 0, 1 or 64
function (add_rexglue_exit_code_test name expected)
  string(JOIN "$<SEMICOLON>" arguments ${ARGN})
  add_test(
    NAME ${name}
    COMMAND ${CMAKE_COMMAND} -DTOOL=$<TARGET_FILE:rex::rexglue> "-DARGS=${arguments}"
            -DEXPECTED=${expected} -P ${CMAKE_CURRENT_SOURCE_DIR}/rexglue_exit_code/exit_code.cmake
  )
endfunction ()

add_rexglue_exit_code_test(rexglue_exit_code_unknown_option 64 --bogus)
add_rexglue_exit_code_test(rexglue_exit_code_help 0 --help)
add_rexglue_exit_code_test(rexglue_exit_code_version 0 --version)
add_rexglue_exit_code_test(rexglue_exit_code_bad_log_level 64 --log-level=nope list shim)
add_rexglue_exit_code_test(rexglue_exit_code_failed_command 1 codegen no_such_manifest.toml)

# A changed header gets the time of the install and an unchanged one keeps its time
add_test(
  NAME install_header_times
  COMMAND
    ${CMAKE_COMMAND} -DREXGLUE_ROOT=${PROJECT_SOURCE_DIR}
    -DWORK_DIR=${CMAKE_CURRENT_BINARY_DIR}/install_times -DGENERATOR=${CMAKE_GENERATOR}
    -DMAKE_PROGRAM=${CMAKE_MAKE_PROGRAM} -P
    ${CMAKE_CURRENT_SOURCE_DIR}/install_times/install_times.cmake
)

# The codegen step of a project runs again when the rexglue tool changed at the same path
add_test(
  NAME codegen_reruns_for_a_new_tool
  COMMAND
    ${CMAKE_COMMAND} -DREXGLUE_ROOT=${PROJECT_SOURCE_DIR}
    -DWORK_DIR=${CMAKE_CURRENT_BINARY_DIR}/codegen_rerun -DGENERATOR=${CMAKE_GENERATOR}
    -DMAKE_PROGRAM=${CMAKE_MAKE_PROGRAM} -DC_COMPILER=${CMAKE_C_COMPILER} -DCONFIG=$<CONFIG> -P
    ${CMAKE_CURRENT_SOURCE_DIR}/codegen_rerun/codegen_rerun.cmake
)

# Build folders that share a generated folder notice each other's code
add_test(
  NAME codegen_reruns_for_code_of_another_folder
  COMMAND
    ${CMAKE_COMMAND} -DREXGLUE_ROOT=${PROJECT_SOURCE_DIR}
    -DWORK_DIR=${CMAKE_CURRENT_BINARY_DIR}/codegen_shared -DGENERATOR=${CMAKE_GENERATOR}
    -DMAKE_PROGRAM=${CMAKE_MAKE_PROGRAM} -DCONFIG=$<CONFIG> -DTOOL=$<TARGET_FILE:rexglue>
    -DUNIT_TESTS=$<TARGET_FILE:unit_tests> -P
    ${CMAKE_CURRENT_SOURCE_DIR}/codegen_rerun/shared_generated.cmake
)

# The SDK install twice into one folder moves no file time, and equals a plain install. It needs
# every target built, so quick runs leave it out by the install label
add_test(
  NAME install_sdk_times
  COMMAND
    ${CMAKE_COMMAND} -DBUILD_DIR=${CMAKE_BINARY_DIR} -DCONFIG=$<CONFIG>
    -DWORK_DIR=${CMAKE_CURRENT_BINARY_DIR}/install_sdk -P
    ${CMAKE_CURRENT_SOURCE_DIR}/install_times/install_sdk.cmake
)
set_tests_properties(install_sdk_times PROPERTIES LABELS install)

# Compile and run checks for the entry point macros
add_subdirectory(samples)

add_subdirectory(headers)

add_subdirectory(unit)

# Needs the PPC toolchain
if (REXGLUE_BUILD_PPC_TESTS)
  add_subdirectory(ppc)
endif ()

# Builds every test executable and test module. The folder is excluded from the default target, so
# build this target before ctest. Object libraries and targets with REXGLUE_BUILT_BY_TEST are left
# out, since a test builds them itself.
function (_rexglue_collect_test_targets folder out_var)
  get_property(
    _targets
    DIRECTORY "${folder}"
    PROPERTY BUILDSYSTEM_TARGETS
  )
  foreach (_target IN LISTS _targets)
    get_target_property(_type ${_target} TYPE)
    get_target_property(_built_by_test ${_target} REXGLUE_BUILT_BY_TEST)
    if (_type MATCHES "^(EXECUTABLE|SHARED_LIBRARY|MODULE_LIBRARY)$" AND NOT _built_by_test)
      list(APPEND _found ${_target})
    endif ()
  endforeach ()
  get_property(
    _folders
    DIRECTORY "${folder}"
    PROPERTY SUBDIRECTORIES
  )
  foreach (_folder IN LISTS _folders)
    _rexglue_collect_test_targets("${_folder}" _nested)
    list(APPEND _found ${_nested})
  endforeach ()
  set(${out_var}
      ${_found}
      PARENT_SCOPE
  )
endfunction ()

_rexglue_collect_test_targets("${CMAKE_CURRENT_SOURCE_DIR}" _rexglue_test_targets)
add_custom_target(rexglue_tests COMMENT "Building the tests")
# Some tests run the rexglue tool, which is not a test target. Without it here they run the last
# one built.
add_dependencies(rexglue_tests ${_rexglue_test_targets} rexglue)

# Every unit test is its own ctest entry and its own process, so ctest runs them side by side
set(REXTEST_PARALLEL
    8
    CACHE STRING "Tests that the rextest_check_all target runs at the same time"
)

# Builds every test program, then runs ctest for the configuration that was built
add_custom_target(
  rextest_check_all
  COMMAND ${CMAKE_CTEST_COMMAND} --test-dir ${CMAKE_BINARY_DIR} -C $<CONFIG> --output-on-failure
          --parallel ${REXTEST_PARALLEL}
  USES_TERMINAL VERBATIM
  COMMENT "Running every test"
)
add_dependencies(rextest_check_all rexglue_tests)

set(REXTEST_BENCHMARK_FILTER
    "[benchmark]"
    CACHE STRING "Catch2 test spec that the rextest_benchmark_all target runs"
)
set(REXTEST_BENCHMARK_SAMPLES
    100
    CACHE STRING "Samples that the rextest_benchmark_all target takes for each benchmark"
)
# Catch2 times the first run of a benchmark over the warm up and gives up after a run of 2^29
# calls, so the warm up stays below 2^29 calls of the fastest case, about 158 ms for an empty body
# that takes 0.294 ns on an Apple M2
set(REXTEST_BENCHMARK_WARMUP_MS
    100
    CACHE STRING "Warm up time in ms that the rextest_benchmark_all target gives each benchmark"
)
option(REXTEST_BENCHMARK_HIGH_PRIORITY
       "Run the rextest_benchmark_all target in the high priority class on Windows" ON
)

# Runs every benchmark with full sampling and writes the CSV file the benchmarks page lists
add_custom_target(
  rextest_benchmark_all
  COMMAND
    ${CMAKE_COMMAND} -DUNIT_TESTS=$<TARGET_FILE:unit_tests> -DCONFIG=$<CONFIG>
    -DOUTPUT_DIR=${CMAKE_BINARY_DIR}/rextest -DSOURCE_DIR=${PROJECT_SOURCE_DIR}
    "-DFILTER=${REXTEST_BENCHMARK_FILTER}" -DSAMPLES=${REXTEST_BENCHMARK_SAMPLES}
    -DWARMUP_MS=${REXTEST_BENCHMARK_WARMUP_MS} -DHIGH_PRIORITY=${REXTEST_BENCHMARK_HIGH_PRIORITY}
    -DSDK_VERSION=${REXGLUE_FULL_VERSION}
    "-DCOMPILER=${CMAKE_CXX_COMPILER_ID} ${CMAKE_CXX_COMPILER_VERSION}" -P
    ${PROJECT_SOURCE_DIR}/cmake/rextest_benchmark.cmake
  USES_TERMINAL VERBATIM
  COMMENT "Running every benchmark"
)
add_dependencies(rextest_benchmark_all unit_tests)

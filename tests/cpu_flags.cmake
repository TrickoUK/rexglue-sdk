# Prints the CPU flags and link flags rexglue_cpu_flags and rexglue_link_flags give on Linux x86_64.
# Run with cmake -DREXGLUE_ROOT=<root> [-DREXGLUE_X86_MARCH=<march>] [-DREXGLUE_CODE_MODEL=<model>] -P.
cmake_minimum_required(VERSION 3.25)

set(CMAKE_SYSTEM_PROCESSOR x86_64)
set(UNIX ON)
set(APPLE OFF)
set(CMAKE_CXX_COMPILER_ID Clang)
include(${REXGLUE_ROOT}/cmake/rexglue_target.cmake)

rexglue_cpu_flags(flags)
string(REPLACE ";" " " flags "${flags}")
message("cpu flags: [${flags}]")
rexglue_uses_large_code_model(large)
message("large code model: ${large}")

cmake_minimum_required(VERSION 3.25)
project(codegen_rerun C)

include(${REXGLUE_ROOT}/cmake/rexglue_codegen.cmake)

# The tool is a target of this build, as with REXSDK_DIR, or an imported one, as with an install.
add_executable(tool tool.c)
target_compile_definitions(
  tool PRIVATE "TOOL_REVISION=\"${TOOL_REVISION}\"" _CRT_SECURE_NO_WARNINGS
)
if (IMPORTED_TOOL)
  add_executable(rex::rexglue IMPORTED)
  set_target_properties(rex::rexglue PROPERTIES IMPORTED_LOCATION "${IMPORTED_TOOL}")
else ()
  add_executable(rex::rexglue ALIAS tool)
endif ()

rexglue_add_codegen(
  demo_codegen
  MANIFEST "${MANIFEST}"
  OUTPUT_DIR "${CMAKE_CURRENT_BINARY_DIR}/work/generated"
  WORKING_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/work"
  TOOL $<TARGET_FILE:rex::rexglue>
)

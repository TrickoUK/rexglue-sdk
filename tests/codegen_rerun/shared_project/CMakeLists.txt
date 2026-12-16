cmake_minimum_required(VERSION 3.25)
project(codegen_shared NONE)

include(${REXGLUE_ROOT}/cmake/rexglue_codegen.cmake)

rexglue_add_codegen(
  demo_codegen
  MANIFEST "${PROJECT_FOLDER}/demo_manifest.toml"
  OUTPUT_DIR "${PROJECT_FOLDER}/generated"
  WORKING_DIRECTORY "${PROJECT_FOLDER}"
  TOOL "${TOOL}"
  MAX_FILE_SIZE ${MAX_FILE_SIZE}
)

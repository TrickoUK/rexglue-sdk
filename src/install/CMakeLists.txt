# First-run install: finding, checking and unpacking the player's copy of a title.

add_library(rexinstall-objects OBJECT install.cpp zip_reader.cpp)
set_target_properties(
  rexinstall-objects
  PROPERTIES CXX_VISIBILITY_PRESET hidden
             VISIBILITY_INLINES_HIDDEN ON
             POSITION_INDEPENDENT_CODE ON
)
target_include_directories(
  rexinstall-objects PRIVATE ${REXGLUE_ROOT}/src ${REXGLUE_ROOT}/thirdparty
                             ${REXGLUE_ROOT}/thirdparty/excrypt/src
)
target_link_libraries(rexinstall-objects PUBLIC rexbase ZLIB::ZLIB PRIVATE excrypt)

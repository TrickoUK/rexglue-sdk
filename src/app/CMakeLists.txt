add_library(
  rexapp-objects OBJECT app.cpp boot_screens.cpp command_line.cpp game_files_check.cpp install_run.cpp
                        launch_menu_dialog.cpp launch_menu_run.cpp lifecycle.cpp save_sets_page.cpp title_app.cpp
                        title_update.cpp xex_header.cpp
)
add_library(
  rexapp SHARED $<TARGET_OBJECTS:rexapp-objects> $<TARGET_OBJECTS:rexinstall-objects>
                $<TARGET_OBJECTS:rexsaves-objects>
)
add_library(rex::app ALIAS rexapp)
rex_target_headers(rexapp DIRS app install)
rexglue_link_host_allocator(rexapp)
set_target_properties(rexapp PROPERTIES EXPORT_NAME app)
foreach (app_target rexapp-objects rexapp)
  set_target_properties(
    ${app_target}
    PROPERTIES CXX_VISIBILITY_PRESET hidden
               VISIBILITY_INLINES_HIDDEN ON
               POSITION_INDEPENDENT_CODE ON
  )
  target_compile_definitions(${app_target} PRIVATE REX_BUILDING_APP)
  target_include_directories(${app_target} PRIVATE ${REXGLUE_ROOT}/src ${REXGLUE_ROOT}/thirdparty)
endforeach ()
rex_target_pch(rexapp-objects)
target_link_libraries(rexapp-objects PUBLIC rexbase rexkernel-objects PRIVATE tomlplusplus)
target_link_libraries(rexapp PUBLIC rexbase rexkernel PRIVATE ZLIB::ZLIB excrypt)
rexglue_add_version_resource(rexapp DESCRIPTION "ReXGlue app")

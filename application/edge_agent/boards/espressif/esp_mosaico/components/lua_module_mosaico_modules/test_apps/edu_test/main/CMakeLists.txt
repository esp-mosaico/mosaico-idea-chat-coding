# Wrap the shipped sources as lexical functions, so the test can substitute the slot manager
# without enabling loadfile, changing Lua's sandbox or maintaining copies of the Apps.
set(board "${CMAKE_CURRENT_LIST_DIR}/../../../../..")
set(lab "${CMAKE_CURRENT_LIST_DIR}/../../../lib/mosaico_lab.lua")
set(art "${CMAKE_CURRENT_LIST_DIR}/../../../lib/mosaico_christmas.lua")
set(font "${board}/../../../fatfs_image/system/fonts/NotoSansSC-Regular-sub.ttf")
set(harness "${CMAKE_CURRENT_BINARY_DIR}/education.lua")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${lab}" "lua/fixture.lua" "lua/checks.lua")
file(READ "${lab}" lib_source)
file(READ "${CMAKE_CURRENT_LIST_DIR}/lua/fixture.lua" fixture)
file(READ "${CMAKE_CURRENT_LIST_DIR}/lua/checks.lua" checks)
set(source "${fixture}\nlocal function library()\n${lib_source}\nend\nmock.mosaico_lab=library()\n")
foreach(name hub keypad knob light_1 light_2 power ir_env touch motion drive nfc)
    set(entry "${board}/fatfs_image/apps/edu_${name}/scripts/main.lua")
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${entry}")
    file(READ "${entry}" script)
    string(APPEND source "apps.edu_${name}=function()\n${script}\nend\n")
endforeach()
file(WRITE "${harness}" "${source}\n${checks}\n")
idf_component_register(SRCS "test_education.c" EMBED_TXTFILES "${harness}" "${art}" EMBED_FILES "${font}"
    PRIV_REQUIRES claw_test_lua claw_test_runner claw_utils display_service lua_module_display lua_module_lvgl lua_module_image unity
    WHOLE_ARCHIVE)

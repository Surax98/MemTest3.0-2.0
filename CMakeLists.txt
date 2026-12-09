cmake_minimum_required(VERSION 3.16)
project(memtest VERSION 1.0.4 DESCRIPTION "MemTest1.0+4.0: RAM stability tester for Linux" LANGUAGES C CXX)

if(NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE Release)
endif()
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
set(CMAKE_CXX_STANDARD 17)

option(MEMTEST_BUILD_GUI "Build the Qt6 GUI (memtest-gui)" ON)
set(MEMTEST_CONFIG_DIR "${CMAKE_SOURCE_DIR}/configs" CACHE STRING "Where memtest-gui looks for configs; relative = next to the binary (release tarballs)")
include(GNUInstallDirs)

find_package(Threads REQUIRED)
set(MEMTEST_WARNINGS -Wall -Wextra -msse2)

# ---- memtest: the command-line tester
add_executable(memtest src/memtest.c src/kernels.c)
target_compile_options(memtest PRIVATE ${MEMTEST_WARNINGS})
target_link_libraries(memtest PRIVATE Threads::Threads)
install(TARGETS memtest)
install(DIRECTORY configs/ DESTINATION ${CMAKE_INSTALL_DATADIR}/memtest/configs)

# Lets memtest lock memory without root (the GUI needs it). Redo after every rebuild of memtest.
add_custom_target(cap COMMAND sudo setcap cap_ipc_lock+ep $<TARGET_FILE:memtest> DEPENDS memtest
                  COMMENT "Allowing memtest to lock memory without root")

# ---- memtest-gui: Qt6 front end, runs memtest from the same build directory
if(MEMTEST_BUILD_GUI)
    find_package(Qt6 COMPONENTS Widgets Svg)
    if(Qt6_FOUND)
        qt_add_executable(memtest-gui gui/main.cpp)
        target_link_libraries(memtest-gui PRIVATE Qt6::Widgets Qt6::Svg)
        target_compile_definitions(memtest-gui PRIVATE MEMTEST_CONFIG_DIR="${MEMTEST_CONFIG_DIR}")
        file(GLOB MEMTEST_RES RELATIVE ${CMAKE_SOURCE_DIR} CONFIGURE_DEPENDS
             gui/resources/theme.qss gui/resources/icons/*.svg gui/resources/fonts/*.ttf)
        qt_add_resources(memtest-gui ui PREFIX / BASE gui/resources FILES ${MEMTEST_RES})
        add_dependencies(memtest-gui memtest)
        # Desktop entry + launcher icon (the chip icon in the accent colour)
        file(READ gui/resources/icons/chip.svg MEMTEST_ICON)
        string(REPLACE "currentColor" "#5B8CFF" MEMTEST_ICON "${MEMTEST_ICON}")
        file(WRITE ${CMAKE_BINARY_DIR}/memtest.svg "${MEMTEST_ICON}")
        install(TARGETS memtest-gui)
        install(FILES gui/memtest-gui.desktop DESTINATION ${CMAKE_INSTALL_DATADIR}/applications)
        install(FILES ${CMAKE_BINARY_DIR}/memtest.svg DESTINATION ${CMAKE_INSTALL_DATADIR}/icons/hicolor/scalable/apps)
    else()
        message(WARNING "Qt6 Widgets/Svg not found: building memtest only")
    endif()
endif()

# ---- tests (ctest)
enable_testing()
add_executable(sched_test tests/sched_test.c src/kernels.c)
target_include_directories(sched_test PRIVATE src)
target_compile_options(sched_test PRIVATE ${MEMTEST_WARNINGS} -Wno-unused-function -Wno-unused-variable -UNDEBUG)
target_link_libraries(sched_test PRIVATE Threads::Threads)
add_test(NAME sched_test COMMAND sched_test "${CMAKE_SOURCE_DIR}/configs/Absolut @ anta777.cfg")
add_test(NAME cli_bad_cycles COMMAND memtest "${CMAKE_SOURCE_DIR}/configs/Absolut @ anta777.cfg" --cycles abc --list)
add_test(NAME cli_pages_needs_linux COMMAND memtest "${CMAKE_SOURCE_DIR}/configs/Absolut @ anta777.cfg" --pages 4k --list)
set_tests_properties(cli_bad_cycles cli_pages_needs_linux PROPERTIES WILL_FAIL TRUE)

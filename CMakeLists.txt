cmake_minimum_required(VERSION 3.25)
# The VERSION file is the only place where the version is set.
file(STRINGS VERSION GM_VERSION LIMIT_COUNT 1)
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS VERSION)
project(GameMonitor VERSION ${GM_VERSION} LANGUAGES CXX RC)
configure_file(src/version.h.in generated/version.h @ONLY)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
# Static runtime: the exe files need nothing else installed.
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
add_compile_definitions(UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN _WIN32_WINNT=0x0A00)
add_compile_options("$<$<COMPILE_LANGUAGE:CXX>:/W4;/WX;/utf-8;/permissive-;/guard:cf;/Zi;/MP>")
add_link_options(/DEBUG /OPT:REF /OPT:ICF /guard:cf)

add_library(common STATIC src/common/common.cpp)
target_include_directories(common PUBLIC ${CMAKE_BINARY_DIR}/generated)
target_link_libraries(common PUBLIC dbghelp user32 gdi32 shell32 advapi32)

add_library(logic STATIC src/monitor/detector.cpp src/monitor/analyzer.cpp)
target_link_libraries(logic PUBLIC common)

add_executable(GameMonitor WIN32 src/monitor/main.cpp src/monitor/monitor.cpp src/monitor/names.cpp
               src/monitor/trace_session.cpp src/monitor/monitor.rc src/app.manifest)
target_link_libraries(GameMonitor PRIVATE logic psapi version)

add_executable(GameMonitorUI WIN32 src/ui/main.cpp src/ui/ui.rc src/app.manifest)
target_link_libraries(GameMonitorUI PRIVATE common comctl32)

# One file with both programs inside, for installing without the source code.
add_executable(GameMonitorSetup WIN32 src/setup/main.cpp src/setup/setup.rc src/app.manifest)
target_include_directories(GameMonitorSetup PRIVATE ${CMAKE_BINARY_DIR}/$<CONFIG>)
target_link_libraries(GameMonitorSetup PRIVATE common comctl32 ole32 version)
add_dependencies(GameMonitorSetup GameMonitor GameMonitorUI)
set_target_properties(GameMonitorSetup PROPERTIES OUTPUT_NAME GameMonitorSetup-${PROJECT_VERSION}
                                                  RUNTIME_OUTPUT_DIRECTORY ${CMAKE_SOURCE_DIR}/dist/$<0:>
                                                  PDB_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/$<CONFIG>)

add_executable(UnitTests tests/unit_tests.cpp)
target_link_libraries(UnitTests PRIVATE logic)

# A fake game that stutters on purpose, and a fake program that steals its CPU core.
add_executable(StutterTest WIN32 tests/stutter_test.cpp src/app.manifest)
target_link_libraries(StutterTest PRIVATE common d3d11 dxgi winmm)
add_executable(FakeBackgroundApp WIN32 tests/fake_background_app.cpp)

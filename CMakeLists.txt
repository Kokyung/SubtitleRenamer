cmake_minimum_required(VERSION 3.20)
project(SubtitleRenamer LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
# 런타임을 정적으로 링크해 exe 하나만으로 실행되게 한다.
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")

add_library(core STATIC src/core.cpp src/core.h src/sync.cpp src/sync.h)
target_include_directories(core PUBLIC src)
target_compile_definitions(core PUBLIC UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN)
target_compile_options(core PUBLIC /utf-8 /W4 /permissive-)
target_link_libraries(core PUBLIC normaliz)

add_executable(SubtitleRenamer WIN32 src/main.cpp src/app.rc src/app.manifest)
target_link_libraries(SubtitleRenamer PRIVATE core comctl32 uxtheme shell32 ole32)

enable_testing()
add_executable(core_tests tests/core_tests.cpp)
target_link_libraries(core_tests PRIVATE core)
add_test(NAME core_tests COMMAND core_tests)

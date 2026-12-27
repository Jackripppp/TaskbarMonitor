cmake_minimum_required(VERSION 3.20)
project(TaskbarMonitor LANGUAGES CXX)

if(NOT WIN32)
    message(FATAL_ERROR "TaskbarMonitor currently supports Windows only.")
endif()

add_executable(TaskbarMonitor WIN32 src/main.cpp)
target_compile_features(TaskbarMonitor PRIVATE cxx_std_17)
target_compile_definitions(TaskbarMonitor PRIVATE UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN)
target_link_libraries(TaskbarMonitor PRIVATE pdh user32 gdi32)

if(MSVC)
    target_compile_options(TaskbarMonitor PRIVATE /W4 /permissive-)
endif()

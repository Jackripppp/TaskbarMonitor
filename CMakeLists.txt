cmake_minimum_required(VERSION 3.20)
project(TaskbarMonitor LANGUAGES CXX)
if(NOT WIN32)
    message(FATAL_ERROR "TaskbarMonitor Windows 11 edition supports Windows only.")
endif()

if(NOT DEFINED DESKBAND11LIB_DIR)
    message(FATAL_ERROR "Set DESKBAND11LIB_DIR to the Deskband11Lib checkout.")
endif()

add_executable(TaskbarMonitor WIN32 src/main.cpp)
target_compile_features(TaskbarMonitor PRIVATE cxx_std_17)
target_compile_definitions(TaskbarMonitor PRIVATE UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN)
target_include_directories(TaskbarMonitor PRIVATE
    "${DESKBAND11LIB_DIR}/Deskband11Lib.Native/include"
)
target_link_libraries(TaskbarMonitor PRIVATE pdh user32 gdi32 gdiplus comctl32 comdlg32 advapi32)
file(COPY "${CMAKE_CURRENT_SOURCE_DIR}/assets" DESTINATION "${CMAKE_CURRENT_BINARY_DIR}/Release")
configure_file(
    "${DESKBAND11LIB_DIR}/publish/deskband11lib.dll"
    "${CMAKE_CURRENT_BINARY_DIR}/Release/deskband11lib.dll"
    COPYONLY
)
if(MSVC)
    target_compile_options(TaskbarMonitor PRIVATE /W4 /permissive-)
endif()

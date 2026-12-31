cmake_minimum_required(VERSION 3.24)
project(SpaceSprint VERSION 0.4.15 LANGUAGES CXX)
if(NOT WIN32)
    message(FATAL_ERROR "SpaceSprint requires the Windows SDK")
endif()
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
add_library(spacesprint_scan STATIC
    src/scan.cpp
    src/directory.cpp
    src/refresh.cpp
    src/volume.cpp
    src/volume_layout.cpp
)
target_include_directories(spacesprint_scan PUBLIC include)
target_compile_features(spacesprint_scan PUBLIC cxx_std_20)
add_library(spacesprint_cleanup STATIC src/cleanup.cpp src/recycle_shell.cpp)
target_link_libraries(spacesprint_cleanup PUBLIC spacesprint_scan PRIVATE shell32 ole32 uuid)
add_executable(spacesprint src/main.cpp)
target_link_libraries(spacesprint PRIVATE spacesprint_scan Psapi)
add_executable(SpaceSprintUI WIN32
    src/ui/window.cpp
    src/ui/commands.cpp
    src/ui/clipboard.cpp
    src/ui/dashboard.cpp
    src/ui/treemap.cpp
    src/ui/map_interaction.cpp
    src/ui/canvas.cpp
    src/ui/scan_session.cpp
    src/ui/folder_watch.cpp
    src/ui/folder_picker.cpp
    src/ui/live_updates.cpp
    src/ui/cleanup_actions.cpp
    src/ui/cleanup_panel.cpp
    src/ui/view_model.cpp
    src/ui/selection.cpp
    src/ui/app.rc
)
target_include_directories(SpaceSprintUI PRIVATE src/ui)
target_link_libraries(SpaceSprintUI PRIVATE spacesprint_scan spacesprint_cleanup d2d1 dwrite dwmapi comctl32 shell32 ole32 uuid)
set_property(DIRECTORY PROPERTY VS_STARTUP_PROJECT SpaceSprintUI)
target_compile_definitions(spacesprint PRIVATE SPACESPRINT_VERSION="${PROJECT_VERSION}")
target_compile_definitions(SpaceSprintUI PRIVATE
    SPACESPRINT_VERSION="${PROJECT_VERSION}"
    SPACESPRINT_MAJOR=${PROJECT_VERSION_MAJOR}
    SPACESPRINT_MINOR=${PROJECT_VERSION_MINOR}
    SPACESPRINT_PATCH=${PROJECT_VERSION_PATCH}
)
foreach(target spacesprint_scan spacesprint_cleanup spacesprint SpaceSprintUI)
    target_compile_definitions(${target} PRIVATE UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN _WIN32_WINNT=0x0A00)
    if(MSVC)
        target_compile_options(${target} PRIVATE /W4 /permissive- /utf-8 /Zc:__cplusplus)
    endif()
endforeach()

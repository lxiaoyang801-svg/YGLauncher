cmake_minimum_required(VERSION 3.12)
project(YGLauncher VERSION 1.0.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# 统一输出到 bin/ 目录，方便主程序与 plugins/ 目录协同调试
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
set(CMAKE_LIBRARY_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
set(CMAKE_ARCHIVE_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/lib")

foreach(OUTPUTCONFIG ${CMAKE_CONFIGURATION_TYPES})
    string(TOUPPER ${OUTPUTCONFIG} OUTPUTCONFIG_UPPER)
    set(CMAKE_RUNTIME_OUTPUT_DIRECTORY_${OUTPUTCONFIG_UPPER} "${CMAKE_BINARY_DIR}/bin/${OUTPUTCONFIG}")
    set(CMAKE_LIBRARY_OUTPUT_DIRECTORY_${OUTPUTCONFIG_UPPER} "${CMAKE_BINARY_DIR}/bin/${OUTPUTCONFIG}")
    set(CMAKE_ARCHIVE_OUTPUT_DIRECTORY_${OUTPUTCONFIG_UPPER} "${CMAKE_BINARY_DIR}/lib/${OUTPUTCONFIG}")
endforeach()

if(MSVC)
    add_compile_options(/utf-8 /W3 /MP /EHsc)
    add_compile_definitions(UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN _CRT_SECURE_NO_WARNINGS)
endif()

# 主程序目标（单文件 YGLauncher.exe，内部通过 --plugin-host 自拉起隔离沙箱）
add_executable(YGLauncher WIN32
    src/main.cpp
    src/core/ConfigStore.cpp
    src/core/IconCache.cpp
    src/core/ShellHelper.cpp
    src/core/TrayIcon.cpp
    src/plugin/PluginManager.cpp
    src/plugin/PluginHostRunner.cpp
    src/ui/D2DRenderer.cpp
    src/ui/Dialogs.cpp
    src/ui/SettingsWindow.cpp
    src/ui/MainWindow.cpp
    resources/app.rc
    resources/app.manifest
)

target_include_directories(YGLauncher PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/include"
    "${CMAKE_CURRENT_SOURCE_DIR}/src"
)

target_link_libraries(YGLauncher PRIVATE
    d2d1
    dwrite
    windowscodecs
    dwmapi
    shell32
    ole32
    oleaut32
    uuid
    comctl32
    comdlg32
    shlwapi
    psapi
    winhttp
    gdi32
    user32
    advapi32
    uxtheme
)

if(MSVC)
    set_target_properties(YGLauncher PROPERTIES
        LINK_FLAGS "/MANIFEST"
    )
endif()

# 内置剪贴板历史 DLL 插件
add_subdirectory(plugins/clipboard_history)

# 内置文件快搜 DLL 插件（NTFS MFT / 目录缓存双引擎）
add_subdirectory(plugins/file_quick_search)

# 内置一键桌面整理 DLL 插件（同盘收纳箱 + 坐标还原 + bakdesk 归档）
add_subdirectory(plugins/desktop_tidy)

# 故障隔离压测插件（默认关闭，需要压测时传入 -DYG_BUILD_FAULT_TEST=ON）
option(YG_BUILD_FAULT_TEST "Build fault isolation test plugin" OFF)
if(YG_BUILD_FAULT_TEST)
    add_subdirectory(plugins/fault_test)
endif()

cmake_minimum_required(VERSION 3.12)

add_library(FileQuickSearch SHARED
    FileIndexEngine.cpp
    ContentSearchEngine.cpp
    FileQuickSearchPlugin.cpp
)

target_include_directories(FileQuickSearch PRIVATE
    "${CMAKE_SOURCE_DIR}/include"
    "${CMAKE_SOURCE_DIR}/src"
)

target_link_libraries(FileQuickSearch PRIVATE
    d2d1
    dwrite
    windowscodecs
    dwmapi
    shell32
    ole32
    oleaut32
    uuid
    user32
    gdi32
    advapi32
    psapi
)

set_target_properties(FileQuickSearch PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin/plugins"
    LIBRARY_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin/plugins"
)

foreach(OUTPUTCONFIG ${CMAKE_CONFIGURATION_TYPES})
    string(TOUPPER ${OUTPUTCONFIG} OUTPUTCONFIG_UPPER)
    set_target_properties(FileQuickSearch PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY_${OUTPUTCONFIG_UPPER} "${CMAKE_BINARY_DIR}/bin/${OUTPUTCONFIG}/plugins"
        LIBRARY_OUTPUT_DIRECTORY_${OUTPUTCONFIG_UPPER} "${CMAKE_BINARY_DIR}/bin/${OUTPUTCONFIG}/plugins"
    )
endforeach()

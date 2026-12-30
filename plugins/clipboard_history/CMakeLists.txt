add_library(ClipboardHistory SHARED
    ClipboardHistoryPlugin.cpp
)

target_include_directories(ClipboardHistory PRIVATE
    "${CMAKE_SOURCE_DIR}/include"
)

target_link_libraries(ClipboardHistory PRIVATE
    d2d1
    dwrite
    windowscodecs
    dwmapi
    shell32
    ole32
    psapi
    user32
    gdi32
)

# 输出到主程序同级 plugins/ 目录，主程序启动即自动加载
set_target_properties(ClipboardHistory PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin/plugins"
    LIBRARY_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin/plugins"
)

foreach(OUTPUTCONFIG ${CMAKE_CONFIGURATION_TYPES})
    string(TOUPPER ${OUTPUTCONFIG} OUTPUTCONFIG_UPPER)
    set_target_properties(ClipboardHistory PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY_${OUTPUTCONFIG_UPPER} "${CMAKE_BINARY_DIR}/bin/${OUTPUTCONFIG}/plugins"
        LIBRARY_OUTPUT_DIRECTORY_${OUTPUTCONFIG_UPPER} "${CMAKE_BINARY_DIR}/bin/${OUTPUTCONFIG}/plugins"
    )
endforeach()

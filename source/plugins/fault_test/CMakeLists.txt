add_library(FaultTestPlugin SHARED
    FaultTestPlugin.cpp
)

target_include_directories(FaultTestPlugin PRIVATE
    "${CMAKE_SOURCE_DIR}/include"
)

target_link_libraries(FaultTestPlugin PRIVATE
    user32
)

# 输出到主程序同级 plugins/ 目录，方便实测沙箱隔离与异常自动禁用
set_target_properties(FaultTestPlugin PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin/plugins"
    LIBRARY_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin/plugins"
)

foreach(OUTPUTCONFIG ${CMAKE_CONFIGURATION_TYPES})
    string(TOUPPER ${OUTPUTCONFIG} OUTPUTCONFIG_UPPER)
    set_target_properties(FaultTestPlugin PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY_${OUTPUTCONFIG_UPPER} "${CMAKE_BINARY_DIR}/bin/${OUTPUTCONFIG}/plugins"
        LIBRARY_OUTPUT_DIRECTORY_${OUTPUTCONFIG_UPPER} "${CMAKE_BINARY_DIR}/bin/${OUTPUTCONFIG}/plugins"
    )
endforeach()

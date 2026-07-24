cmake_minimum_required(VERSION 3.20)

project(TrafficMonitorWebDavBackup VERSION 1.0.0 LANGUAGES CXX)

add_library(TrafficMonitorWebDavBackup SHARED
    src/WebDavBackupPlugin.cpp
)

target_compile_features(TrafficMonitorWebDavBackup PRIVATE cxx_std_17)
target_compile_definitions(TrafficMonitorWebDavBackup PRIVATE UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN TM_WEBDAV_BACKUP_VERSION=L"${PROJECT_VERSION}")
target_compile_options(TrafficMonitorWebDavBackup PRIVATE $<$<CXX_COMPILER_ID:MSVC>:/utf-8>)
target_include_directories(TrafficMonitorWebDavBackup PRIVATE src)
target_link_libraries(TrafficMonitorWebDavBackup PRIVATE winhttp ole32 oleaut32 shell32 shlwapi comctl32)

set_target_properties(TrafficMonitorWebDavBackup PROPERTIES
    OUTPUT_NAME "TrafficMonitorWebDavBackup"
)

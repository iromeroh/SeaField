cmake_minimum_required(VERSION 3.21)

project(SeaField LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# CommonLibSF and the SFSE headers are shared with RadioSFSEPlugin (same as ScreenSFSEPlugin).
set(COMMONLIB_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/../RadioSFSEPlugin/external/commonlibsf")

set(COMMONLIB_SHARED_SOURCES
    ${COMMONLIB_ROOT}/lib/commonlib-shared/src/REL/IDDB.cpp
    ${COMMONLIB_ROOT}/lib/commonlib-shared/src/REL/Offset2ID.cpp
    ${COMMONLIB_ROOT}/lib/commonlib-shared/src/REL/Utility.cpp
    ${COMMONLIB_ROOT}/lib/commonlib-shared/src/REL/Version.cpp
    ${COMMONLIB_ROOT}/lib/commonlib-shared/src/REX/FModule.cpp
    ${COMMONLIB_ROOT}/lib/commonlib-shared/src/REX/REX.cpp
    ${COMMONLIB_ROOT}/lib/commonlib-shared/src/REX/W32.cpp
)

set(COMMONLIB_RE_SOURCES
    ${COMMONLIB_ROOT}/src/RE/A/Array.cpp
    ${COMMONLIB_ROOT}/src/RE/B/BSLock.cpp
    ${COMMONLIB_ROOT}/src/RE/O/Object.cpp
    ${COMMONLIB_ROOT}/src/RE/T/TypeInfo.cpp
    ${COMMONLIB_ROOT}/src/RE/V/Variable.cpp
)

set(PLUGIN_SOURCES
    src/camera_hook.cpp
    src/commonlib_rex_log.cpp
    src/benthos.cpp
    src/bubbles.cpp
    src/drifters.cpp
    src/dry_volumes.cpp
    src/fauna.cpp
    src/planet_life.cpp
    src/logger.cpp
    src/papyrus_bridge.cpp
    src/plugin.cpp
    src/swim_hook.cpp
    src/render_fx.cpp
    src/render_probe.cpp
    src/underwater_fx.cpp
)

add_library(SeaField SHARED
    ${PLUGIN_SOURCES}
    ${COMMONLIB_SHARED_SOURCES}
    ${COMMONLIB_RE_SOURCES}
)

target_include_directories(SeaField PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/src"
    "${CMAKE_CURRENT_SOURCE_DIR}/../RadioSFSEPlugin/external/sfse"
    "${COMMONLIB_ROOT}/include"
    "${COMMONLIB_ROOT}/lib/commonlib-shared/include"
)

target_compile_definitions(SeaField PRIVATE
    WIN32_LEAN_AND_MEAN
    NOMINMAX
    _CRT_SECURE_NO_WARNINGS
)

target_link_libraries(SeaField PRIVATE
    advapi32
    bcrypt
    d3d11
    d3d12
    d3dcompiler
    dbghelp
    dxguid
    dxgi
    ole32
    shell32
    user32
    version
    ws2_32
)

if(MSVC)
    target_compile_options(SeaField PRIVATE
        /bigobj
        /permissive-
        /FI"SFSE/Impl/PCH.h"
    )
    target_link_options(SeaField PRIVATE
        "/DEF:${CMAKE_CURRENT_SOURCE_DIR}/exports.def"
    )
endif()

set_target_properties(SeaField PROPERTIES
    OUTPUT_NAME "SeaField"
)

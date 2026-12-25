cmake_minimum_required(VERSION 3.21)

# CHIMGore.dll for CHIM. Same plugin name as the CHIM (Legacy) build in ../../SkyrimPlugin, so only one of the
# two can be installed. It talks to CHIM only through CHIM_API (chim.dll), never over its own HTTP connection.
project(CHIMGore VERSION 0.3.4 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_INTERPROCEDURAL_OPTIMIZATION ON)

# CHIM_API.h is part of CHIM (GPL-3.0) and is not kept in this repository. Point CHIM_API_DIR at a folder that
# holds it (the CHIM mod ships it in Source/CHIM), or let the configure step download the pinned copy below.
set(CHIM_API_DIR "" CACHE PATH "Folder with CHIM_API.h")
set(CHIM_API_COMMIT "1e383fb08b04a4d407d379f0a9a3d286f72ba746")
set(CHIM_API_SHA256 "f93926d4c9bd8ecda1591980bc4e6b143245a51a2ed296a4ab3d6ef56aa92c49")
if (NOT CHIM_API_DIR)
    set(CHIM_API_DIR "${CMAKE_BINARY_DIR}/chim_api")
    if (NOT EXISTS "${CHIM_API_DIR}/CHIM_API.h")
        file(DOWNLOAD
            "https://raw.githubusercontent.com/Dwemer-Dynamics/CHIM/${CHIM_API_COMMIT}/client/docs/plugins/CHIM_API.h"
            "${CHIM_API_DIR}/CHIM_API.h"
            EXPECTED_HASH SHA256=${CHIM_API_SHA256}
            STATUS chim_api_status)
        list(GET chim_api_status 0 chim_api_code)
        if (NOT chim_api_code EQUAL 0)
            message(FATAL_ERROR "Could not download CHIM_API.h (${chim_api_status}). Set CHIM_API_DIR.")
        endif ()
    endif ()
endif ()

find_package(CommonLibSSE CONFIG REQUIRED)

add_commonlibsse_plugin(${PROJECT_NAME}
    NAME "CHIMGore"
    AUTHOR "Marcius3d"
    USE_ADDRESS_LIBRARY
    SOURCES src/main.cpp
)

target_precompile_headers(${PROJECT_NAME} PRIVATE src/PCH.h)
target_include_directories(${PROJECT_NAME} PRIVATE "${CHIM_API_DIR}")

target_link_libraries(${PROJECT_NAME} PRIVATE version)

target_compile_definitions(${PROJECT_NAME}
    PRIVATE
        WIN32_LEAN_AND_MEAN
        NOMINMAX
)

if (MSVC)
    target_compile_options(${PROJECT_NAME} PRIVATE /W4 /permissive- /Zc:preprocessor /EHsc /bigobj /utf-8)
endif ()

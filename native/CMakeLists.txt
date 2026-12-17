cmake_minimum_required(VERSION 3.21)

# Follower Auto Equip's optional SKSE plugin (2.14, stage 1 of docs/ANALISE-DLL-HIBRIDO.md): the reads the mod does at
# load (every recipe, ingredient and spell tome of the load order, and the load order's signature) done in C++ and
# handed to Papyrus as arrays. Without the DLL (VR, an unsupported runtime, a player who leaves it out) the Papyrus
# reads run as before.
project(FollowerAutoEquip VERSION 1.0.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>DLL")

# CommonLibSSE-NG (alandtse fork), the same pinned checkout FollowerNameplates builds against (SE + AE in one DLL,
# no VR)
set(FAE_COMMONLIB_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../../FollowerNameplates/extern/CommonLibSSE-NG"
    CACHE PATH "CommonLibSSE-NG source checkout")
set(ENABLE_SKYRIM_SE ON CACHE BOOL "" FORCE)
set(ENABLE_SKYRIM_AE ON CACHE BOOL "" FORCE)
set(ENABLE_SKYRIM_VR OFF CACHE BOOL "" FORCE)
set(BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(SKSE_SUPPORT_PATCH_SAFETY OFF CACHE BOOL "" FORCE)
set(COMMONLIB_PREBUILT OFF CACHE BOOL "" FORCE)
set(COMMONLIB_ENABLE_IPO OFF CACHE BOOL "" FORCE)
# (2.18) the CommonLib commit this DLL is built and tested against, kept here: a different checkout stops the configure
# (configure with -DFAE_COMMONLIB_ANY=ON to build against it anyway; -DFAE_COMMONLIB_DIR=<path> for another checkout)
set(FAE_COMMONLIB_COMMIT "7c27a75da3eb0db080c1f1f63f6df1b7cd733c2a")
option(FAE_COMMONLIB_ANY "Build against a CommonLib checkout other than the pinned commit" OFF)
find_package(Git QUIET)
if(GIT_FOUND)
    execute_process(COMMAND "${GIT_EXECUTABLE}" -C "${FAE_COMMONLIB_DIR}" rev-parse --show-toplevel
        OUTPUT_VARIABLE FAE_COMMONLIB_TOP OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_QUIET)
    get_filename_component(FAE_COMMONLIB_REAL "${FAE_COMMONLIB_DIR}" REALPATH)
    get_filename_component(FAE_COMMONLIB_TOP "${FAE_COMMONLIB_TOP}" REALPATH)
    set(FAE_COMMONLIB_HEAD "")
    if(FAE_COMMONLIB_TOP STREQUAL FAE_COMMONLIB_REAL)  # its own checkout, not a copy inside another repository
        execute_process(COMMAND "${GIT_EXECUTABLE}" -C "${FAE_COMMONLIB_DIR}" rev-parse HEAD
            OUTPUT_VARIABLE FAE_COMMONLIB_HEAD OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_QUIET)
    endif()
    if(FAE_COMMONLIB_HEAD STREQUAL "")
        message(WARNING "CommonLibSSE-NG at ${FAE_COMMONLIB_DIR} is not a git checkout: the pinned ${FAE_COMMONLIB_COMMIT} isn't checked")
    elseif(NOT FAE_COMMONLIB_HEAD STREQUAL FAE_COMMONLIB_COMMIT AND NOT FAE_COMMONLIB_ANY)
        message(FATAL_ERROR "CommonLibSSE-NG at ${FAE_COMMONLIB_DIR} is '${FAE_COMMONLIB_HEAD}', not the pinned ${FAE_COMMONLIB_COMMIT}")
    endif()
endif()
add_subdirectory("${FAE_COMMONLIB_DIR}" CommonLibSSE EXCLUDE_FROM_ALL)
include("${FAE_COMMONLIB_DIR}/cmake/CommonLibSSE.cmake")

find_package(spdlog CONFIG REQUIRED)

add_commonlibsse_plugin(FollowerAutoEquip
    AUTHOR "SirTanejo"
    USE_ADDRESS_LIBRARY
    SOURCES
        src/main.cpp
        src/Reads.cpp
        src/Combat.cpp
        src/Loot.cpp
        src/Trade.cpp
        src/RealCast.cpp)

target_include_directories(FollowerAutoEquip PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(FollowerAutoEquip PRIVATE spdlog::spdlog)
target_precompile_headers(FollowerAutoEquip PRIVATE src/PCH.h)
target_compile_definitions(FollowerAutoEquip PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX)
target_compile_options(FollowerAutoEquip PRIVATE /W4 /permissive- /Zc:preprocessor /utf-8)
# (2.18) a .pdb beside the Release DLL, kept in releases\<version>\ to read crash logs (not shipped)
target_compile_options(FollowerAutoEquip PRIVATE $<$<CONFIG:Release>:/Zi>)
target_link_options(FollowerAutoEquip PRIVATE $<$<CONFIG:Release>:/DEBUG /OPT:REF /OPT:ICF>)

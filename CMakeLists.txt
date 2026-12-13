cmake_minimum_required(VERSION 3.24)

project(NakedNPCFix VERSION 1.2.8 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# Find and include CommonLibSSE
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreadedDLL")
set(NPCFIX_TOOLCHAIN "${CMAKE_CURRENT_SOURCE_DIR}/../_toolchain" CACHE PATH "Shared local dependencies")
set(COMMONLIB_SOURCE_ROOT "${NPCFIX_TOOLCHAIN}/CommonLibSSE-NG-v16.7.0" CACHE PATH "Pinned CommonLib source")
set(CMAKE_PREFIX_PATH "${NPCFIX_TOOLCHAIN}/vcpkg-installed/x64-windows-static-md" ${CMAKE_PREFIX_PATH})
set(COMMONLIB_PREBUILT OFF CACHE BOOL "Use reviewed source build" FORCE)
set(ENABLE_SKYRIM_SE ON CACHE BOOL "" FORCE)
set(ENABLE_SKYRIM_AE ON CACHE BOOL "" FORCE)
set(ENABLE_SKYRIM_VR ON CACHE BOOL "Preserve original VR build path" FORCE)
set(BUILD_TESTS OFF CACHE BOOL "CommonLib tests" FORCE)
set(COMMONLIB_ENABLE_IPO OFF CACHE BOOL "" FORCE)
set(FETCHCONTENT_SOURCE_DIR_HDE64 "${NPCFIX_TOOLCHAIN}/minhook-v1.3.4" CACHE PATH "Cached hde64 source")
set(CMAKE_CXX_FLAGS_RELEASE "/O2 /DNDEBUG /Z7 /Gy /Gw")
if(MSVC)
    # Map recorded metadata, never operational source/output paths.
    get_filename_component(_workspace "${CMAKE_CURRENT_SOURCE_DIR}/.." ABSOLUTE)
    file(REAL_PATH "${_workspace}" _workspace_real)
    file(REAL_PATH "${NPCFIX_TOOLCHAIN}" _toolchain_real)
    add_compile_options(/experimental:deterministic)
    set(_metadata_roots "${_workspace}" "${_workspace_real}" "${NPCFIX_TOOLCHAIN}" "${_toolchain_real}")
    list(REMOVE_DUPLICATES _metadata_roots)
    foreach(_root IN LISTS _metadata_roots)
        file(TO_NATIVE_PATH "${_root}" _root_native)
        add_compile_options("/pathmap:${_root}=>DoK<" "/pathmap:${_root_native}=>DoK<")
    endforeach()
    if(DEFINED ENV{USERPROFILE})
        add_compile_options("/pathmap:$ENV{USERPROFILE}=>DoK<")
    endif()
    add_link_options(/DEBUG:FULL "/PDBALTPATH:%_PDB%" /INCREMENTAL:NO /OPT:REF /OPT:ICF)
endif()

option(NPCFIX_PROBE_ONLY "Qualify compiler, ABI headers and linked dependencies first" OFF)
find_package(spdlog CONFIG REQUIRED)
find_package(directxtk CONFIG REQUIRED)
if(NPCFIX_PROBE_ONLY)
    add_library(NPCFixPrivacyProbe SHARED build-hooks/privacy-probe.cpp)
    target_include_directories(NPCFixPrivacyProbe PRIVATE "${COMMONLIB_SOURCE_ROOT}/include" "${COMMONLIB_SOURCE_ROOT}/extern/openvr/headers")
    target_compile_definitions(NPCFixPrivacyProbe PRIVATE ENABLE_SKYRIM_SE=1 ENABLE_SKYRIM_AE=1 ENABLE_SKYRIM_VR=1 HAS_SKYRIM_MULTI_TARGETING=1)
    target_compile_options(NPCFixPrivacyProbe PRIVATE /Zc:preprocessor)
    target_link_libraries(NPCFixPrivacyProbe PRIVATE spdlog::spdlog Microsoft::DirectXTK)
    return()
endif()
add_subdirectory("${COMMONLIB_SOURCE_ROOT}" "${CMAKE_BINARY_DIR}/commonlib" EXCLUDE_FROM_ALL)

add_executable(NPCFixPolicyTests tests/policy_tests.cpp)
target_include_directories(NPCFixPolicyTests PRIVATE src)
target_compile_definitions(NPCFixPolicyTests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
enable_testing()
add_test(NAME NPCFixPolicy COMMAND NPCFixPolicyTests)

add_library(${PROJECT_NAME} SHARED)

target_sources(${PROJECT_NAME} 
    PRIVATE 
        src/main.cpp
        src/VisibilityFixer.cpp
        src/Menu.cpp
        src/Settings.h
        src/PCH.h
        exports.def
)
target_include_directories(${PROJECT_NAME} PRIVATE "${NPCFIX_TOOLCHAIN}/SKSE-Menu-Framework-3-API")

target_link_libraries(${PROJECT_NAME} 
    PRIVATE 
        CommonLibSSE::CommonLibSSE
)

# SKSE Plugin information
target_compile_definitions(${PROJECT_NAME}
    PRIVATE
        NOMINMAX
        WIN32_LEAN_AND_MEAN
        PROJECT_NAME="${PROJECT_NAME}"
)

# Match the reviewed static dependency libraries' dynamic CRT selection.
set_target_properties(${PROJECT_NAME} PROPERTIES 
    MSVC_RUNTIME_LIBRARY "MultiThreadedDLL"
)

# PCH support
if(MSVC)
    target_compile_options(${PROJECT_NAME} PRIVATE /MP /Zm200)
endif()

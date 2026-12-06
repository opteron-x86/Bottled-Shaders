cmake_minimum_required(VERSION 3.25)

project(
    streamlod
    VERSION 1.0.0
    DESCRIPTION "Runtime GPU-driven streaming LOD core library and Community Shaders adapter"
    LANGUAGES CXX
)

# Determine whether this repo is the top-level project or consumed via FetchContent/add_subdirectory
if(CMAKE_PROJECT_NAME STREQUAL PROJECT_NAME)
    set(STREAMLOD_IS_TOP_LEVEL ON)
else()
    set(STREAMLOD_IS_TOP_LEVEL OFF)
endif()

option(STREAMLOD_BUILD_TESTS "Build native unit test suite" ${STREAMLOD_IS_TOP_LEVEL})
option(STREAMLOD_ENABLE_SANITIZERS "Enable ASan + UBSan on supported compilers" OFF)
option(STREAMLOD_WARNINGS_AS_ERRORS "Treat compiler warnings as errors" OFF)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

# ---------------------------------------------------------------------------
# Core Library (100% OS- and shader-fork-agnostic C++23; zero D3D11/SKSE/CS headers)
# ---------------------------------------------------------------------------
add_library(streamlod_core STATIC
    core/src/AdaptiveLodController.cpp
    core/src/BosSwapCatalog.cpp
    core/src/BsaArchive.cpp
    core/src/Decompress.cpp
    core/src/DiskCache.cpp
    core/src/FoliageAlpha.cpp
    core/src/GrassCacheReader.cpp
    core/src/ImpostorCacheFormat.cpp
    core/src/MeshOptimizerImpl.cpp
    core/src/MeshSimplifier.cpp
    core/src/NifLoader.cpp
    core/src/OctahedralMath.cpp
    core/src/PbrCatalog.cpp
    core/src/PluginScanner.cpp
    core/src/QualityPreset.cpp
    core/src/RuleCatalog.cpp
    core/src/SeasonSwapCatalog.cpp
    core/src/StaticObjectTypes.cpp
    core/src/TerrainBuilder.cpp
    core/src/TestSceneGenerator.cpp
    core/src/TreeMeshCacheFormat.cpp
    core/src/Types.cpp
    core/src/WorldIndex.cpp
)
add_library(streamlod::core ALIAS streamlod_core)

target_include_directories(streamlod_core
    PUBLIC
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/core/include>
        $<INSTALL_INTERFACE:include>
)

target_compile_features(streamlod_core PUBLIC cxx_std_23)

if(MSVC)
    target_compile_options(streamlod_core PRIVATE /W4 /permissive- /Zc:__cplusplus)
    if(STREAMLOD_WARNINGS_AS_ERRORS)
        target_compile_options(streamlod_core PRIVATE /WX)
    endif()
else()
    target_compile_options(streamlod_core PRIVATE
        -Wall
        -Wextra
        -Wpedantic
        -Wconversion
        -Wno-sign-conversion
    )
    if(STREAMLOD_WARNINGS_AS_ERRORS)
        target_compile_options(streamlod_core PRIVATE -Werror)
    endif()
    if(STREAMLOD_ENABLE_SANITIZERS)
        target_compile_options(streamlod_core PUBLIC -fsanitize=address,undefined -fno-omit-frame-pointer)
        target_link_options(streamlod_core PUBLIC -fsanitize=address,undefined)
    endif()
endif()

# Optional zlib discovery (used in M1a for compressed TES4 records & BSA archives)
find_package(ZLIB QUIET)
if(ZLIB_FOUND)
    target_link_libraries(streamlod_core PRIVATE ZLIB::ZLIB)
    target_compile_definitions(streamlod_core PRIVATE STREAMLOD_HAS_ZLIB=1)
endif()

# ---------------------------------------------------------------------------
# Unit Tests (native Linux / desktop)
# ---------------------------------------------------------------------------
if(STREAMLOD_BUILD_TESTS)
    include(CTest)
    enable_testing()

    find_package(GTest REQUIRED)

    add_executable(streamlod_tests
        tests/ActiveCellGridTests.cpp
        tests/BosSwapCatalogTests.cpp
        tests/BsaNifTests.cpp
        tests/DecompressTests.cpp
        tests/DiskCacheTests.cpp
        tests/DynamicLodM5Tests.cpp
        tests/FoliageAlphaTests.cpp
        tests/ImpostorCacheFormatTests.cpp
        tests/MeshSimplifierTests.cpp
        tests/Milestone6And7CoreTests.cpp
        tests/Milestone8CoreTests.cpp
        tests/OctahedralMathTests.cpp
        tests/PluginScannerTests.cpp
        tests/StaticScannerTests.cpp
        tests/TerrainWorldTests.cpp
        tests/TestSceneGeneratorTests.cpp
        tests/WorldIndexTests.cpp
    )

    target_link_libraries(streamlod_tests
        PRIVATE
            streamlod::core
            GTest::gtest
            GTest::gtest_main
    )

    if(NOT MSVC)
        target_compile_options(streamlod_tests PRIVATE -Wall -Wextra -Wpedantic)
    endif()

    include(GoogleTest)
    gtest_discover_tests(streamlod_tests)

    add_executable(streamlod_scan_cli tools/streamlod_scan_cli.cpp)
    target_link_libraries(streamlod_scan_cli PRIVATE streamlod::core)
    if(NOT MSVC)
        target_compile_options(streamlod_scan_cli PRIVATE -Wall -Wextra -Wpedantic)
    endif()
endif()

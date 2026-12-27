
CPMAddPackage(
    NAME FastSIMD
    GITHUB_REPOSITORY Auburn/FastSIMD
    GIT_TAG 7aff025bd5228f3bede0ba13608e8502b9340c7f
)

set(install_targets ${install_targets}
    FastNoise
    FastSIMD
    FastSIMD_FastNoise  
    PARENT_SCOPE)

install(
    DIRECTORY "${FastNoise2_SOURCE_DIR}/include/FastNoise"
    DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}"
    FILES_MATCHING PATTERN "*.h"
)
install(
    DIRECTORY "${FastSIMD_SOURCE_DIR}/include/FastSIMD/Utility"
    DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}/FastSIMD"
    FILES_MATCHING PATTERN "*.h"
)
install(
    FILES "${FastSIMD_SOURCE_DIR}/include/FastSIMD/DispatchClass.h"
    DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}/FastSIMD"
)
install(
    FILES "${CMAKE_CURRENT_BINARY_DIR}/fastsimd/FastSIMD_FastNoise/include/FastSIMD/FastSIMD_FastNoise_config.h"
    DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}/FastSIMD"
)


file(GLOB FastNoise_headers "../include/FastNoise/*.h")
file(GLOB_RECURSE FastNoise_generators "../include/FastNoise/Generators/*")
file(GLOB_RECURSE FastNoise_utility "../include/FastNoise/Utility/*")
file(GLOB_RECURSE FastNoise_source "../src/*.h" "../src/*.cpp" "../src/*.inl")

source_group("FastNoise" FILES ${FastNoise_headers})
source_group("FastNoise" FILES ${FastNoise_source})
source_group("FastNoise/Generators" FILES ${FastNoise_generators})
source_group("FastNoise/Utility" FILES ${FastNoise_utility})

add_library(FastNoise
    ${FastNoise_headers}
    ${FastNoise_source}
    ${FastNoise_generators}
    ${FastNoise_utility}
)

add_library(FastNoise2 ALIAS FastNoise)

target_include_directories(FastNoise PUBLIC 
    $<BUILD_INTERFACE:${FastNoise2_SOURCE_DIR}/include>
    $<INSTALL_INTERFACE:include>
)
   
target_compile_definitions(FastNoise PRIVATE FASTNOISE_EXPORT)
target_compile_definitions(FastNoise PUBLIC FASTNOISE2_VERSION="${FastNoise2_VERSION}")

set_target_properties(FastNoise PROPERTIES
    DEBUG_POSTFIX D
    COMPILE_PDB_NAME_DEBUG FastNoiseD)

if(NOT FASTNOISE2_STRICT_FP)
    set(FASTSIMD_RELAXED RELAXED)
endif()

# 32 bit code only has 8 vector registers. MSVC 19.5x spends half an hour or more on the AVX512 functions then, use AVX2 instead
if("${CMAKE_CXX_COMPILER_ID}" STREQUAL "MSVC" AND CMAKE_SIZEOF_VOID_P EQUAL 4)
    set(FASTNOISE_FEATURE_SETS FEATURE_SETS SSE2 SSE41 AVX2)
endif()

fastsimd_create_dispatch_library(FastSIMD_FastNoise ${FASTSIMD_RELAXED} SOURCES "FastNoise/FastSIMD_Build.inl" ${FASTNOISE_FEATURE_SETS})

target_include_directories(FastSIMD_FastNoise PRIVATE "../include/")

if(NOT BUILD_SHARED_LIBS)
    target_compile_definitions(FastNoise PUBLIC FASTNOISE_STATIC_LIB)
endif()

target_link_libraries(FastNoise PUBLIC FastSIMD FastSIMD_FastNoise)

if("${CMAKE_CXX_COMPILER_ID}" STREQUAL "MSVC")
    target_compile_options(FastSIMD_FastNoise PRIVATE /GL- /GS- /wd4251 /permissive-)
    
elseif("${CMAKE_CXX_COMPILER_ID}" STREQUAL "Clang" OR "${CMAKE_CXX_COMPILER_ID}" STREQUAL "GNU" OR "${CMAKE_CXX_COMPILER_ID}" STREQUAL "AppleClang")
    if(MSVC)
        target_compile_options(FastSIMD_FastNoise PRIVATE /GS-)
    else()
        target_compile_options(FastSIMD_FastNoise PRIVATE -fno-stack-protector -Wno-nan-infinity-disabled)
    endif()

    if(NOT "${CMAKE_CXX_COMPILER_ID}" STREQUAL "GNU")
        # Clang only aligns ymm/zmm spill slots in functions that realign the stack (see FN_ALIGN_STACK), unless the frame
        # pointer is reserved: keep frame pointers in the AVX sources, so functions with spills realign the stack and
        # cheap generators without spills don't pay for a realignment. GCC realigns when it needs to
        get_target_property(FastNoise_avx_sources FastSIMD_FastNoise SOURCES)
        list(FILTER FastNoise_avx_sources INCLUDE REGEX "_AVX(2|512)\\.cpp$")
        if(MSVC)
            set_property(SOURCE ${FastNoise_avx_sources} APPEND PROPERTY COMPILE_OPTIONS /clang:-fno-omit-frame-pointer)
        else()
            set_property(SOURCE ${FastNoise_avx_sources} APPEND PROPERTY COMPILE_OPTIONS -fno-omit-frame-pointer)
        endif()

        # LLVM bug: a __regcall (FS_VECTORCALL) sibling call can pass arguments in ymm/zmm8+ and still restore the callee
        # saved xmm8-15 before the jump, corrupting them. Tail calls don't gain anything measurable here. Also for clang-cl:
        # the static Gen functions return their result in registers, so a hidden return pointer no longer blocks such calls
        if(MSVC)
            target_compile_options(FastSIMD_FastNoise PRIVATE /clang:-fno-optimize-sibling-calls)
        else()
            target_compile_options(FastSIMD_FastNoise PRIVATE -fno-optimize-sibling-calls)
        endif()
    endif()
endif()

if(NOT FASTNOISE2_STRICT_FP)
    if(MSVC)
        target_compile_options(FastSIMD_FastNoise PRIVATE /fp:fast)
    else()
        target_compile_options(FastSIMD_FastNoise PRIVATE -ffast-math)   
    endif()
endif()

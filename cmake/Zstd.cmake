# zstd: Zstandard compression (BSD licence; zstd is dual BSD / GPLv2 and Engine uses it under BSD). EngineAssetPak format v2
# stores archive entries as independent 64 KiB zstd blocks where that saves at least 10% (M-14, decision C7). Pinned to
# release v1.5.7 by archive digest; keep both when updating.
include(FetchContent)

FetchContent_Declare(
    zstd
    URL https://github.com/facebook/zstd/releases/download/v1.5.7/zstd-1.5.7.tar.gz
    URL_HASH SHA256=eb33e51f49a15e023950cd7825ca74a4a2b43db8354825ac24fc1b7ee09e6fa3
    # Only the sources are needed: zstd's own CMake project (build/cmake) builds programs and shared libraries Engine does
    # not use. A SOURCE_SUBDIR without a CMakeLists.txt makes FetchContent_MakeAvailable download only.
    SOURCE_SUBDIR engine-sources-only
)

FetchContent_MakeAvailable(zstd)

# Single-threaded compressor and decompressor as a small C library. The x86-64 Huffman assembly is GCC/Clang syntax, so
# MSVC builds the C fallback (ZSTD_DISABLE_ASM).
enable_language(C)
file(GLOB engine_zstd_sources CONFIGURE_DEPENDS
    "${zstd_SOURCE_DIR}/lib/common/*.c"
    "${zstd_SOURCE_DIR}/lib/compress/*.c"
    "${zstd_SOURCE_DIR}/lib/decompress/*.c")
add_library(zstd STATIC ${engine_zstd_sources})
target_include_directories(zstd PUBLIC "${zstd_SOURCE_DIR}/lib")
target_compile_definitions(zstd PRIVATE ZSTD_DISABLE_ASM XXH_NAMESPACE=ZSTD_)

if(MSVC)
    # Third-party source: no warnings from it.
    target_compile_options(zstd PRIVATE /W0)
endif()

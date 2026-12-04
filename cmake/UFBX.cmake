# ufbx: single-file FBX loader (dual-licensed MIT or public domain), used by ModelImporter for .fbx sources (mesh loading
# P2b). Every other model format stays on Assimp. Pinned to release v0.23.1 by archive digest; keep both when updating.
include(FetchContent)

FetchContent_Declare(
    ufbx
    URL https://github.com/ufbx/ufbx/archive/refs/tags/v0.23.1.tar.gz
    URL_HASH SHA256=21edd1021dfb430e37aa6214c9b3bbaa5634b1859cbbef7231e738af4f19c956
)

FetchContent_MakeAvailable(ufbx)

# The release ships ufbx.c/ufbx.h without a CMake project; build it as a small C library.
enable_language(C)
add_library(ufbx STATIC "${ufbx_SOURCE_DIR}/ufbx.c")
target_include_directories(ufbx PUBLIC "${ufbx_SOURCE_DIR}")

if(MSVC)
    # Third-party source: no warnings from it.
    target_compile_options(ufbx PRIVATE /W0)
endif()

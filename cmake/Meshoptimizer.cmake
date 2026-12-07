# meshoptimizer: mesh optimization library (MIT), used by ModelImporter to reorder imported triangles and vertices for the
# GPU's vertex cache. Pinned to release v1.3 by archive digest; keep both when updating.
include(FetchContent)

FetchContent_Declare(
    meshoptimizer
    URL https://github.com/zeux/meshoptimizer/archive/refs/tags/v1.3.tar.gz
    URL_HASH SHA256=ca4f47d451201593904b9e3067fa54b65db94bc34ab5173864950862b748a145
    # Only the sources are needed. A SOURCE_SUBDIR without a CMakeLists.txt makes FetchContent_MakeAvailable download only.
    SOURCE_SUBDIR engine-sources-only
)

FetchContent_MakeAvailable(meshoptimizer)

file(GLOB engine_meshoptimizer_sources CONFIGURE_DEPENDS "${meshoptimizer_SOURCE_DIR}/src/*.cpp")
add_library(meshoptimizer STATIC ${engine_meshoptimizer_sources})
target_include_directories(meshoptimizer PUBLIC "${meshoptimizer_SOURCE_DIR}/src")

if(MSVC)
    # Third-party source: no warnings from it.
    target_compile_options(meshoptimizer PRIVATE /W0)
endif()

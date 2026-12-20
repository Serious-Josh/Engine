# Microsoft DirectStorage - the file-reading backend (src/Core/StreamingIO.h). Its runtime is loaded at run time from beside
# the executable, so an executable without the two DLLs still runs (StreamingIO then reads with ReadFile).
set(ENGINE_DIRECTSTORAGE_VERSION 1.4.0)

FetchContent_Declare(
    directstorage
    URL https://api.nuget.org/v3-flatcontainer/microsoft.direct3d.directstorage/${ENGINE_DIRECTSTORAGE_VERSION}/microsoft.direct3d.directstorage.${ENGINE_DIRECTSTORAGE_VERSION}.nupkg
    URL_HASH SHA256=0838e7f71b14acfbd1ac7ecc5e943f6c95e4f4e679e8a67f8ff6e7c102414321
    DOWNLOAD_NAME microsoft.direct3d.directstorage.${ENGINE_DIRECTSTORAGE_VERSION}.zip
)

FetchContent_MakeAvailable(directstorage)

set(ENGINE_DIRECTSTORAGE_INCLUDE_DIR "${directstorage_SOURCE_DIR}/native/include")
set(ENGINE_DIRECTSTORAGE_BIN_DIR "${directstorage_SOURCE_DIR}/native/bin/x64")

# Both files are in the package's distributable_files.txt; Build Game copies them into every packaged game.
function(engine_deploy_directstorage target)
    add_custom_command(TARGET ${target} POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different "${ENGINE_DIRECTSTORAGE_BIN_DIR}/dstorage.dll"
            "${ENGINE_DIRECTSTORAGE_BIN_DIR}/dstoragecore.dll" "$<TARGET_FILE_DIR:${target}>"
        COMMENT "Deploying DirectStorage ${ENGINE_DIRECTSTORAGE_VERSION} for ${target}"
        VERBATIM
    )
endfunction()

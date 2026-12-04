# NVIDIA Opacity Micromap SDK (github.com/NVIDIA-RTX/OMM, NVIDIA RTX SDKs licence), M5: the GPU baker with which the Editor
# and the cooker bake masked materials' opacity micromaps. Release 1.10.0 Windows binaries, pinned by archive digest; keep
# both when updating. Only the header is used at build time: omm-lib.dll is loaded at run time (OpacityMicromapBaker) and
# deployed next to the Editor only. Cooked games read baked .omm blobs and never load it. OMMs reach the GPU through NVAPI
# (the SM 6.6 route), so the baker is compiled only with NVAPI.
set(ENGINE_ENABLE_OMM "AUTO" CACHE STRING "NVIDIA OMM SDK (opacity micromap baker) build policy: AUTO, ON or OFF")
set_property(CACHE ENGINE_ENABLE_OMM PROPERTY STRINGS AUTO ON OFF)
string(TOUPPER "${ENGINE_ENABLE_OMM}" ENGINE_OMM_POLICY)

if(NOT ENGINE_OMM_POLICY MATCHES "^(AUTO|ON|OFF)$")
    message(FATAL_ERROR "ENGINE_ENABLE_OMM must be AUTO, ON or OFF")
endif()

set(ENGINE_OMM_ROOT "" CACHE PATH
    "An extracted NVIDIA OMM SDK 1.10.0 Windows release (include/omm.h, bin/omm-lib.dll); empty downloads it")
set(ENGINE_OMM_AVAILABLE OFF)

if(NOT ENGINE_OMM_POLICY STREQUAL "OFF" AND ENGINE_NVAPI_AVAILABLE)
    set(engine_omm_root "${ENGINE_OMM_ROOT}")

    if(NOT engine_omm_root)
        include(FetchContent)
        FetchContent_Declare(
            engine_omm_sdk
            URL https://github.com/NVIDIA-RTX/OMM/releases/download/1.10.0/Opacity.Micro-Map.SDK.Windows.zip
            URL_HASH SHA256=a31067ec9c0109b3b4d3c22bab9ec6adec7b3260285ed60e99f991c6c994db50
            # Prebuilt binaries only: there is no project to configure.
            SOURCE_SUBDIR engine-binaries-only
        )
        FetchContent_MakeAvailable(engine_omm_sdk)
        set(engine_omm_root "${engine_omm_sdk_SOURCE_DIR}")
    endif()

    set(ENGINE_OMM_INCLUDE_DIR "${engine_omm_root}/include")
    set(ENGINE_OMM_RUNTIME "${engine_omm_root}/bin/omm-lib.dll")

    if(EXISTS "${ENGINE_OMM_INCLUDE_DIR}/omm.h" AND EXISTS "${ENGINE_OMM_RUNTIME}")
        set(ENGINE_OMM_AVAILABLE ON)
        message(STATUS "Opacity micromap baker enabled (NVIDIA OMM SDK: ${engine_omm_root})")
    elseif(ENGINE_OMM_POLICY STREQUAL "ON")
        message(FATAL_ERROR "NVIDIA OMM SDK explicitly required, but include/omm.h or bin/omm-lib.dll is missing in "
            "${engine_omm_root}. Set ENGINE_OMM_ROOT or use AUTO/OFF.")
    else()
        message(STATUS "OMM AUTO: opacity micromap baker disabled; SDK files missing in ${engine_omm_root}")
    endif()
elseif(ENGINE_OMM_POLICY STREQUAL "ON")
    message(FATAL_ERROR "The NVIDIA OMM SDK needs NVAPI (ENGINE_ENABLE_NVAPI).")
endif()

# Compiles OpacityMicromapBaker against the SDK header when enabled.
function(engine_configure_omm target)
    if(NOT ENGINE_OMM_AVAILABLE)
        return()
    endif()

    target_compile_definitions(${target} PRIVATE ENGINE_HAS_OMM_SDK=1)
    target_include_directories(${target} PRIVATE "${ENGINE_OMM_INCLUDE_DIR}")
endfunction()

# Copies omm-lib.dll next to an executable that bakes (the Editor).
function(engine_deploy_omm target)
    if(NOT ENGINE_OMM_AVAILABLE)
        return()
    endif()

    add_custom_command(TARGET ${target} POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different "${ENGINE_OMM_RUNTIME}" "$<TARGET_FILE_DIR:${target}>"
        COMMENT "Deploying the NVIDIA OMM SDK baker for ${target}"
        VERBATIM
    )
endfunction()

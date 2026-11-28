cmake_minimum_required(VERSION 3.16...3.24)
project(neural_nr)

file(GLOB SRC "src/*.cpp")

include(${SDRPP_MODULE_CMAKE})

# M_PI & friends on MSVC, regardless of header inclusion order
target_compile_definitions(neural_nr PRIVATE _USE_MATH_DEFINES)

# Local headers (including the vendored ONNX Runtime C API headers) are
# included with quotes from next to main.cpp, so no extra include directories
# are needed (keeps the Android build robust).

# ONNX Runtime is not linked: it is dlopen()ed at runtime (see ort_runtime.h),
# so load failures are reported in the module UI. Only libdl is needed.
target_link_libraries(neural_nr PRIVATE ${CMAKE_DL_LIBS})

# ---------------------------------------------------------------------------
# Bundled ONNX Runtime for desktop Linux packages (.deb, AppImage).
#
# Android gets libonnxruntime.so from the onnxruntime-android AAR (Gradle).
# On desktop Linux the official build is taken from Microsoft's NuGet package
# (the only place it is published now), verified against the SHA-512 from the
# nuget.org catalog, and only the Linux library plus its license files are
# installed next to the plugins:
#   <prefix>/lib/sdrpp-jp/libonnxruntime.so      (found by ort_runtime.h)
#   <prefix>/share/doc/sdrpp-jp/onnxruntime/     (LICENSE, ThirdPartyNotices)
# A download failure only disables bundling; the module then uses a system
# ONNX Runtime (e.g. Ubuntu: libonnxruntime1.23).
# ---------------------------------------------------------------------------
if (UNIX AND NOT APPLE AND NOT ANDROID)
    set(_nnr_bundle_default ON)
else ()
    set(_nnr_bundle_default OFF)
endif ()
option(NEURAL_NR_BUNDLE_ORT "Download ONNX Runtime and install it with the neural_nr module (desktop Linux)" ${_nnr_bundle_default})
set(NEURAL_NR_ORT_NUPKG "" CACHE FILEPATH "Use this local Microsoft.ML.OnnxRuntime .nupkg instead of downloading it")

if (NEURAL_NR_BUNDLE_ORT)
    # Keep in sync with the Android AAR version in android/app/build.gradle.
    set(_ort_ver "1.32.0")
    set(_ort_sha512 "7e3d8ff6ce68dace4cbf0c1d0e2085e1faf05d425e77580b875c1bd22802527a276ebbdfa07326005b5a8fd6ad8186c17e5710b44dc543acc6bffb3be45404b1")
    set(_ort_url "https://api.nuget.org/v3-flatcontainer/microsoft.ml.onnxruntime/${_ort_ver}/microsoft.ml.onnxruntime.${_ort_ver}.nupkg")

    set(_ort_rid "")
    if (CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|AMD64|amd64)$")
        set(_ort_rid "linux-x64")
    elseif (CMAKE_SYSTEM_PROCESSOR MATCHES "^(aarch64|arm64|ARM64)$")
        set(_ort_rid "linux-arm64")
    else ()
        message(WARNING "neural_nr: no ONNX Runtime build for ${CMAKE_SYSTEM_PROCESSOR}; not bundling it")
    endif ()

    if (_ort_rid)
        set(_ort_dir "${CMAKE_BINARY_DIR}/_neural_nr_ort/${_ort_ver}")
        set(_ort_lib "${_ort_dir}/runtimes/${_ort_rid}/native/libonnxruntime.so")

        if (NOT EXISTS "${_ort_lib}")
            file(MAKE_DIRECTORY "${_ort_dir}")
            set(_ort_ok TRUE)
            set(_ort_downloaded FALSE)
            if (NEURAL_NR_ORT_NUPKG)
                set(_ort_pkg "${NEURAL_NR_ORT_NUPKG}")
            else ()
                set(_ort_pkg "${_ort_dir}/microsoft.ml.onnxruntime.${_ort_ver}.nupkg")
                message(STATUS "neural_nr: downloading ONNX Runtime ${_ort_ver} (NuGet, ~176 MB)")
                file(DOWNLOAD "${_ort_url}" "${_ort_pkg}"
                     EXPECTED_HASH SHA512=${_ort_sha512}
                     TLS_VERIFY ON
                     STATUS _ort_status)
                list(GET _ort_status 0 _ort_code)
                if (NOT _ort_code EQUAL 0)
                    list(GET _ort_status 1 _ort_msg)
                    message(WARNING "neural_nr: ONNX Runtime download failed (${_ort_msg}); not bundling it")
                    file(REMOVE "${_ort_pkg}")
                    set(_ort_ok FALSE)
                else ()
                    set(_ort_downloaded TRUE)
                endif ()
            endif ()

            if (_ort_ok)
                if (CMAKE_VERSION VERSION_GREATER_EQUAL 3.18)
                    file(ARCHIVE_EXTRACT INPUT "${_ort_pkg}" DESTINATION "${_ort_dir}"
                         PATTERNS "runtimes/${_ort_rid}/native/libonnxruntime.so" "LICENSE" "ThirdPartyNotices.txt")
                else ()
                    execute_process(COMMAND ${CMAKE_COMMAND} -E tar xf "${_ort_pkg}"
                                            "runtimes/${_ort_rid}/native/libonnxruntime.so" "LICENSE" "ThirdPartyNotices.txt"
                                    WORKING_DIRECTORY "${_ort_dir}")
                endif ()
                # The package holds all platforms; keep only what we need.
                if (_ort_downloaded)
                    file(REMOVE "${_ort_pkg}")
                endif ()
            endif ()
        endif ()

        if (EXISTS "${_ort_lib}")
            message(STATUS "neural_nr: bundling ONNX Runtime ${_ort_ver} (${_ort_rid})")
            install(FILES "${_ort_lib}" DESTINATION lib/sdrpp-jp
                    PERMISSIONS OWNER_READ OWNER_WRITE GROUP_READ WORLD_READ)
            install(FILES "${_ort_dir}/LICENSE" "${_ort_dir}/ThirdPartyNotices.txt"
                    DESTINATION share/doc/sdrpp-jp/onnxruntime OPTIONAL)
        else ()
            message(WARNING "neural_nr: ONNX Runtime not bundled; a system installation will be used at runtime")
        endif ()
    endif ()
endif ()

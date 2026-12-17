# ONNX Runtime 1.19.2 — prebuilt binary distribution, download-only (no source build).
# MIT licensed (https://github.com/microsoft/onnxruntime, LICENSE ships in the archive).
#
# Installs into the deps prefix (${PROJECT_NAME}_DEP_INSTALL_PREFIX):
#   include/onnxruntime/*.h        headers (onnxruntime_cxx_api.h, onnxruntime_c_api.h, ...)
#   lib/onnxruntime.lib            WIN32 import library
#   bin/onnxruntime.dll            WIN32 runtime DLL — copied next to the exes by
#                                  prusaslicer_copy_dlls() and shipped in the portable package
#   lib/libonnxruntime.so*         Linux real library + libonnxruntime.so.1 / .so symlinks
#   lib/libonnxruntime.dylib       macOS universal2 shared library
#
# The main build finds this layout via cmake/modules/FindONNXRuntime.cmake, which defines the
# imported target onnxruntime::onnxruntime.
#
# Windows runtime choice (design §5): the win-x64 prebuilt is built with VS2022 but
# `dumpbin /dependents onnxruntime.dll` on the VS2019 build box shows it imports only
# KERNEL32.dll, ADVAPI32.dll, MSVCP140.dll, MSVCP140_1.dll, VCRUNTIME140.dll,
# VCRUNTIME140_1.dll and the UCRT api-ms-win-crt-* stubs — all present in System32 on the box
# (VC runtime 14.52.37025). Verified for 1.19.2 and 1.18.1; no VS2022-only runtime dependency.

set(ONNXRUNTIME_VERSION 1.19.2)

if (WIN32)
  if (NOT "${CMAKE_SIZEOF_VOID_P}" STREQUAL "8")
    message(FATAL_ERROR "ONNXRuntime: only the x64 prebuilt binary is available")
  endif()
  set(_ort_platform "win")
  set(_ort_archive_name "onnxruntime-win-x64-${ONNXRUNTIME_VERSION}")
  set(_ort_archive_ext "zip")
  set(_ort_sha256 "dc4f841e511977c0a4f02e5066c3d9a58427644010ab4f89b918614a1cd4c2b0")
elseif (APPLE)
  set(_ort_platform "mac")
  set(_ort_archive_name "onnxruntime-osx-universal2-${ONNXRUNTIME_VERSION}")
  set(_ort_archive_ext "tgz")
  set(_ort_sha256 "b0289ddbc32f76e5d385abc7b74cc7c2c51cdf2285b7d118bf9d71206e5aee3a")
elseif (CMAKE_SYSTEM_NAME STREQUAL "Linux" AND CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|AMD64|amd64)$")
  set(_ort_platform "linux")
  set(_ort_archive_name "onnxruntime-linux-x64-${ONNXRUNTIME_VERSION}")
  set(_ort_archive_ext "tgz")
  set(_ort_sha256 "eb00c64e0041f719913c4080e0fed7d9963dc3aa9b54664df6036d8308dbcd33")
else()
  message(FATAL_ERROR "ONNXRuntime: no prebuilt binary for ${CMAKE_SYSTEM_NAME}/${CMAKE_SYSTEM_PROCESSOR}")
endif()

set(_ort_url
  "https://github.com/microsoft/onnxruntime/releases/download/v${ONNXRUNTIME_VERSION}/${_ort_archive_name}.${_ort_archive_ext}")
set(_ort_source_root "${CMAKE_CURRENT_BINARY_DIR}/src/ONNXRuntime")
set(_ort_archive_root "${_ort_source_root}/${_ort_archive_name}")

ExternalProject_Add(dep_ONNXRuntime
  EXCLUDE_FROM_ALL ON
  URL "${_ort_url}"
  URL_HASH "SHA256=${_ort_sha256}"
  DOWNLOAD_DIR "${${PROJECT_NAME}_DEP_DOWNLOAD_DIR}/ONNXRuntime"
  SOURCE_DIR "${_ort_source_root}"
  CONFIGURE_COMMAND ""
  BUILD_COMMAND ""
  INSTALL_COMMAND ${CMAKE_COMMAND}
      "-DONNXRUNTIME_PLATFORM=${_ort_platform}"
      "-DONNXRUNTIME_VERSION=${ONNXRUNTIME_VERSION}"
      "-DONNXRUNTIME_SOURCE_DIR=${_ort_archive_root}"
      "-DONNXRUNTIME_INSTALL_DIR=${${PROJECT_NAME}_DEP_INSTALL_PREFIX}"
      -P "${CMAKE_CURRENT_LIST_DIR}/ONNXRuntimeInstall.cmake"
  BUILD_ALWAYS FALSE
)

# Install the extracted ONNX Runtime prebuilt archive into the deps prefix.
# Invoked as `cmake -P` by the INSTALL_COMMAND of dep_ONNXRuntime
# (deps/+ONNXRuntime/ONNXRuntime.cmake). Inputs:
#   ONNXRUNTIME_PLATFORM    win | linux | mac
#   ONNXRUNTIME_VERSION     e.g. 1.19.2
#   ONNXRUNTIME_SOURCE_DIR  extracted archive root (…/onnxruntime-<plat>-<ver>)
#   ONNXRUNTIME_INSTALL_DIR deps install prefix (destdir/usr/local)

if(NOT ONNXRUNTIME_PLATFORM OR NOT ONNXRUNTIME_VERSION OR NOT ONNXRUNTIME_SOURCE_DIR OR NOT ONNXRUNTIME_INSTALL_DIR)
  message(FATAL_ERROR "ONNXRuntimeInstall: missing required -D arguments")
endif()
# ExternalProject extracts the archive into SOURCE_DIR (stripping the single top-level
# onnxruntime-<plat>-<ver>/ directory on current CMake). Tolerate either layout.
if(NOT EXISTS "${ONNXRUNTIME_SOURCE_DIR}/include")
  file(GLOB _candidates "${ONNXRUNTIME_SOURCE_DIR}/*/include")
  list(LENGTH _candidates _n)
  if(_n GREATER 0)
    list(GET _candidates 0 _inc)
    get_filename_component(ONNXRUNTIME_SOURCE_DIR "${_inc}" DIRECTORY)
  endif()
endif()
if(NOT EXISTS "${ONNXRUNTIME_SOURCE_DIR}/include")
  message(FATAL_ERROR "ONNXRuntimeInstall: archive not extracted at ${ONNXRUNTIME_SOURCE_DIR}")
endif()

set(_lib_dir "${ONNXRUNTIME_INSTALL_DIR}/lib")
set(_bin_dir "${ONNXRUNTIME_INSTALL_DIR}/bin")
set(_inc_dir "${ONNXRUNTIME_INSTALL_DIR}/include/onnxruntime")
file(MAKE_DIRECTORY "${_lib_dir}" "${_bin_dir}" "${_inc_dir}")

# Headers (including include/core/** recursively).
file(COPY "${ONNXRUNTIME_SOURCE_DIR}/include/" DESTINATION "${_inc_dir}")

if(ONNXRUNTIME_PLATFORM STREQUAL "win")
  file(COPY "${ONNXRUNTIME_SOURCE_DIR}/lib/onnxruntime.lib" DESTINATION "${_lib_dir}")
  file(COPY "${ONNXRUNTIME_SOURCE_DIR}/lib/onnxruntime.dll" DESTINATION "${_bin_dir}")
elseif(ONNXRUNTIME_PLATFORM STREQUAL "mac")
  file(COPY "${ONNXRUNTIME_SOURCE_DIR}/lib/libonnxruntime.${ONNXRUNTIME_VERSION}.dylib" DESTINATION "${_lib_dir}")
  if(NOT EXISTS "${_lib_dir}/libonnxruntime.dylib")
    execute_process(COMMAND "${CMAKE_COMMAND}" -E create_symlink
      "libonnxruntime.${ONNXRUNTIME_VERSION}.dylib" "${_lib_dir}/libonnxruntime.dylib"
      RESULT_VARIABLE _rc)
    if(NOT _rc EQUAL 0)
      message(FATAL_ERROR "ONNXRuntimeInstall: could not create libonnxruntime.dylib symlink")
    endif()
  endif()
else()
  file(COPY "${ONNXRUNTIME_SOURCE_DIR}/lib/libonnxruntime.so.${ONNXRUNTIME_VERSION}" DESTINATION "${_lib_dir}")
  foreach(_link "libonnxruntime.so.1" "libonnxruntime.so")
    if(NOT EXISTS "${_lib_dir}/${_link}")
      execute_process(COMMAND "${CMAKE_COMMAND}" -E create_symlink
        "libonnxruntime.so.${ONNXRUNTIME_VERSION}" "${_lib_dir}/${_link}"
        RESULT_VARIABLE _rc)
      if(NOT _rc EQUAL 0)
        message(FATAL_ERROR "ONNXRuntimeInstall: could not create ${_link} symlink")
      endif()
    endif()
  endforeach()
endif()

message(STATUS "ONNX Runtime ${ONNXRUNTIME_VERSION} installed to ${ONNXRUNTIME_INSTALL_DIR}")

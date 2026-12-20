# Find prebuilt ONNX Runtime (installed by deps/+ONNXRuntime, or any prefix on
# CMAKE_PREFIX_PATH with the same layout: include/onnxruntime/*.h and lib/ + bin/).
#
# Defines the imported target onnxruntime::onnxruntime.
#
# Result variables:
#   ONNXRUNTIME_FOUND
#   ONNXRUNTIME_INCLUDE_DIR
#   ONNXRUNTIME_LIBRARY   import lib (.lib) on Windows, shared library on Unix
#   ONNXRUNTIME_DLL       WIN32 only: path of onnxruntime.dll (runtime, shipped next to the exes)

find_path(ONNXRUNTIME_INCLUDE_DIR
    NAMES onnxruntime_cxx_api.h
    PATH_SUFFIXES onnxruntime include/onnxruntime include
)

find_library(ONNXRUNTIME_LIBRARY
    NAMES onnxruntime
    PATH_SUFFIXES lib lib64
)

if (WIN32)
    find_file(ONNXRUNTIME_DLL
        NAMES onnxruntime.dll
        PATH_SUFFIXES bin lib
    )
endif ()

mark_as_advanced(ONNXRUNTIME_INCLUDE_DIR ONNXRUNTIME_LIBRARY ONNXRUNTIME_DLL)

include(FindPackageHandleStandardArgs)
if (WIN32)
    find_package_handle_standard_args(ONNXRuntime REQUIRED_VARS
        ONNXRUNTIME_INCLUDE_DIR ONNXRUNTIME_LIBRARY ONNXRUNTIME_DLL)
else ()
    find_package_handle_standard_args(ONNXRuntime REQUIRED_VARS
        ONNXRUNTIME_INCLUDE_DIR ONNXRUNTIME_LIBRARY)
endif ()

if (ONNXRUNTIME_FOUND AND NOT TARGET onnxruntime::onnxruntime)
    add_library(onnxruntime::onnxruntime SHARED IMPORTED)
    if (WIN32)
        set_target_properties(onnxruntime::onnxruntime PROPERTIES
            IMPORTED_IMPLIB "${ONNXRUNTIME_LIBRARY}"
            IMPORTED_LOCATION "${ONNXRUNTIME_DLL}"
            INTERFACE_INCLUDE_DIRECTORIES "${ONNXRUNTIME_INCLUDE_DIR}")
    else ()
        set_target_properties(onnxruntime::onnxruntime PROPERTIES
            IMPORTED_LOCATION "${ONNXRUNTIME_LIBRARY}"
            INTERFACE_INCLUDE_DIRECTORIES "${ONNXRUNTIME_INCLUDE_DIR}")
    endif ()
endif ()

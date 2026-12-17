get_filename_component(_TEST_NAME ${CMAKE_CURRENT_LIST_DIR} NAME)

add_executable(${_TEST_NAME}_tests
    ai_detection_tests_main.cpp
    test_imageio.cpp
    test_imageops.cpp
    test_beddiff.cpp
    test_yolo.cpp
    test_yolo_session.cpp
    test_verdict.cpp
    test_camera_probe.cpp
    test_physical_printer_ai.cpp
    test_print_start_gate.cpp
    test_fail_monitor.cpp
)

target_compile_definitions(${_TEST_NAME}_tests PRIVATE
    AI_MODEL_DIR="${CMAKE_SOURCE_DIR}/resources/ai/models")
target_link_libraries(${_TEST_NAME}_tests test_common libslic3r)
set_property(TARGET ${_TEST_NAME}_tests PROPERTY FOLDER "tests")

if (WIN32)
    prusaslicer_copy_dlls(${_TEST_NAME}_tests)
endif()

# catch_discover_tests(${_TEST_NAME}_tests TEST_PREFIX "${_TEST_NAME}: ")
add_test(${_TEST_NAME}_tests ${_TEST_NAME}_tests ${CATCH_EXTRA_ARGS})

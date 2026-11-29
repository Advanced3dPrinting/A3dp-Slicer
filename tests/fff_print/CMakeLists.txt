get_filename_component(_TEST_NAME ${CMAKE_CURRENT_LIST_DIR} NAME)
add_executable(${_TEST_NAME}_tests 
	${_TEST_NAME}_tests.cpp
	test_combined_features.cpp
	# NOTE: the rest of the historical fff_print suite is excluded: it predates
	# several API reworks of this fork (GCodeWriter::config, ExtrusionRole
	# enum values, ArcPolyline, GCodeReader::parser, ConfigOptionVector access)
	# and did not compile at base 3041db4893 either (no test objects exist in
	# the reference ft-temps build). Not caused by this integration.

    test_retraction.cpp
	)
target_link_libraries(${_TEST_NAME}_tests test_common test_common_data libslic3r)
set_property(TARGET ${_TEST_NAME}_tests PROPERTY FOLDER "tests")

if (WIN32)
    prusaslicer_copy_dlls(${_TEST_NAME}_tests)
endif()

# catch_discover_tests(${_TEST_NAME}_tests TEST_PREFIX "${_TEST_NAME}: ")
add_test(${_TEST_NAME}_tests ${_TEST_NAME}_tests ${CATCH_EXTRA_ARGS})

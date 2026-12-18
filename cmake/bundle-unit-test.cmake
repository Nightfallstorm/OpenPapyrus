# Zips the `unit-test` folder as it is. Run as a script from the build (`cmake -P`), see the "Bundle the unit tests" section of CMakeLists.txt
#
# No file is named here: whatever is in the folder when this runs goes into the zip, at the archive root, with the same layout. Adding, renaming
# or removing files in `unit-test` needs no change to the build
#
# Inputs (-D):
#   UNIT_TEST_DIR      the `unit-test` folder
#   BUNDLE_DIR         folder to fill with a copy of it, recreated from scratch every run
#   BUNDLE_ZIP         zip to write

foreach (_required UNIT_TEST_DIR BUNDLE_DIR BUNDLE_ZIP)
	if ("${${_required}}" STREQUAL "")
		message(FATAL_ERROR "bundle-unit-test.cmake: ${_required} is not set")
	endif ()
endforeach ()

if (NOT IS_DIRECTORY "${UNIT_TEST_DIR}")
	message(FATAL_ERROR "bundle-unit-test.cmake: ${UNIT_TEST_DIR} is not a folder")
endif ()

file(REMOVE_RECURSE "${BUNDLE_DIR}")
file(COPY "${UNIT_TEST_DIR}/" DESTINATION "${BUNDLE_DIR}")

# Read from the copy, so the list is exactly what ends up in the zip. Paths are relative to the bundle folder, which is where tar runs
file(GLOB_RECURSE _files RELATIVE "${BUNDLE_DIR}" "${BUNDLE_DIR}/*")
if ("${_files}" STREQUAL "")
	message(FATAL_ERROR "bundle-unit-test.cmake: ${UNIT_TEST_DIR} has no files to bundle")
endif ()
list(SORT _files)
list(JOIN _files "\n" _file_list)

# The list goes in a file, a folder with many files would overflow the command line. It sits next to the bundle folder, not in it
set(_list_file "${BUNDLE_DIR}.files.txt")
file(WRITE "${_list_file}" "${_file_list}\n")

# `cmake -E tar --format=zip` writes the same standard zip, with forward-slash paths, on Windows and Linux
execute_process(
	COMMAND ${CMAKE_COMMAND} -E tar cf "${BUNDLE_ZIP}" --format=zip "--files-from=${_list_file}"
	WORKING_DIRECTORY "${BUNDLE_DIR}"
	COMMAND_ERROR_IS_FATAL ANY
)
file(REMOVE "${_list_file}")
message(STATUS "Bundled ${UNIT_TEST_DIR} -> ${BUNDLE_ZIP}")

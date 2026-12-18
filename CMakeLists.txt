cmake_minimum_required(VERSION 3.22)

if (EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/local-env.cmake)
	include(${CMAKE_CURRENT_SOURCE_DIR}/local-env.cmake)
else ()
	message(
			FATAL_ERROR
			"local-env.cmake not found. This holds the paths of your local build setup. See `local-env-TEMPLATE.cmake` for details"
	)
endif ()

# Presets without a toolchain file (Windows) use the vcpkg from local-env.cmake. Must be set before project()
if (NOT DEFINED CMAKE_TOOLCHAIN_FILE AND DEFINED ENV{VCPKG_ROOT})
	file(TO_CMAKE_PATH "$ENV{VCPKG_ROOT}/scripts/buildsystems/vcpkg.cmake" _vcpkg_toolchain)
	set(CMAKE_TOOLCHAIN_FILE "${_vcpkg_toolchain}" CACHE FILEPATH "")
endif ()


# -------------- Project Setup -----------------------

if (ENABLE_SKYRIM_VR)
	set(NAME "OpenPapyrusVR")
else()
	set(NAME "OpenPapyrus")
endif ()
set(AUTHOR "nightfallstorm")
set(VERSION 1.1.2)


# For Clang-CL only, ensures IDEs like CLION properly see CLIB-NG headers
add_compile_options(
		"$<$<CXX_COMPILER_ID:Clang>:/clang:-isystem${CLIB_PATH}/include>" # Custom include to ensure automatic CLIB inclusion
		"$<$<CXX_COMPILER_ID:Clang>:/clang:-isystem${CLIB_PATH}/extern/openvr/headers>" # Custom include to ensure automatic CLIB inclusion
)

project(
	${NAME}
	VERSION ${VERSION}
	LANGUAGES CXX
)

configure_file(
	${CMAKE_CURRENT_SOURCE_DIR}/cmake/Version.h.in
	${CMAKE_CURRENT_BINARY_DIR}/include/Version.h
	@ONLY
)

configure_file(
	${CMAKE_CURRENT_SOURCE_DIR}/cmake/version.rc.in
	${CMAKE_CURRENT_BINARY_DIR}/version.rc
	@ONLY
)

# ---- Include guards ----

if("${PROJECT_SOURCE_DIR}" STREQUAL "${PROJECT_BINARY_DIR}")
	message(FATAL_ERROR "in-source builds are not allowed")
endif()

# ---- Globals ----

add_compile_definitions(
	SKSE_SUPPORT_XBYAK
)


# ---- Dependencies ----

set(CommonLibName "CommonLibSSE")

# CLIB copies the commonlib-shared (REX) headers into its own build dir, which makes them a regular include dir. Treat it as a system include dir like
# CLIB's own include dir above, so warnings in third-party headers stay quiet. Must be set before CLIB is added: it also has to reach CLIB's own targets
add_compile_options(
		"$<$<CXX_COMPILER_ID:Clang>:/clang:-isystem${CMAKE_CURRENT_BINARY_DIR}/${CommonLibName}/_commonlib_shared_include>"
)

if (DEFINED CLIB_PATH AND NOT ${CLIB_PATH} STREQUAL "" AND IS_DIRECTORY ${CLIB_PATH})
	add_subdirectory(${CLIB_PATH} ${CommonLibName} EXCLUDE_FROM_ALL)
else ()
	message(
			FATAL_ERROR
			"Variable CLIB_PATH is not found. Value is ${CLIB_PATH}"
	)
endif()

# The /W4 /WX in CMAKE_CXX_FLAGS (presets) reaches every target, including CLIB and commonlib-shared. Those are third-party code (and warn in their own
# headers), so keep warnings-as-errors for this project's target only
foreach(_third_party_target ${CommonLibName} commonlib-shared)
	if (TARGET ${_third_party_target})
		get_target_property(_is_imported ${_third_party_target} IMPORTED)
		if (NOT _is_imported)
			target_compile_options(${_third_party_target} PRIVATE /WX-)
		endif()
	endif()
endforeach()

# ---- Add source files ----

include(cmake/headerlist.cmake)
include(cmake/sourcelist.cmake)

source_group(
	TREE
		${CMAKE_CURRENT_SOURCE_DIR}
	FILES
		${headers}
		${sources}
)

source_group(
	TREE
		${CMAKE_CURRENT_BINARY_DIR}
	FILES
		${CMAKE_CURRENT_BINARY_DIR}/include/Version.h
)

# ---- Create DLL ----

add_library(
	${PROJECT_NAME}
	SHARED
	${headers}
	${sources}
	${CMAKE_CURRENT_BINARY_DIR}/include/Version.h
	${CMAKE_CURRENT_BINARY_DIR}/version.rc
	.clang-format
)

target_compile_features(
	${PROJECT_NAME}
	PRIVATE
		cxx_std_20
)

target_compile_definitions(
	${PROJECT_NAME}
	PRIVATE
		_UNICODE
)

target_include_directories(
	${PROJECT_NAME}
	PRIVATE
		${CMAKE_CURRENT_BINARY_DIR}/include
		${CMAKE_CURRENT_SOURCE_DIR}/src
)

target_link_libraries(
	${PROJECT_NAME}
	PRIVATE
		${CommonLibName}::${CommonLibName}
)

target_precompile_headers(
	${PROJECT_NAME}
	PRIVATE
		src/PCH.h
)

if (MSVC)
	target_compile_options(
		${PROJECT_NAME}
		PRIVATE
			/sdl	# Enable Additional Security Checks
			/utf-8	# Set Source and Executable character sets to UTF-8
			/Zi	# Debug Information Format

			/permissive-	# Standards conformance

			/Zc:alignedNew	# C++17 over-aligned allocation
			/Zc:auto	# Deduce Variable Type
			/Zc:char8_t
			/Zc:__cplusplus	# Enable updated __cplusplus macro
			/Zc:externC
			/Zc:externConstexpr	# Enable extern constexpr variables
			/Zc:forScope	# Force Conformance in for Loop Scope
			/Zc:hiddenFriend
			/Zc:implicitNoexcept	# Implicit Exception Specifiers
			/Zc:lambda
			/Zc:noexceptTypes	# C++17 noexcept rules
			/Zc:preprocessor	# Enable preprocessor conformance mode
			/Zc:referenceBinding	# Enforce reference binding rules
			/Zc:rvalueCast	# Enforce type conversion rules
			/Zc:sizedDealloc	# Enable Global Sized Deallocation Functions
			/Zc:strictStrings	# Disable string literal type conversion
			/Zc:ternary	# Enforce conditional operator rules
			/Zc:threadSafeInit	# Thread-safe Local Static Initialization
			/Zc:tlsGuards
			/Zc:trigraphs	# Trigraphs Substitution
			/Zc:wchar_t	# wchar_t Is Native Type

			/external:anglebrackets
			/external:W0

			/W4	# Warning level
			/WX # Warning level (warnings are errors)

			"$<$<CONFIG:DEBUG>:>"
			"$<$<CONFIG:RELEASE>:/Zc:inline;/JMC-;/Ob3>"
	)

	target_link_options(
		${PROJECT_NAME}
		PRIVATE
			/WX	# Treat Linker Warnings as Errors

			"$<$<CONFIG:DEBUG>:/INCREMENTAL;/OPT:NOREF;/OPT:NOICF>"
			"$<$<OR:$<CONFIG:RELEASE>,$<CONFIG:RELWITHDEBINFO>,$<CONFIG:MINSIZEREL>>:/INCREMENTAL:NO;/OPT:REF;/OPT:ICF;/DEBUG:FULL>"
	)

	# fix a warning with /Ob2 being overridden with /Ob3
	string(REPLACE "/Ob2" "/Ob3" CMAKE_CXX_FLAGS_RELEASE "${CMAKE_CXX_FLAGS_RELEASE}")

endif ()

# ---- Bundle the mod ----

# Lays the DLL, PDB and the Papyrus script (source and compiled) out the way the mod is installed, and zips it:
#   <build dir>/bundle/<BUNDLE_NAME>/SKSE/Plugins/<NAME>.dll and .pdb
#   <build dir>/bundle/<BUNDLE_NAME>/Scripts/PapyrusVM.pex
#   <build dir>/bundle/<BUNDLE_NAME>/Scripts/Source/PapyrusVM.psc
#   <build dir>/../<BUNDLE_NAME>.zip  (`build/` with the presets, shared by every preset: the last build of a version and variant overwrites the zip)
# BUNDLE_NAME holds the mod name and version, e.g. `Open Papyrus 1.1.1`
# The work is in cmake/bundle.cmake, it rebuilds the bundle and the zip from scratch every time
if (ENABLE_SKYRIM_VR)
	set(BUNDLE_NAME "Open Papyrus VR ${PROJECT_VERSION}")
else ()
	set(BUNDLE_NAME "Open Papyrus ${PROJECT_VERSION}")
endif ()

cmake_path(SET BUNDLE_ZIP NORMALIZE "${CMAKE_CURRENT_BINARY_DIR}/../${BUNDLE_NAME}.zip")

set(
	BUNDLE_COMMAND
		${CMAKE_COMMAND}
			"-DBUNDLE_DIR=${CMAKE_CURRENT_BINARY_DIR}/bundle/${BUNDLE_NAME}"
			"-DBUNDLE_ZIP=${BUNDLE_ZIP}"
			"-DPLUGIN_DLL=$<TARGET_FILE:${PROJECT_NAME}>"
			"-DPLUGIN_PDB=$<TARGET_PDB_FILE:${PROJECT_NAME}>"
			"-DSCRIPT_PEX=${CMAKE_CURRENT_SOURCE_DIR}/src/script/PapyrusVM.pex"
			"-DSCRIPT_PSC=${CMAKE_CURRENT_SOURCE_DIR}/src/script/source/PapyrusVM.psc"
			-P "${CMAKE_CURRENT_SOURCE_DIR}/cmake/bundle.cmake"
)

add_custom_command(
	TARGET ${PROJECT_NAME}
	POST_BUILD
	COMMAND ${BUNDLE_COMMAND}
	VERBATIM
)

# Runs on every full build, after the plugin. A POST_BUILD step only runs when the plugin relinks, so on its own it would not restore a deleted bundle
add_custom_target(
	${PROJECT_NAME}Bundle
	ALL
	COMMAND ${BUNDLE_COMMAND}
	VERBATIM
)
add_dependencies(${PROJECT_NAME}Bundle ${PROJECT_NAME})

# ---- Bundle the unit tests ----

# Zips the `unit-test` folder as it is, so it can be installed like the mod:
#   <build dir>/bundle/<UNIT_TEST_BUNDLE_NAME>/  (a copy of `unit-test`)
#   <build dir>/../<UNIT_TEST_BUNDLE_NAME>.zip
# No file in `unit-test` is named here or in cmake/bundle-unit-test.cmake. The folder is read when the build runs, so files can be added, renamed
# or removed at any time.
set(UNIT_TEST_BUNDLE_NAME "Open Papyrus Unit Test ${PROJECT_VERSION}")

cmake_path(SET UNIT_TEST_BUNDLE_ZIP NORMALIZE "${CMAKE_CURRENT_BINARY_DIR}/../${UNIT_TEST_BUNDLE_NAME}.zip")

set(
	UNIT_TEST_BUNDLE_COMMAND
		${CMAKE_COMMAND}
			"-DUNIT_TEST_DIR=${CMAKE_CURRENT_SOURCE_DIR}/unit-test"
			"-DBUNDLE_DIR=${CMAKE_CURRENT_BINARY_DIR}/bundle/${UNIT_TEST_BUNDLE_NAME}"
			"-DBUNDLE_ZIP=${UNIT_TEST_BUNDLE_ZIP}"
			-P "${CMAKE_CURRENT_SOURCE_DIR}/cmake/bundle-unit-test.cmake"
)

add_custom_command(
	TARGET ${PROJECT_NAME}
	POST_BUILD
	COMMAND ${UNIT_TEST_BUNDLE_COMMAND}
	VERBATIM
)

# Same reason as the mod bundle above: a POST_BUILD step alone would not restore a deleted zip, and this also picks up `unit-test` changes when the plugin did not relink
add_custom_target(
	${PROJECT_NAME}UnitTestBundle
	ALL
	COMMAND ${UNIT_TEST_BUNDLE_COMMAND}
	VERBATIM
)
add_dependencies(${PROJECT_NAME}UnitTestBundle ${PROJECT_NAME})

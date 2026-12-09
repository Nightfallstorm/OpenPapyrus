cmake_minimum_required(VERSION 3.22)

if (EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/local-env.cmake)
	include(${CMAKE_CURRENT_SOURCE_DIR}/local-env.cmake)
else ()
	message(
			FATAL_ERROR
			"local-env.cmake not found. This is required for proper linux cross-compiling. See `local-env-TEMPLATE.cmake` for details"
	)
endif ()


# -------------- Project Setup -----------------------

if (ENABLE_SKYRIM_VR)
	set(NAME "PapyrusNativeVR")
else()
	set(NAME "PapyrusNative")
endif ()
set(AUTHOR "nightfallstorm")
set(VERSION 0.0.1)


# For Clang-CL only, ensures IDEs like CLION properly see CLIB-NG headers
add_compile_options(
		/clang:-isystem/${CLIB_PATH}/include # Custom include to ensure automatic CLIB inclusion
		/clang:-isystem/${CLIB_PATH}/extern/openvr/headers # Custom include to ensure automatic CLIB inclusion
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
		/clang:-isystem${CMAKE_CURRENT_BINARY_DIR}/${CommonLibName}/_commonlib_shared_include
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

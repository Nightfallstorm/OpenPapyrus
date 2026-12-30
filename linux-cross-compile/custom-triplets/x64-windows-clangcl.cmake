# Builds dependencies with clang-cl targeting the MSVC ABI; vcpkg's default
# x64-windows triplet assumes real MSVC on PATH.
set(VCPKG_TARGET_ARCHITECTURE x64)
set(VCPKG_CRT_LINKAGE dynamic)
set(VCPKG_LIBRARY_LINKAGE static)

# Release only: the Debug variant of the mod links the release C runtime (/MD, see the `platform-win32` preset), so it uses these same libraries.
# A vcpkg Debug build would use the debug runtime (/MDd, _DEBUG) and fail to link (LNK2038), and its debug CRT DLLs are not shipped with the game anyway
set(VCPKG_BUILD_TYPE release)

# Do not set VCPKG_CMAKE_SYSTEM_NAME to "Windows": vcpkg only sets
# VCPKG_TARGET_IS_WINDOWS when it is undefined or empty, so naming it
# silently unsets that. The chainloaded toolchain does the real targeting.

# Path is relative to this file; update it if you copy this triplet into a
# different layout.
set(VCPKG_CHAINLOAD_TOOLCHAIN_FILE "${CMAKE_CURRENT_LIST_DIR}/../toolchain-linux-clangcl.cmake")

# Same as vcpkg's x64-windows-static-md, but the dependencies are only built in Release.
# The Debug variant of the mod links the release C runtime (see the `platform-win32` preset), so it needs release-runtime dependencies.
# vcpkg's own Debug builds would use the debug runtime (/MDd, _DEBUG) and fail to link (LNK2038).
set(VCPKG_TARGET_ARCHITECTURE x64)
set(VCPKG_CRT_LINKAGE dynamic)
set(VCPKG_LIBRARY_LINKAGE static)
set(VCPKG_BUILD_TYPE release)

# Overlay triplet: static libraries + static CRT, instrumented with MSVC AddressSanitizer.
# Used only by the x64-asan preset so that third-party code (GoogleTest) is compiled
# with the same /fsanitize=address setting as OrbitStream (avoids annotation mismatches).
set(VCPKG_TARGET_ARCHITECTURE x64)
set(VCPKG_CRT_LINKAGE static)
set(VCPKG_LIBRARY_LINKAGE static)
set(VCPKG_CXX_FLAGS "/fsanitize=address")
set(VCPKG_C_FLAGS "/fsanitize=address")
set(VCPKG_BUILD_TYPE release)

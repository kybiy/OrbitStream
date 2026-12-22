# Shared compiler/linker settings applied to every OrbitStream target via orbit_configure_target().

add_library(orbit_options INTERFACE)
target_compile_options(orbit_options INTERFACE
    /W4 /permissive- /utf-8 /Zc:__cplusplus /Zc:preprocessor /EHsc /MP
    /w14265   # class has virtual functions but non-virtual destructor
    /w14062   # enumerator not handled in switch
)
target_compile_definitions(orbit_options INTERFACE
    UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX
    _WIN32_WINNT=0x0A00 NTDDI_VERSION=0x0A000010)
target_include_directories(orbit_options INTERFACE
    "${PROJECT_SOURCE_DIR}/src"
    "${CMAKE_BINARY_DIR}/generated")

if(ORBIT_ENABLE_ASAN)
    # MSVC ASan: incompatible with /RTC and incremental linking; keep symbols for reports.
    string(REGEX REPLACE "/RTC[1csu]+" "" CMAKE_CXX_FLAGS_DEBUG "${CMAKE_CXX_FLAGS_DEBUG}")
    target_compile_options(orbit_options INTERFACE /fsanitize=address /Zi)
    target_compile_definitions(orbit_options INTERFACE ORBIT_ASAN_BUILD=1)
    target_link_options(orbit_options INTERFACE /INCREMENTAL:NO /DEBUG)

    # Locate the ASan runtime DLL that ships with the active MSVC toolset so that
    # executables can run outside the Developer Command Prompt / Visual Studio.
    get_filename_component(_orbit_cl_dir "${CMAKE_CXX_COMPILER}" DIRECTORY)
    find_file(ORBIT_ASAN_RUNTIME_DLL clang_rt.asan_dynamic-x86_64.dll
        PATHS "${_orbit_cl_dir}" NO_DEFAULT_PATH REQUIRED)
    message(STATUS "ASan runtime: ${ORBIT_ASAN_RUNTIME_DLL}")
    file(COPY "${ORBIT_ASAN_RUNTIME_DLL}" DESTINATION "${CMAKE_RUNTIME_OUTPUT_DIRECTORY}")
    find_file(ORBIT_ASAN_RUNTIME_PDB clang_rt.asan_dynamic-x86_64.pdb
        PATHS "${_orbit_cl_dir}" NO_DEFAULT_PATH)
    if(ORBIT_ASAN_RUNTIME_PDB)
        file(COPY "${ORBIT_ASAN_RUNTIME_PDB}" DESTINATION "${CMAKE_RUNTIME_OUTPUT_DIRECTORY}")
    endif()
endif()

# Release: whole-program optimisation, keep PDBs separate (not shipped).
target_compile_options(orbit_options INTERFACE $<$<CONFIG:Release>:/GL /Zi>)
target_link_options(orbit_options INTERFACE $<$<CONFIG:Release>:/LTCG /DEBUG /OPT:REF /OPT:ICF>)

# orbit_add_executable(<name> [WIN32] SOURCES ... DEPS ...)
# Adds the shared application manifest (asInvoker, PerMonitorV2 DPI, UTF-8).
function(orbit_add_executable name)
    cmake_parse_arguments(ARG "WIN32;GUI" "ICON;DESCRIPTION" "SOURCES;DEPS" ${ARGN})
    set(_rc "")
    if(ARG_ICON)
        set(ORBIT_RC_NAME "${name}")
        set(ORBIT_RC_ICON "${PROJECT_SOURCE_DIR}/resources/${ARG_ICON}")
        string(REPLACE "\\" "/" ORBIT_RC_ICON "${ORBIT_RC_ICON}")
        set(ORBIT_RC_DESCRIPTION "${ARG_DESCRIPTION}")
        set(_rc "${CMAKE_BINARY_DIR}/generated/${name}.rc")
        configure_file("${PROJECT_SOURCE_DIR}/resources/orbitstream.rc.in" "${_rc}" @ONLY)
    endif()
    if(ARG_WIN32)
        add_executable(${name} WIN32 ${ARG_SOURCES} ${_rc} "${PROJECT_SOURCE_DIR}/resources/orbitstream.manifest")
    else()
        add_executable(${name} ${ARG_SOURCES} ${_rc} "${PROJECT_SOURCE_DIR}/resources/orbitstream.manifest")
    endif()
    if(ARG_GUI)
        # GUI subsystem (no console window) with the ordinary wmain entry point; CLI output
        # attaches to the parent console when started from one (platform/Console.h).
        target_link_options(${name} PRIVATE /SUBSYSTEM:WINDOWS /ENTRY:wmainCRTStartup)
    endif()
    target_link_libraries(${name} PRIVATE orbit_options ${ARG_DEPS})
endfunction()

function(orbit_add_library name)
    cmake_parse_arguments(ARG "" "" "SOURCES;DEPS" ${ARGN})
    add_library(${name} STATIC ${ARG_SOURCES})
    target_link_libraries(${name} PUBLIC orbit_options ${ARG_DEPS})
endfunction()

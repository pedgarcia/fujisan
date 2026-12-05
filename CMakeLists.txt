# Fujisan - Modern Atari Emulator
# Copyright (c) 2025,2026 Paulo Garcia (8bitrelics.com)
# Licensed under the MIT License. See LICENSE file for details.

cmake_minimum_required(VERSION 3.16)

# Allow version to be overridden from command line
if(NOT PROJECT_VERSION)
    set(PROJECT_VERSION "1.0.0")
endif()

# Extract numeric version for CMake (e.g., "1.0.5" from "1.0.5-9-g296092d")
# CMake VERSION only accepts numeric semver format (major.minor.patch[.tweak])
string(REGEX REPLACE "^([0-9]+\\.[0-9]+\\.[0-9]+).*" "\\1" PROJECT_VERSION_NUMERIC "${PROJECT_VERSION}")

# Store full version for display/packaging
set(PROJECT_VERSION_FULL "${PROJECT_VERSION}")

project(Fujisan VERSION ${PROJECT_VERSION_NUMERIC})

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# Configure version header
string(TIMESTAMP BUILD_DATE "%Y-%m-%d")
execute_process(
    COMMAND git rev-parse --short HEAD
    WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
    OUTPUT_VARIABLE BUILD_COMMIT
    OUTPUT_STRIP_TRAILING_WHITESPACE
    ERROR_QUIET
)
if(NOT BUILD_COMMIT)
    set(BUILD_COMMIT "unknown")
endif()

configure_file(
    "${CMAKE_SOURCE_DIR}/include/version.h.in"
    "${CMAKE_BINARY_DIR}/include/version.h"
    @ONLY
)

# Use C++14 on Windows to avoid potential SDK conflicts
if(WIN32 AND MSVC)
    set(CMAKE_CXX_STANDARD 14)
    message(STATUS "Using C++14 on Windows for SDK compatibility")
endif()

# Include ExternalProject for building libatari800
include(ExternalProject)

# Set Qt5 path for Homebrew installation (can be overridden)
if(NOT CMAKE_PREFIX_PATH)
    set(CMAKE_PREFIX_PATH "/opt/homebrew/opt/qt@5/lib/cmake")
endif()

# Configure builds for macOS (Intel + Apple Silicon)
if(APPLE)
    # Set deployment target
    set(CMAKE_OSX_DEPLOYMENT_TARGET "11.0" CACHE STRING "Minimum OS X deployment version" FORCE)
    
    # Handle architecture-specific builds
    if(NOT CMAKE_OSX_ARCHITECTURES)
        # Default to current architecture if not specified
        execute_process(COMMAND uname -m OUTPUT_VARIABLE CURRENT_ARCH OUTPUT_STRIP_TRAILING_WHITESPACE)
        if(CURRENT_ARCH STREQUAL "arm64")
            set(CMAKE_OSX_ARCHITECTURES "arm64" CACHE STRING "Build architectures for Mac OS X" FORCE)
        else()
            set(CMAKE_OSX_ARCHITECTURES "x86_64" CACHE STRING "Build architectures for Mac OS X" FORCE)
        endif()
    endif()
    
    message(STATUS "macOS Build Architecture(s): ${CMAKE_OSX_ARCHITECTURES}")
    
endif()

# Configure Qt5 for static linking on Windows cross-compilation
if(CMAKE_CROSSCOMPILING AND WIN32)
    # Force static Qt5 linking for Windows cross-compilation
    set(Qt5_USE_STATIC_LIBS ON)
    set(Qt5_USE_STATIC_RUNTIME ON)
    message(STATUS "Configuring Qt5 for static linking (Windows cross-compilation)")
endif()

# Find Qt5
find_package(Qt5 REQUIRED COMPONENTS Core Widgets Gui Multimedia Network)

# Find SDL2 for joystick support (optional)
# Note: We use Qt audio backend on all platforms for consistent quality
find_package(SDL2 QUIET)
if(SDL2_FOUND)
    message(STATUS "SDL2 found - Joystick support will be available (using Qt audio backend)")
    set(HAVE_SDL2_AUDIO OFF)
    set(HAVE_SDL2_JOYSTICK ON)

    # Fix SDL2::SDL2 target for Windows cross-compilation
    if(WIN32 AND TARGET SDL2::SDL2)
        get_target_property(SDL2_IMPLIB SDL2::SDL2 IMPORTED_IMPLIB)
        if(NOT SDL2_IMPLIB)
            # Try common locations for the import library
            find_library(SDL2_IMPLIB_LIB
                NAMES SDL2 libSDL2.dll.a SDL2.lib
                PATHS /usr/x86_64-w64-mingw32/lib
                NO_DEFAULT_PATH
            )
            if(SDL2_IMPLIB_LIB)
                set_target_properties(SDL2::SDL2 PROPERTIES
                    IMPORTED_IMPLIB ${SDL2_IMPLIB_LIB}
                )
                message(STATUS "Fixed SDL2::SDL2 IMPORTED_IMPLIB: ${SDL2_IMPLIB_LIB}")
            else()
                message(WARNING "Could not find SDL2 import library for Windows cross-compilation")
            endif()
        endif()
    endif()

    # Store SDL2 libraries for later use
    set(SDL2_LIBRARIES ${SDL2_LIBRARIES})
else()
    message(STATUS "SDL2 not found - using Qt audio backend only, no unified audio backend or real joystick support")
    set(HAVE_SDL2_AUDIO OFF)
    set(HAVE_SDL2_JOYSTICK OFF)
    set(SDL2_LIBRARIES "")
endif()

# ============================================================================
# BUILD LIBATARI800 AS EXTERNAL PROJECT
# ============================================================================

# Define atari800 source directory
set(ATARI800_SOURCE_DIR "${CMAKE_CURRENT_BINARY_DIR}/atari800-src")
set(ATARI800_BINARY_DIR "${CMAKE_CURRENT_BINARY_DIR}/atari800-build")
set(ATARI800_LIBRARY "${ATARI800_SOURCE_DIR}/src/libatari800.a")

# Configure platform-specific build commands for atari800
if(WIN32 AND NOT CMAKE_CROSSCOMPILING)
    # Native Windows build with MSYS2
    # Windows: Use MSYS2 environment for building atari800
    # GitHub Actions uses setup-msys2 which sets up environment differently
    # Look for MSYS2 bash in GitHub Actions setup-msys2 location
    find_program(MSYS2_BASH NAMES msys2.cmd msys2.CMD PATHS 
        "D:/a/_temp/setup-msys2"
        DOC "MSYS2 wrapper script")
    
    if(NOT MSYS2_BASH)
        # Fallback to traditional bash.exe locations
        find_program(MSYS2_BASH bash.exe PATHS 
            "$ENV{MSYSTEM_PREFIX}/bin"
            "D:/a/_temp/msys64/usr/bin"
            "C:/tools/msys64/usr/bin" 
            "C:/msys64/usr/bin"
            NO_DEFAULT_PATH
            DOC "MSYS2 bash executable")
    endif()
    if(NOT MSYS2_BASH)
        message(FATAL_ERROR "MSYS2 bash not found. Please install MSYS2 or ensure it's in the expected location.")
    endif()
    
    message(STATUS "Found MSYS2 bash: ${MSYS2_BASH}")
    
    # Use msys2 shell environment with proper PATH for MinGW gcc
    if(MSYS2_BASH MATCHES "msys2\.(cmd|CMD)$")
        # GitHub Actions setup-msys2 wrapper
        set(ATARI800_CONFIGURE_COMMAND ${CMAKE_COMMAND} -E env MSYSTEM=MSYS OS=Windows_NT RUNNER_OS=Windows CI=true ${MSYS2_BASH} -c "export PATH='/mingw64/bin:/usr/bin:$PATH' && cd '<SOURCE_DIR>' && echo 'FORCING MINIMAL BUILD FOR WINDOWS' && '${CMAKE_CURRENT_SOURCE_DIR}/scripts/create-minimal-makefile.sh' '<SOURCE_DIR>'")
        set(ATARI800_BUILD_COMMAND ${CMAKE_COMMAND} -E env MSYSTEM=MSYS ${MSYS2_BASH} -c "export PATH='/mingw64/bin:/usr/bin:$PATH' && cd '<SOURCE_DIR>' && echo '=== Starting make build ===' && make -j4 VERBOSE=1 || (echo '=== Make failed, trying single-threaded build ===' && make VERBOSE=1)")
    else()
        # Traditional bash.exe
        set(ATARI800_CONFIGURE_COMMAND ${CMAKE_COMMAND} -E env MSYSTEM=MSYS OS=Windows_NT RUNNER_OS=Windows CI=true ${MSYS2_BASH} --login -c "export PATH='/mingw64/bin:/usr/bin:$PATH' && cd '<SOURCE_DIR>' && echo 'FORCING MINIMAL BUILD FOR WINDOWS' && '${CMAKE_CURRENT_SOURCE_DIR}/scripts/create-minimal-makefile.sh' '<SOURCE_DIR>'")
        set(ATARI800_BUILD_COMMAND ${CMAKE_COMMAND} -E env MSYSTEM=MSYS ${MSYS2_BASH} --login -c "export PATH='/mingw64/bin:/usr/bin:$PATH' && cd '<SOURCE_DIR>' && echo '=== Starting make build ===' && make -j4 VERBOSE=1 || (echo '=== Make failed, trying single-threaded build ===' && make VERBOSE=1)")
    endif()
elseif(CMAKE_CROSSCOMPILING AND WIN32)
    # Cross-compilation for Windows (using MinGW on Linux with full autotools)
    message(STATUS "Configuring for Windows cross-compilation with autotools")
    
    # Enable FujiNet/NetSIO support for Windows builds by default
    option(ENABLE_FUJINET "Enable FujiNet/NetSIO support in Windows build" ON)
    if(ENABLE_FUJINET)
        message(STATUS "FujiNet/NetSIO support enabled for Windows build")
        set(ATARI800_CONFIGURE_COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/scripts/build-libatari800-fujinet.sh <SOURCE_DIR>)
    else()
        message(STATUS "Using autotools build for Windows cross-compilation (NetSIO disabled)")
        set(ATARI800_CONFIGURE_COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/scripts/build-libatari800-autotools.sh <SOURCE_DIR>)
    endif()
    
    set(ATARI800_BUILD_COMMAND echo "Build completed by configure script")
else()
    # Unix/macOS: Use native tools
    set(ATARI800_CONFIGURE_COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/scripts/configure-atari800.sh <SOURCE_DIR>)
    set(ATARI800_BUILD_COMMAND ${CMAKE_COMMAND} -E chdir <SOURCE_DIR> make -j4)
endif()

# Set up patch command based on platform
if(CMAKE_CROSSCOMPILING AND WIN32)
    # For Windows cross-compilation, set CC to enable Windows-specific patches
    set(ATARI800_PATCH_COMMAND
        ${CMAKE_COMMAND} -E copy_directory
        "${CMAKE_CURRENT_SOURCE_DIR}/patches"
        "<SOURCE_DIR>/fujisan-patches"
        COMMAND ${CMAKE_COMMAND} -E chdir <SOURCE_DIR>
        ${CMAKE_COMMAND} -E env ATARI800_SRC_PATH=<SOURCE_DIR> CC=x86_64-w64-mingw32-gcc
        bash fujisan-patches/apply-patches.sh)
else()
    set(ATARI800_PATCH_COMMAND
        ${CMAKE_COMMAND} -E copy_directory
        "${CMAKE_CURRENT_SOURCE_DIR}/patches"
        "<SOURCE_DIR>/fujisan-patches"
        COMMAND ${CMAKE_COMMAND} -E chdir <SOURCE_DIR>
        ${CMAKE_COMMAND} -E env ATARI800_SRC_PATH=<SOURCE_DIR>
        bash fujisan-patches/apply-patches.sh)
endif()

# Download and build atari800 with Fujisan patches
ExternalProject_Add(atari800_external
    GIT_REPOSITORY https://github.com/atari800/atari800.git
    GIT_TAG 41c7a9ce26d648d3d71e8cc39322abdb6976e96f  # Netstream + NetSIO sync/HSIO/write_size (includes a068f7f)
    SOURCE_DIR ${ATARI800_SOURCE_DIR}
    BINARY_DIR ${ATARI800_BINARY_DIR}

    # Apply Fujisan patches during patch step
    PATCH_COMMAND ${ATARI800_PATCH_COMMAND}
    
    CONFIGURE_COMMAND ${ATARI800_CONFIGURE_COMMAND}
    
    BUILD_COMMAND ${ATARI800_BUILD_COMMAND}
    
    # No install step needed, we'll link directly to the library
    INSTALL_COMMAND ""
    
    # Enhanced logging and debugging
    LOG_DOWNLOAD ON
    LOG_UPDATE ON
    LOG_PATCH ON
    LOG_CONFIGURE ON
    LOG_BUILD ON
    LOG_INSTALL ON
    LOG_MERGED_STDOUTERR ON
    LOG_OUTPUT_ON_FAILURE ON
    
    # Force rebuild to ensure we see all output
    BUILD_ALWAYS ON
    
    # Export the library location
    BUILD_BYPRODUCTS ${ATARI800_LIBRARY}
)

# Verify that the library was created successfully
if(WIN32 AND NOT CMAKE_CROSSCOMPILING)
    # Add custom command to verify library creation on Windows
    add_custom_command(TARGET atari800_external POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E echo "=== Verifying libatari800 build on Windows ==="
        COMMAND ${CMAKE_COMMAND} -E echo "Expected library: ${ATARI800_LIBRARY}"
        COMMAND ${CMAKE_COMMAND} -E echo "Checking if library exists..."
        COMMAND ${CMAKE_COMMAND} -E env MSYSTEM=MSYS ${MSYS2_BASH} -c "export PATH='/mingw64/bin:/usr/bin:$PATH' && if [ -f '${ATARI800_LIBRARY}' ]; then echo 'SUCCESS: libatari800.a exists'; ls -la '${ATARI800_LIBRARY}'; if [ -f '${ATARI800_SOURCE_DIR}/.minimal-build-marker' ]; then echo 'INFO: Built using minimal Makefile approach'; cat '${ATARI800_SOURCE_DIR}/.minimal-build-marker'; fi; else echo 'ERROR: libatari800.a missing'; ls -la '${ATARI800_SOURCE_DIR}/src/'; if [ -f '${ATARI800_SOURCE_DIR}/.minimal-build-marker' ]; then echo 'DEBUG: Minimal build was attempted'; cat '${ATARI800_SOURCE_DIR}/.minimal-build-marker'; fi; fi"
        COMMENT "Verifying libatari800 library creation"
    )
elseif(CMAKE_CROSSCOMPILING AND WIN32)
    # Add custom command to verify library creation during cross-compilation
    add_custom_command(TARGET atari800_external POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E echo "=== Verifying libatari800 cross-compilation build ==="
        COMMAND ${CMAKE_COMMAND} -E echo "Expected library: ${ATARI800_LIBRARY}"
        COMMAND test -f "${ATARI800_LIBRARY}" && echo "SUCCESS: libatari800.a exists" || echo "ERROR: libatari800.a missing"
        COMMENT "Verifying cross-compiled libatari800 library creation"
    )
endif()

# Create imported target for libatari800
add_library(libatari800 STATIC IMPORTED)
set_target_properties(libatari800 PROPERTIES
    IMPORTED_LOCATION ${ATARI800_LIBRARY}
)

# Add dependency to ensure atari800 is built first
add_dependencies(libatari800 atari800_external)

# ============================================================================
# FUJISAN SOURCE FILES
# ============================================================================

set(SOURCES
    src/main.cpp
    src/mainwindow.cpp
    src/emulatorwidget.cpp
    src/crtrenderer.cpp
    src/atariemulator.cpp
    $<$<BOOL:${HAVE_SDL2_AUDIO}>:src/unifiedaudiobackend.cpp>
    $<$<BOOL:${HAVE_SDL2_AUDIO}>:src/sdl2audiobackend.cpp>
    $<$<BOOL:${HAVE_SDL2_JOYSTICK}>:src/sdl2joystickmanager.cpp>
    src/toggleswitch.cpp
    src/settingsdialog.cpp
    src/disasm6502.cpp
    src/configurationprofile.cpp
    src/configurationprofilemanager.cpp
    src/profileselectionwidget.cpp
    src/debuggerwidget.cpp
    src/diskdrivewidget.cpp
    src/diskdrawerwidget.cpp
    src/cassettewidget.cpp
    src/cartridgewidget.cpp
    src/joystickswapwidget.cpp
    src/keycapturebutton.cpp
    src/volumeknob.cpp
    src/printerwidget.cpp
    src/mediaperipheralsdock.cpp
    src/tcpserver.cpp
    src/fastbasicbuildpanel.cpp
    src/fujinetservice.cpp
    src/fujinetprocessmanager.cpp
    src/fujinetbinarymanager.cpp
    src/fujinetwidget.cpp
    src/zipmedia.cpp
    third_party/miniz/miniz.c
)

if(APPLE)
    list(APPEND SOURCES src/macosfullscreen.mm)
else()
    list(APPEND SOURCES src/macosfullscreen_stub.cpp)
endif()

set(HEADERS
    include/mainwindow.h
    include/emulatorwidget.h
    include/crtrenderer.h
    include/atariemulator.h
    $<$<BOOL:${HAVE_SDL2_AUDIO}>:include/unifiedaudiobackend.h>
    $<$<BOOL:${HAVE_SDL2_AUDIO}>:include/sdl2audiobackend.h>
    $<$<BOOL:${HAVE_SDL2_JOYSTICK}>:include/sdl2joystickmanager.h>
    include/toggleswitch.h
    include/settingsdialog.h
    include/configurationprofile.h
    include/configurationprofilemanager.h
    include/profileselectionwidget.h
    include/debuggerwidget.h
    include/diskdrivewidget.h
    include/diskdrawerwidget.h
    include/cassettewidget.h
    include/cartridgewidget.h
    include/joystickswapwidget.h
    include/keycapturebutton.h
    include/keyboardjoystickmap.h
    include/volumeknob.h
    include/printerwidget.h
    include/mediaperipheralsdock.h
    include/tcpserver.h
    include/fastbasicbuildpanel.h
    include/fujinetservice.h
    include/fujinetprocessmanager.h
    include/fujinetbinarymanager.h
    include/fujinetwidget.h
    include/macosfullscreen.h
    include/zipmedia.h
)

# ============================================================================
# STATIC CORE LIBRARY (shared by Fujisan app and test_tcp_commands)
# ============================================================================

set(FUJISAN_CORE_SOURCES ${SOURCES})
list(REMOVE_ITEM FUJISAN_CORE_SOURCES src/main.cpp)

add_library(fujisan_core STATIC ${FUJISAN_CORE_SOURCES} ${HEADERS})
add_dependencies(fujisan_core atari800_external)
set_target_properties(fujisan_core PROPERTIES AUTOMOC ON)

# ============================================================================
# CREATE FUJISAN EXECUTABLE
# ============================================================================

add_executable(${PROJECT_NAME} src/main.cpp)

# Add dependency to ensure atari800 is built before Fujisan
add_dependencies(${PROJECT_NAME} atari800_external)

# Include directories for Fujisan and atari800 headers
target_include_directories(fujisan_core PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/include
    ${CMAKE_BINARY_DIR}/include  # For generated version.h
    ${ATARI800_SOURCE_DIR}/src/libatari800
    ${ATARI800_SOURCE_DIR}/src
    $<$<BOOL:${HAVE_SDL2_AUDIO}>:${SDL2_INCLUDE_DIRS}>
    $<$<BOOL:${HAVE_SDL2_JOYSTICK}>:${SDL2_INCLUDE_DIRS}>
)
target_include_directories(fujisan_core PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/third_party/miniz)

# ============================================================================
# MACOS APP BUNDLE CONFIGURATION
# ============================================================================

if(APPLE)
    # Configure as macOS app bundle
    set_target_properties(${PROJECT_NAME} PROPERTIES
        MACOSX_BUNDLE TRUE
        MACOSX_BUNDLE_INFO_PLIST "${CMAKE_CURRENT_SOURCE_DIR}/Info.plist.in"
        MACOSX_BUNDLE_BUNDLE_NAME "Fujisan"
        MACOSX_BUNDLE_BUNDLE_VERSION "${PROJECT_VERSION}"
        MACOSX_BUNDLE_SHORT_VERSION_STRING "${PROJECT_VERSION}"
        MACOSX_BUNDLE_IDENTIFIER "com.8bitrelics.fujisan"
        MACOSX_BUNDLE_EXECUTABLE_NAME "Fujisan"
        MACOSX_BUNDLE_ICON_FILE "Fujisan.icns"
        MACOSX_BUNDLE_GUI_IDENTIFIER "com.8bitrelics.fujisan"
        MACOSX_BUNDLE_DISPLAY_NAME "Fujisan"
        MACOSX_BUNDLE_INFO_STRING "Fujisan - Modern Atari Emulator"
        MACOSX_BUNDLE_LONG_VERSION_STRING "${PROJECT_VERSION}"
        MACOSX_BUNDLE_COPYRIGHT "Copyright (c) 2025 Paulo Garcia (8bitrelics.com)"
        MACOSX_DEPLOYMENT_TARGET "11.0"
    )
    
    # Copy app icon to bundle
    set(ICON_FILE "${CMAKE_CURRENT_SOURCE_DIR}/Fujisan.icns")
    if(EXISTS ${ICON_FILE})
        set_source_files_properties(${ICON_FILE} PROPERTIES
            MACOSX_PACKAGE_LOCATION "Resources"
        )
        target_sources(${PROJECT_NAME} PRIVATE ${ICON_FILE})
    else()
        message(WARNING "App icon not found: ${ICON_FILE}")
    endif()
endif()

# ============================================================================
# COMPILE DEFINITIONS AND LINKING
# ============================================================================

# Add compile definitions
target_compile_definitions(fujisan_core PRIVATE
    SCREENSHOTS
    # Remove dependency on runtime ATARI800_SRC_PATH
    EMBEDDED_LIBATARI800
    # Enable NetSIO support in Fujisan wrapper code (mirrors libatari800 --enable-netsio).
    # On Linux/macOS netsio.c is used; on Windows netsiowin.c (Winsock2) is used.
    # windows_compat.h sets HAVE_WINDOWS_H so netsio.h takes the correct header branch.
    NETSIO
    $<$<BOOL:${HAVE_SDL2_AUDIO}>:HAVE_SDL2_AUDIO>
    $<$<BOOL:${HAVE_SDL2_JOYSTICK}>:HAVE_SDL2_JOYSTICK>
    # miniz (zip archive reading only); keep its zlib-style names out of the global namespace
    MINIZ_NO_ZLIB_COMPATIBLE_NAMES
    MINIZ_NO_ARCHIVE_WRITING_APIS
    MINIZ_NO_STDIO
)

# Add architecture-specific definitions for macOS
if(APPLE)
    if(CMAKE_OSX_ARCHITECTURES MATCHES "x86_64")
        target_compile_definitions(fujisan_core PRIVATE FUJISAN_X86_64_BUILD)
    endif()
    
    if(CMAKE_OSX_ARCHITECTURES MATCHES "arm64")
        target_compile_definitions(fujisan_core PRIVATE FUJISAN_ARM64_BUILD)
    endif()
endif()

# Link libraries (core). PUBLIC so executables that link fujisan_core (Fujisan, tests) resolve Qt/libatari800.
target_link_libraries(fujisan_core PUBLIC
    libatari800
    Qt5::Core
    Qt5::Widgets
    Qt5::Gui
    Qt5::Multimedia
    Qt5::Network
)
if(UNIX)
    target_link_libraries(fujisan_core PUBLIC -lm)
endif()

# Link SDL2 only if available (for unified audio backend and/or joystick support)
if(HAVE_SDL2_AUDIO OR HAVE_SDL2_JOYSTICK)
    if(TARGET SDL2::SDL2)
        # Windows cross-compilation: SDL2::SDL2 try_compile often fails (SDL2main link order
        # with MinGW), so use fallback directly and skip the test to avoid a noisy warning.
        if(WIN32 AND CMAKE_CROSSCOMPILING)
            set(SDL2_TARGET_WORKS OFF)
        else()
            try_compile(SDL2_TARGET_WORKS
                ${CMAKE_BINARY_DIR}/test_sdl2_target
                ${CMAKE_SOURCE_DIR}/cmake/test_sdl2_target.cpp
                LINK_LIBRARIES SDL2::SDL2
                OUTPUT_VARIABLE SDL2_TARGET_OUTPUT
            )
        endif()

        if(SDL2_TARGET_WORKS)
            message(STATUS "SDL2::SDL2 target linking works")
            target_link_libraries(fujisan_core PUBLIC SDL2::SDL2)
        else()
            if(NOT (WIN32 AND CMAKE_CROSSCOMPILING))
                message(WARNING "SDL2::SDL2 target linking failed, falling back to library paths")
                message(STATUS "SDL2 target test output: ${SDL2_TARGET_OUTPUT}")
            endif()
            # Fallback to direct library linking for cross-compilation or when target test fails
            if(WIN32 AND CMAKE_CROSSCOMPILING)
                find_library(SDL2_FALLBACK_LIB
                    NAMES SDL2 libSDL2.dll.a SDL2.lib libSDL2
                    PATHS /usr/x86_64-w64-mingw32/lib
                          /usr/lib/x86_64-w64-mingw32
                          ${SDL2_LIBRARY_DIRS}
                    NO_DEFAULT_PATH
                )
                if(SDL2_FALLBACK_LIB)
                    message(STATUS "Using SDL2 fallback library: ${SDL2_FALLBACK_LIB} (Windows cross-compile)")
                    target_link_libraries(fujisan_core PUBLIC ${SDL2_FALLBACK_LIB})
                else()
                    message(FATAL_ERROR "SDL2 fallback library not found")
                endif()
            elseif(SDL2_LIBRARIES)
                target_link_libraries(fujisan_core PUBLIC ${SDL2_LIBRARIES})
            endif()
        endif()
    elseif(SDL2_LIBRARIES)
        message(STATUS "Using SDL2_LIBRARIES: ${SDL2_LIBRARIES}")
        target_link_libraries(fujisan_core PUBLIC ${SDL2_LIBRARIES})
    else()
        message(FATAL_ERROR "SDL2 required but not found")
    endif()
endif()

# Platform-specific linking and resources
if(APPLE)
    target_link_libraries(fujisan_core PUBLIC
        "-framework Cocoa"
        "-framework UniformTypeIdentifiers"
    )
elseif(WIN32)
    # Static linking for MinGW to avoid DLL dependencies
    if(CMAKE_CROSSCOMPILING)
        # Force static Qt5 linking
        set(Qt5_USE_STATIC_LIBS ON)
        set(Qt5_USE_STATIC_RUNTIME ON)
        
        # Add static linking flags
        target_link_libraries(fujisan_core PUBLIC
            -static-libgcc
            -static-libstdc++
            -static
            # Windows system libraries needed for static Qt5
            -lws2_32
            -lkernel32
            -luser32
            -lgdi32
            -lwinspool
            -lshell32
            -lole32
            -loleaut32
            -luuid
            -lcomdlg32
            -ladvapi32
            -limm32
            -lwinmm
            -lversion
            -ldwmapi
            -luxtheme
        )
        
        # Additional static linking options - force all linking to be static
        set_target_properties(fujisan_core PROPERTIES
            LINK_FLAGS "-static-libgcc -static-libstdc++ -static -Wl,-Bstatic -Wl,--no-undefined"
        )
    endif()
    # Windows-specific compiler settings to fix SDK compatibility
    target_compile_definitions(fujisan_core PRIVATE
        WIN32_LEAN_AND_MEAN
        NOMINMAX
        _WIN32_WINNT=0x0A00  # Windows 10
        WINVER=0x0A00        # Windows 10
        UNICODE
        _UNICODE
        # Prevent common macro conflicts
        NOSERVICE
        NOMCX
        NOIME
        NOSOUND
        NOKANJI
        NOHELP
        NOPROFILER
        NODEFERWINDOWPOS
        NOMCX
    )
    
    # MSVC-specific compiler options
    if(MSVC)
        target_compile_options(fujisan_core PRIVATE
            /permissive-    # Disable non-conforming code
            /Zc:__cplusplus # Enable __cplusplus macro
            /utf-8          # Specify UTF-8 encoding
        )
    endif()
    
    # Add Windows application icon
    if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/Fujisan.ico")
        # Create Windows resource file for icon
        set(WINDOWS_RC_FILE "${CMAKE_CURRENT_BINARY_DIR}/fujisan_icon.rc")
        file(WRITE ${WINDOWS_RC_FILE} "IDI_ICON1 ICON \"${CMAKE_CURRENT_SOURCE_DIR}/Fujisan.ico\"\n")
        target_sources(${PROJECT_NAME} PRIVATE ${WINDOWS_RC_FILE})
    endif()
endif()

# Application links the static core library (main.cpp only in this target).
target_link_libraries(${PROJECT_NAME} PRIVATE fujisan_core)

# ============================================================================
# TEST SUITE (opt-in via -DBUILD_TESTS=ON)
# ============================================================================

option(BUILD_TESTS "Build the Fujisan test suite" OFF)
if(BUILD_TESTS)
    enable_testing()
    add_subdirectory(tests)
endif()

# ============================================================================
# INSTALL TARGET
# ============================================================================

install(TARGETS ${PROJECT_NAME} DESTINATION bin)

# ============================================================================
# HELPFUL MESSAGES
# ============================================================================

# Print build information
message(STATUS "=== Fujisan Build Configuration ===")
message(STATUS "Project Version: ${PROJECT_VERSION}")
message(STATUS "Qt5 Path: ${CMAKE_PREFIX_PATH}")
message(STATUS "Build Type: ${CMAKE_BUILD_TYPE}")
message(STATUS "libatari800 will be built automatically as external project")
message(STATUS "No ATARI800_SRC_PATH environment variable required")
if(APPLE)
    message(STATUS "macOS app bundle will be created")
    message(STATUS "Bundle ID: com.8bitrelics.fujisan")
endif()
message(STATUS "=====================================")
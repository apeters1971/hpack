cmake_minimum_required(VERSION 3.13)
project(cern-hpack)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# Enable testing
enable_testing()
set_property(GLOBAL PROPERTY CTEST_PARALLEL_LEVEL 1)
set_property(GLOBAL PROPERTY CTEST_PARALLEL_JOBS 1)

# Set version information
set(PROJECT_VERSION_MAJOR 2)
set(PROJECT_VERSION_MINOR 0)
set(PROJECT_VERSION_PATCH 4)
set(PROJECT_VERSION "${PROJECT_VERSION_MAJOR}.${PROJECT_VERSION_MINOR}.${PROJECT_VERSION_PATCH}")

# Add cmake modules path
list(APPEND CMAKE_MODULE_PATH "${CMAKE_CURRENT_SOURCE_DIR}/cmake")

# Find required packages
function(find_package_with_suggestion PACKAGE)
    find_package(${PACKAGE} ${ARGN})
    if(NOT ${PACKAGE}_FOUND)
        if(${PACKAGE} STREQUAL "GTest" AND NOT BUILD_TESTING)
            # Skip GTest requirement if tests are disabled
            return()
        endif()
        message(FATAL_ERROR "\nCould not find ${PACKAGE}. Please run:\n  yum builddep -y rpm/cern-hpack.spec\nin the source directory to install all build dependencies.")
    endif()
    
    # Set up variables for status messages
    if(${PACKAGE} STREQUAL "ZSTD")
        set(ZSTD_INCLUDE_DIRS ${ZSTD_INCLUDE_DIR} PARENT_SCOPE)
        set(ZSTD_LIBRARIES ${ZSTD_LIBRARY} PARENT_SCOPE)
    elseif(${PACKAGE} STREQUAL "LibZip")
        set(LIBZIP_INCLUDE_DIRS ${LIBZIP_INCLUDE_DIR} PARENT_SCOPE)
        set(LIBZIP_LIBRARIES ${LIBZIP_LIBRARY} PARENT_SCOPE)
    elseif(${PACKAGE} STREQUAL "SQLite3")
        set(SQLite3_INCLUDE_DIRS ${SQLite3_INCLUDE_DIR} PARENT_SCOPE)
        set(SQLite3_LIBRARIES ${SQLite3_LIBRARY} PARENT_SCOPE)
    endif()
endfunction()

find_package_with_suggestion(ZSTD REQUIRED)
find_package(LibZip QUIET)
find_package_with_suggestion(SquashfsTools REQUIRED)
find_package_with_suggestion(SQLite3 REQUIRED)
find_package_with_suggestion(ZLIB REQUIRED)

if(BUILD_TESTING)
    find_package_with_suggestion(GTest REQUIRED)
endif()

# Find OpenSSL 3.0
if(EXISTS "/etc/almalinux-release")
    file(STRINGS "/etc/almalinux-release" ALMA_VERSION REGEX "^AlmaLinux release ([0-9]+)")
    string(REGEX REPLACE "^AlmaLinux release ([0-9]+).*" "\\1" ALMA_VERSION "${ALMA_VERSION}")
    if(ALMA_VERSION EQUAL "8")
        # AlmaLinux 8 uses openssl3
        set(OPENSSL_ROOT_DIR "/usr/lib64/openssl3" CACHE PATH "OpenSSL root directory")
        set(OPENSSL_LIBRARIES "/usr/lib64/openssl3/libcrypto.so;/usr/lib64/openssl3/libssl.so" CACHE FILEPATH "OpenSSL libraries")
        set(OPENSSL_INCLUDE_DIR "/usr/include/openssl3" CACHE PATH "OpenSSL include directory")
    else()
        # AlmaLinux 9 and others use openssl
        set(OPENSSL_ROOT_DIR "/usr" CACHE PATH "OpenSSL root directory")
        set(OPENSSL_LIBRARIES "/usr/lib64/libcrypto.so;/usr/lib64/libssl.so" CACHE FILEPATH "OpenSSL libraries")
        set(OPENSSL_INCLUDE_DIR "/usr/include/openssl" CACHE PATH "OpenSSL include directory")
    endif()
else()
    # Default to standard OpenSSL paths
    set(OPENSSL_ROOT_DIR "/usr" CACHE PATH "OpenSSL root directory")
    set(OPENSSL_LIBRARIES "/usr/lib64/libcrypto.so;/usr/lib64/libssl.so" CACHE FILEPATH "OpenSSL libraries")
    set(OPENSSL_INCLUDE_DIR "/usr/include/openssl" CACHE PATH "OpenSSL include directory")
endif()

find_package_with_suggestion(OpenSSL 3.0 REQUIRED)

# Find Go
find_program(GO_EXECUTABLE go)
if(NOT GO_EXECUTABLE)
    message(FATAL_ERROR "\nGo not found. Please run:\n  yum builddep -y rpm/cern-hpack.spec\nin the source directory to install all build dependencies.")
endif()

find_package(PkgConfig REQUIRED)
pkg_check_modules(FUSE3 REQUIRED fuse3)

# Option to build hcryptfs
option(BUILD_HCRYPTFS "Build hcryptfs (gocryptfs) binary" OFF)

# Build squashfs-tools-ng and use it for direct squashfs mode
option(BUILD_SQUASHFS_NG "Build with squashfs-tools-ng for direct squashfs" ON)

# Print dependency information
message(STATUS "Found ZSTD:")
message(STATUS "  includes : ${ZSTD_INCLUDE_DIRS}")
message(STATUS "  libraries: ${ZSTD_LIBRARIES}")

message(STATUS "Found LibZip:")
if(LIBZIP_FOUND)
    message(STATUS "  libraries: ${LIBZIP_LIBRARIES}")
else()
    message(STATUS "  libraries: (not found; rpack still needs libzip)")
endif()

message(STATUS "Found SQLite3:")
message(STATUS "  includes : ${SQLite3_INCLUDE_DIRS}")
message(STATUS "  libraries: ${SQLite3_LIBRARIES}")

message(STATUS "Found SquashFS Tools:")
message(STATUS "  mksquashfs : ${MKSQUASHFS_EXECUTABLE}")
message(STATUS "  unsquashfs: ${UNSQUASHFS_EXECUTABLE}")

message(STATUS "Found Go:")
message(STATUS "  executable: ${GO_EXECUTABLE}")

message(STATUS "Build hcryptfs:")
message(STATUS "  enabled: ${BUILD_HCRYPTFS}")

if(BUILD_SQUASHFS_NG AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/third_party/squashfs-tools-ng/include/simple_writer.h")
    set(HAVE_SQUASHFS_NG 1)
    set(SQFS_NG_ROOT ${CMAKE_CURRENT_SOURCE_DIR}/third_party/squashfs-tools-ng)
    add_subdirectory(cmake/squashfs-tools-ng)
    message(STATUS "squashfs-tools-ng:")
    message(STATUS "  enabled: ON")
else()
    set(HAVE_SQUASHFS_NG 0)
    message(STATUS "squashfs-tools-ng:")
    message(STATUS "  enabled: OFF")
endif()

option(BUILD_MINIZIP_NG "Build with bundled minizip-ng for ZIP I/O" ON)
option(ENABLE_XRDCL_ZIP_IO "Enable XRootD XrdCl storage backend" ON)
option(ENABLE_S3_STORAGE "Enable S3 storage backend (requires libcurl)" ON)

if(BUILD_MINIZIP_NG AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/third_party/minizip-ng/CMakeLists.txt")
    set(_minizip_patch "${CMAKE_CURRENT_SOURCE_DIR}/cmake/patches/minizip-ng-mz_zip_set_comment.patch")
    if(EXISTS "${_minizip_patch}")
        file(READ "${CMAKE_CURRENT_SOURCE_DIR}/third_party/minizip-ng/mz_zip.c" _minizip_mz_zip_c)
        if(NOT _minizip_mz_zip_c MATCHES "Raw entries already carry the final crc")
            find_program(PATCH_EXECUTABLE patch REQUIRED)
            execute_process(
                COMMAND ${PATCH_EXECUTABLE} -p1 -N -r -
                WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/third_party/minizip-ng"
                INPUT_FILE "${_minizip_patch}"
                RESULT_VARIABLE _minizip_patch_result
                ERROR_VARIABLE _minizip_patch_err)
            if(NOT _minizip_patch_result EQUAL 0 AND NOT _minizip_patch_result EQUAL 1)
                message(FATAL_ERROR "Failed to apply minizip-ng patch: ${_minizip_patch_err}")
            endif()
        endif()
    endif()
    set(MZ_ZLIB ON CACHE BOOL "" FORCE)
    set(MZ_COMPAT OFF CACHE BOOL "" FORCE)
    set(MZ_FETCH_LIBS OFF CACHE BOOL "" FORCE)
    set(MZ_BUILD_TESTS OFF CACHE BOOL "" FORCE)
    set(MZ_BUILD_UNIT_TESTS OFF CACHE BOOL "" FORCE)
    set(MZ_BUILD_FUZZ_TESTS OFF CACHE BOOL "" FORCE)
    set(MZ_BZIP2 OFF CACHE BOOL "" FORCE)
    set(MZ_LZMA OFF CACHE BOOL "" FORCE)
    set(MZ_PPMD OFF CACHE BOOL "" FORCE)
    set(MZ_ZSTD OFF CACHE BOOL "" FORCE)
    set(MZ_ICONV OFF CACHE BOOL "" FORCE)
    set(MZ_PKCRYPT OFF CACHE BOOL "" FORCE)
    set(MZ_WZAES OFF CACHE BOOL "" FORCE)
    set(BUILD_SHARED_LIBS OFF CACHE BOOL "" FORCE)
    add_subdirectory(third_party/minizip-ng EXCLUDE_FROM_ALL)
    set(HAVE_MINIZIP_NG 1)
    message(STATUS "minizip-ng:")
    message(STATUS "  enabled: ON")
else()
    set(HAVE_MINIZIP_NG 0)
    message(STATUS "minizip-ng:")
    message(STATUS "  enabled: OFF")
endif()

# Create ziptool library
add_library(ziptool STATIC
    src/content_hash.cc
    src/zip_writer.cc
    src/zip_reader.cc
    src/zip_merger.cc
    src/zip_volumes.cc
    src/zip_io.cc
    src/storage_io.cc
    src/storage_sync.cc
    src/xrdcl_prepare.cc
    src/xrdcl_list.cc
    src/capsule_format.cc
    src/mz_strm_xrdcl.cc
    src/mz_strm_s3.cc
    src/mz_strm_http.cc
    src/s3_client.cc
)

target_include_directories(ziptool
    PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/src
    ${ZSTD_INCLUDE_DIRS}
    ${ZLIB_INCLUDE_DIRS}
)

target_link_libraries(ziptool
    PUBLIC
    ${ZSTD_LIBRARIES}
    ${ZLIB_LIBRARIES}
    OpenSSL::SSL
    OpenSSL::Crypto
)

if(HAVE_MINIZIP_NG)
    target_link_libraries(ziptool PUBLIC MINIZIP::minizip)
    target_compile_definitions(ziptool PUBLIC HAVE_MINIZIP_NG=1)
else()
    message(FATAL_ERROR "minizip-ng is required for ziptool")
endif()

if(ENABLE_XRDCL_ZIP_IO)
    find_package(XrdCl QUIET)
    if(XrdCl_FOUND)
        target_compile_definitions(ziptool PUBLIC HAVE_XRDCL_STORAGE=1 HAVE_XRDCL_ZIP_IO=1)
        target_include_directories(ziptool PRIVATE ${XRDCL_INCLUDE_DIR})
        target_link_libraries(ziptool PRIVATE ${XRDCL_LIBRARY})
        message(STATUS "XrdCl storage backend: ON (${XRDCL_LIBRARY})")
        message(STATUS "  include: ${XRDCL_INCLUDE_DIR}")
    else()
        message(WARNING "XrdCl not found; XrdCl storage backend disabled "
            "(install xrootd-client-devel / xrootd-devel, set -DXRDCL_ROOT=/opt/eos/xrootd, "
            "or use -DENABLE_XRDCL_ZIP_IO=OFF)")
        message(STATUS "XrdCl storage backend: OFF (not found)")
    endif()
else()
    message(STATUS "XrdCl storage backend: OFF")
endif()

find_package(CURL QUIET)
if(CURL_FOUND)
    target_compile_definitions(ziptool PUBLIC HAVE_HTTP_ZIP_IO=1)
    target_include_directories(ziptool PRIVATE ${CURL_INCLUDE_DIRS})
    target_link_libraries(ziptool PRIVATE CURL::libcurl)
    message(STATUS "HTTP ZIP I/O backend: ON")
    if(ENABLE_S3_STORAGE)
        target_compile_definitions(ziptool PUBLIC HAVE_S3_STORAGE=1)
        message(STATUS "S3 storage backend: ON")
    else()
        message(STATUS "S3 storage backend: OFF")
    endif()
else()
    message(STATUS "HTTP ZIP I/O backend: OFF (libcurl not found)")
    if(ENABLE_S3_STORAGE)
        message(WARNING "libcurl not found; S3 storage backend disabled (install libcurl-devel or use -DENABLE_S3_STORAGE=OFF)")
        message(STATUS "S3 storage backend: OFF (not found)")
    else()
        message(STATUS "S3 storage backend: OFF")
    endif()
endif()

option(ENABLE_PACKAGE_SOURCE "Enable tar/rpm streaming sources for hpack" ON)
set(HAVE_PACKAGE_SOURCE FALSE)
if(ENABLE_PACKAGE_SOURCE)
    find_package(LibArchive QUIET)
    if(NOT LibArchive_FOUND)
        find_package(PkgConfig QUIET)
        if(PkgConfig_FOUND)
            pkg_check_modules(LIBARCHIVE QUIET libarchive)
            if(LIBARCHIVE_FOUND)
                set(LibArchive_FOUND TRUE)
                if(NOT TARGET LibArchive::LibArchive)
                    add_library(LibArchive::LibArchive INTERFACE IMPORTED)
                    set_target_properties(LibArchive::LibArchive PROPERTIES
                        INTERFACE_INCLUDE_DIRECTORIES "${LIBARCHIVE_INCLUDE_DIRS}"
                        INTERFACE_LINK_LIBRARIES "${LIBARCHIVE_LIBRARIES}")
                endif()
            endif()
        endif()
    endif()
    if(LibArchive_FOUND)
        set(HAVE_PACKAGE_SOURCE TRUE)
        message(STATUS "Package source mode: ON")
    elseif(ENABLE_PACKAGE_SOURCE)
        message(FATAL_ERROR "libarchive not found; install libarchive-devel or use -DENABLE_PACKAGE_SOURCE=OFF")
    endif()
else()
    message(STATUS "Package source mode: OFF")
endif()

# Add executables
add_executable(hpack src/hpack.cc src/s3_object_mode.cc src/xroot_source_mode.cc src/package_source.cc src/hpack_progress.cc src/sqfs_classic_compat.c)
add_executable(hunpack src/hunpack.cc src/s3_object_mode.cc src/sqfs_classic_compat.c)
add_executable(hmerge src/hmerge.cc src/sqfs_classic_compat.c)
add_executable(hdup src/hdup.cc)
add_executable(hmount src/hmount.cc)
add_executable(hfs src/hfs.cc)
add_executable(hcrypt src/hcrypt.cc)
add_executable(hpackd src/hpackd.cc src/hpackd_config.cc)

set(HPACKCTL_BINARY "${CMAKE_CURRENT_BINARY_DIR}/hpackctl")
set(HPACKCTL_SOURCES
    ${CMAKE_CURRENT_SOURCE_DIR}/go/hpackctl/go.mod
    ${CMAKE_CURRENT_SOURCE_DIR}/go/hpackctl/main.go
    ${CMAKE_CURRENT_SOURCE_DIR}/go/hpackctl/config.go
    ${CMAKE_CURRENT_SOURCE_DIR}/go/hpackctl/sources.go
    ${CMAKE_CURRENT_SOURCE_DIR}/go/hpackctl/jobs.go
    ${CMAKE_CURRENT_SOURCE_DIR}/go/hpackctl/inventory.go
    ${CMAKE_CURRENT_SOURCE_DIR}/go/hpackctl/progress.go
    ${CMAKE_CURRENT_SOURCE_DIR}/go/hpackctl/api.go
    ${CMAKE_CURRENT_SOURCE_DIR}/go/hpackctl/web/embed.go
    ${CMAKE_CURRENT_SOURCE_DIR}/go/hpackctl/web/static/index.html
    ${CMAKE_CURRENT_SOURCE_DIR}/go/hpackctl/web/static/app.js
    ${CMAKE_CURRENT_SOURCE_DIR}/go/hpackctl/web/static/styles.css
)
add_custom_command(
    OUTPUT ${HPACKCTL_BINARY}
    COMMAND ${CMAKE_COMMAND} -E env GOPROXY=off ${GO_EXECUTABLE} build -o ${HPACKCTL_BINARY} .
    WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}/go/hpackctl
    DEPENDS ${HPACKCTL_SOURCES}
    COMMENT "Building hpackctl controller UI"
)
add_custom_target(hpackctl ALL DEPENDS ${HPACKCTL_BINARY})
set(RPACK_LIB_SOURCES
    app/rpack/rpack_lib.cc
    app/rpack/http_file.cc
    app/rpack/raw_serve.cc
    app/rpack/cache_atomic.cc
    app/rpack/server_cache.cc
    src/package_source.cc
)

add_executable(rpack app/rpack/main.cc)
target_sources(rpack PRIVATE
    ${RPACK_LIB_SOURCES}
    app/rpack/fuse_client.cc
)

add_executable(capsule app/capsule/main.cc)
target_sources(capsule PRIVATE ${RPACK_LIB_SOURCES})

add_executable(capsulefs app/capsulefs/main.cc)
target_sources(capsulefs PRIVATE
    ${RPACK_LIB_SOURCES}
    app/rpack/fuse_client.cc
)

# Link libraries
target_link_libraries(hpack 
    PRIVATE 
    pthread
    stdc++fs
    ziptool
    z
    SQLite::SQLite3
    ZLIB::ZLIB
)

if(HAVE_SQUASHFS_NG)
    target_sources(hpack PRIVATE src/sqfs_ng_writer.c)
    target_link_libraries(hpack PRIVATE squashfs_ng::squashfs_ng)
    target_compile_definitions(hpack PRIVATE HAVE_SQUASHFS_NG=1)
    if(UNIX AND NOT APPLE)
        set_source_files_properties(src/sqfs_ng_writer.c PROPERTIES
            COMPILE_DEFINITIONS _GNU_SOURCE)
    endif()
endif()

if(HAVE_PACKAGE_SOURCE)
    target_sources(hpack PRIVATE
        src/hpack_package_mode.cc
        src/package_input.cc)
    target_compile_definitions(hpack PRIVATE HAVE_PACKAGE_SOURCE=1)
    if(TARGET LibArchive::LibArchive)
        target_link_libraries(hpack PRIVATE LibArchive::LibArchive)
    else()
        target_include_directories(hpack PRIVATE ${LibArchive_INCLUDE_DIRS})
        target_link_libraries(hpack PRIVATE ${LibArchive_LIBRARIES})
    endif()
    if(CURL_FOUND)
        target_compile_definitions(hpack PRIVATE HAVE_LIBCURL=1)
        target_link_libraries(hpack PRIVATE CURL::libcurl)
    endif()
endif()

target_link_libraries(hunpack 
    PRIVATE 
    pthread
    stdc++fs
    ziptool
    ZLIB::ZLIB
)

target_link_libraries(hpackd
    PRIVATE
    pthread
    stdc++fs
)

target_link_libraries(hmerge
    PRIVATE
    pthread
    stdc++fs
    ziptool
    SQLite::SQLite3
    ZLIB::ZLIB
)

target_link_libraries(hdup
    PRIVATE
    pthread
    stdc++fs
    ziptool
    ZLIB::ZLIB
)

if(HAVE_SQUASHFS_NG)
    target_sources(hdup PRIVATE src/hdup_sqfs.cc src/sqfs_ng_writer.c src/sqfs_classic_compat.c)
    target_link_libraries(hdup PRIVATE squashfs_ng::squashfs_ng)
    target_compile_definitions(hdup PRIVATE HAVE_SQUASHFS_NG=1)
    if(UNIX AND NOT APPLE)
        set_source_files_properties(src/sqfs_ng_writer.c PROPERTIES
            COMPILE_DEFINITIONS _GNU_SOURCE)
    endif()
endif()

target_sources(hdup PRIVATE src/hdup_apply.cc)

if(HAVE_SQUASHFS_NG)
    add_executable(hpurge src/hpurge.cc)
    target_sources(hpurge PRIVATE src/hdup_sqfs.cc src/sqfs_ng_writer.c src/sqfs_classic_compat.c src/hpurge_apply.cc)
    target_link_libraries(hpurge
        PRIVATE
        pthread
        stdc++fs
        ziptool
        SQLite::SQLite3
        ZLIB::ZLIB
        squashfs_ng::squashfs_ng
    )
    target_compile_definitions(hpurge PRIVATE HAVE_SQUASHFS_NG=1)
    if(UNIX AND NOT APPLE)
        set_source_files_properties(src/sqfs_ng_writer.c PROPERTIES
            COMPILE_DEFINITIONS _GNU_SOURCE)
    endif()
endif()

target_link_libraries(hmount
    PRIVATE
    pthread
    stdc++fs
    ziptool
)

target_link_libraries(hfs
    PRIVATE
    pthread
    ziptool
    ${FUSE3_LIBRARIES}
)

target_include_directories(hfs
    PRIVATE
    ${FUSE3_INCLUDE_DIRS}
)

if(CMAKE_CXX_COMPILER_ID STREQUAL "AppleClang" OR CMAKE_CXX_COMPILER_ID STREQUAL "Clang")
    target_link_libraries(hfs PRIVATE c++fs)
elseif(CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
    target_link_libraries(hfs PRIVATE stdc++fs)
endif()

target_link_libraries(hcrypt
    PRIVATE
    pthread
    stdc++fs
    OpenSSL::Crypto
)

target_link_libraries(rpack
    PRIVATE
    pthread
    ${FUSE3_LIBRARIES}
    ${ZSTD_LIBRARIES}
    ziptool
)

target_link_libraries(capsule
    PRIVATE
    pthread
    ${ZSTD_LIBRARIES}
    ziptool
)

target_link_libraries(capsulefs
    PRIVATE
    pthread
    ${FUSE3_LIBRARIES}
    ${ZSTD_LIBRARIES}
    ziptool
)

target_include_directories(rpack
    PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src
    ${CMAKE_CURRENT_SOURCE_DIR}/third_party
    ${CMAKE_CURRENT_SOURCE_DIR}/app/rpack
    ${FUSE3_INCLUDE_DIRS}
    ${ZSTD_INCLUDE_DIRS}
)

target_include_directories(capsule
    PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src
    ${CMAKE_CURRENT_SOURCE_DIR}/third_party
    ${CMAKE_CURRENT_SOURCE_DIR}/app/rpack
    ${ZSTD_INCLUDE_DIRS}
)

target_include_directories(capsulefs
    PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src
    ${CMAKE_CURRENT_SOURCE_DIR}/third_party
    ${CMAKE_CURRENT_SOURCE_DIR}/app/rpack
    ${FUSE3_INCLUDE_DIRS}
    ${ZSTD_INCLUDE_DIRS}
)

if(LIBZIP_FOUND)
    message(STATUS "rpack: libzip no longer required (remote ZIP uses minizip HTTP ranges)")
endif()

if(CMAKE_CXX_COMPILER_ID STREQUAL "AppleClang" OR CMAKE_CXX_COMPILER_ID STREQUAL "Clang")
    target_link_libraries(rpack PRIVATE c++fs)
    target_link_libraries(capsule PRIVATE c++fs)
    target_link_libraries(capsulefs PRIVATE c++fs)
elseif(CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
    target_link_libraries(rpack PRIVATE stdc++fs)
    target_link_libraries(capsule PRIVATE stdc++fs)
    target_link_libraries(capsulefs PRIVATE stdc++fs)
endif()

# Add configuration checks
if(NOT MKSQUASHFS_EXECUTABLE)
    message(FATAL_ERROR "mksquashfs not found. Please install squashfs-tools.")
endif()

if(NOT UNSQUASHFS_EXECUTABLE)
    message(FATAL_ERROR "unsquashfs not found. Please install squashfs-tools.")
endif()

# Configure a header file to pass CMake settings to source code
configure_file(
    "${CMAKE_CURRENT_SOURCE_DIR}/cmake/config.h.in"
    "${CMAKE_CURRENT_BINARY_DIR}/config.h"
)

# Set installation paths (minizip-ng may leave GNUInstallDirs cache entries empty)
include(GNUInstallDirs)
if(NOT CMAKE_INSTALL_BINDIR)
    set(CMAKE_INSTALL_BINDIR "bin" CACHE PATH "User executables (binary)" FORCE)
endif()
if(NOT CMAKE_INSTALL_LIBDIR)
    set(CMAKE_INSTALL_LIBDIR "lib64" CACHE PATH "Object code libraries (lib64)" FORCE)
endif()
if(NOT CMAKE_INSTALL_MANDIR)
    set(CMAKE_INSTALL_MANDIR "${CMAKE_INSTALL_DATAROOTDIR}/man" CACHE PATH "Man documentation (share/man)" FORCE)
endif()

# Add gocryptfs build target
set(GOCRYPTFS_BINARY "${CMAKE_CURRENT_SOURCE_DIR}/gocryptfs/gocryptfs")
set(HCRYPTFS_BINARY "${CMAKE_CURRENT_BINARY_DIR}/hcryptfs")

if(BUILD_HCRYPTFS)
    add_custom_command(
        OUTPUT ${GOCRYPTFS_BINARY}
        COMMAND ${GO_EXECUTABLE} build -tags 'without_openssl'
        WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}/gocryptfs
        COMMENT "Building gocryptfs binary"
    )

    add_custom_command(
        OUTPUT ${HCRYPTFS_BINARY}
        COMMAND ${CMAKE_COMMAND} -E copy ${GOCRYPTFS_BINARY} ${HCRYPTFS_BINARY}
        DEPENDS ${GOCRYPTFS_BINARY}
        COMMENT "Copying gocryptfs binary to build directory as hcryptfs"
    )

    add_custom_target(gocryptfs_build
        DEPENDS ${HCRYPTFS_BINARY}
    )

    # Make main targets depend on gocryptfs
    add_dependencies(hpack gocryptfs_build)
    add_dependencies(hunpack gocryptfs_build)
    add_dependencies(hmount gocryptfs_build)
    add_dependencies(hcrypt gocryptfs_build)

    # Install hcryptfs binary
    install(FILES ${HCRYPTFS_BINARY}
        DESTINATION ${CMAKE_INSTALL_BINDIR}
        RENAME hcryptfs
        PERMISSIONS OWNER_READ OWNER_WRITE OWNER_EXECUTE GROUP_READ GROUP_EXECUTE WORLD_READ WORLD_EXECUTE
    )
endif()

# Install targets
install(TARGETS hpack hunpack hmerge hdup hmount hfs hcrypt rpack capsule capsulefs hpackd
    RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
)

install(PROGRAMS ${HPACKCTL_BINARY}
    DESTINATION ${CMAKE_INSTALL_BINDIR}
    RENAME hpackctl
)

if(HAVE_SQUASHFS_NG)
    install(TARGETS hpurge RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
endif()

install(TARGETS ziptool
    LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
)

# Install man pages
install(FILES
    man/hpack.1
    man/hunpack.1
    man/hmerge.1
    man/hmount.1
    man/hfs.1
    man/hcrypt.1
    man/hpackd.1
    man/hpackctl.1
    man/rpack.1
    man/capsule.1
    man/capsulefs.1
    DESTINATION ${CMAKE_INSTALL_MANDIR}/man1
    PERMISSIONS OWNER_READ GROUP_READ WORLD_READ
)

install(FILES
    config/hpackd.conf.example
    config/hpackd.conf.local.example
    config/hpackd.conf.multi-user.example
    config/hpackd.conf.remote-eos.example
    config/hpackd.conf.s3.example
    config/hpackd.conf.tuning.example
    DESTINATION ${CMAKE_INSTALL_DATADIR}/doc/cern-hpack)

install(FILES
    systemd/hpackd.service
    systemd/hpackd.timer
    systemd/hpackctl.service
    DESTINATION ${CMAKE_INSTALL_DATADIR}/systemd/system)

# Compress man pages after installation
install(CODE "
    set(_mandir \"${CMAKE_INSTALL_MANDIR}\")
    if(IS_ABSOLUTE _mandir)
        if(DEFINED ENV{DESTDIR})
            set(MAN_DIR \"\$ENV{DESTDIR}\${_mandir}/man1\")
        else()
            set(MAN_DIR \"\${_mandir}/man1\")
        endif()
    else()
        if(DEFINED ENV{DESTDIR})
            set(MAN_DIR \"\$ENV{DESTDIR}${CMAKE_INSTALL_PREFIX}/\${_mandir}/man1\")
        else()
            set(MAN_DIR \"${CMAKE_INSTALL_PREFIX}/\${_mandir}/man1\")
        endif()
    endif()
    execute_process(
        COMMAND gzip -f \"\${MAN_DIR}/hpack.1\"
        COMMAND gzip -f \"\${MAN_DIR}/hunpack.1\"
        COMMAND gzip -f \"\${MAN_DIR}/hmerge.1\"
        COMMAND gzip -f \"\${MAN_DIR}/hmount.1\"
        COMMAND gzip -f \"\${MAN_DIR}/hfs.1\"
        COMMAND gzip -f \"\${MAN_DIR}/hcrypt.1\"
        COMMAND gzip -f \"\${MAN_DIR}/hpackd.1\"
        COMMAND gzip -f \"\${MAN_DIR}/hpackctl.1\"
        COMMAND gzip -f \"\${MAN_DIR}/rpack.1\"
        COMMAND gzip -f \"\${MAN_DIR}/capsule.1\"
        COMMAND gzip -f \"\${MAN_DIR}/capsulefs.1\"
    )
")

# RPM packaging
set(CPACK_GENERATOR "RPM")
set(CPACK_PACKAGE_NAME "cern-hpack")
set(CPACK_PACKAGE_VERSION ${PROJECT_VERSION})
set(CPACK_PACKAGE_RELEASE 1)
set(CPACK_PACKAGE_VENDOR "CERN")
set(CPACK_PACKAGE_DESCRIPTION_SUMMARY "CERN Home Directory Backup Tool")
set(CPACK_PACKAGE_DESCRIPTION "A tool for creating sparse backups of home directories with compression and incremental backup support. The backup consists of a SquashFS image containing the directory structure and small files, a ZIP archive storing files above a configurable minimum size, a deletion list tracking removed files, and a SQLite database storing recursive ctime values for fast incremental scans.")
set(CPACK_RPM_PACKAGE_LICENSE "GPLv3")
set(CPACK_RPM_PACKAGE_GROUP "Applications/System")
set(CPACK_RPM_PACKAGE_URL "https://github.com/cern-fts/hpack")
set(CPACK_RPM_PACKAGE_REQUIRES "squashfs-tools, squashfuse, fuse3, libzip, libzstd, sqlite, zstd, libcurl, libarchive, xrootd-client")
set(CPACK_RPM_CHANGELOG_FILE "${CMAKE_CURRENT_SOURCE_DIR}/rpm/changelog")
set(CPACK_RPM_SPEC_MORE_DEFINE "%define _build_id_links none")

# Set installation prefix for RPM builds
if(DEFINED ENV{DESTDIR})
    set(CMAKE_INSTALL_PREFIX "/usr")
    message(STATUS "Setting CMAKE_INSTALL_PREFIX to /usr for RPM build")
    message(STATUS "DESTDIR is set to $ENV{DESTDIR}")
endif()

include(CPack)

# Add custom targets for RPM building
add_custom_target(check-deps
    COMMAND dnf install -y cmake gcc-c++ pkgconfig fuse3-devel libzip-devel zstd-devel sqlite-devel squashfs-tools xz-devel libcurl-devel xrootd-client-devel
    COMMENT "Installing build dependencies"
)

add_custom_target(dist
    COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/scripts/make-dist-tarball.sh ${PROJECT_NAME} ${PROJECT_VERSION} ${CMAKE_CURRENT_BINARY_DIR}
    WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}
    COMMENT "Creating source tarball with submodules"
)

add_custom_target(rpm
    COMMAND mkdir -p ${CMAKE_CURRENT_SOURCE_DIR}/rpmbuild/SOURCES
    COMMAND mv ${CMAKE_CURRENT_BINARY_DIR}/${PROJECT_NAME}-${PROJECT_VERSION}.tar.gz ${CMAKE_CURRENT_SOURCE_DIR}/rpmbuild/SOURCES/
    COMMAND rpmbuild -ba --define "_topdir ${CMAKE_CURRENT_SOURCE_DIR}/rpmbuild" ${CMAKE_CURRENT_SOURCE_DIR}/rpm/cern-hpack.spec
    WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}
    COMMENT "Building binary and source RPM packages"
    DEPENDS dist
)

add_custom_target(srpm
    COMMAND mkdir -p ${CMAKE_CURRENT_SOURCE_DIR}/rpmbuild/SOURCES
    COMMAND mv ${CMAKE_CURRENT_BINARY_DIR}/${PROJECT_NAME}-${PROJECT_VERSION}.tar.gz ${CMAKE_CURRENT_SOURCE_DIR}/rpmbuild/SOURCES/
    COMMAND rpmbuild -bs --define "_topdir ${CMAKE_CURRENT_SOURCE_DIR}/rpmbuild" ${CMAKE_CURRENT_SOURCE_DIR}/rpm/cern-hpack.spec
    WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}
    COMMENT "Building source RPM package"
    DEPENDS dist
)

# Add custom clean target
add_custom_target(clean-all
    COMMAND rm -rf ${CMAKE_CURRENT_SOURCE_DIR}/rpmbuild
    COMMAND ${CMAKE_COMMAND} -E remove_directory ${CMAKE_CURRENT_BINARY_DIR}
    COMMAND ${CMAKE_COMMAND} -E remove ${CMAKE_CURRENT_BINARY_DIR}/${PROJECT_NAME}-${PROJECT_VERSION}.tar.gz
    COMMAND ${CMAKE_COMMAND} -E remove ${GOCRYPTFS_BINARY}
    COMMAND ${CMAKE_COMMAND} -E remove ${HCRYPTFS_BINARY}
    COMMENT "Cleaning build and rpmbuild directories"
)

# Override the default clean target
set_property(DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR} PROPERTY
    ADDITIONAL_CLEAN_FILES
    "${CMAKE_CURRENT_SOURCE_DIR}/rpmbuild"
    "${CMAKE_CURRENT_BINARY_DIR}/${PROJECT_NAME}-${PROJECT_VERSION}.tar.gz"
    "${GOCRYPTFS_BINARY}"
    "${HCRYPTFS_BINARY}"
)

# Print debug information
message(STATUS "CMAKE_INSTALL_PREFIX: ${CMAKE_INSTALL_PREFIX}")
message(STATUS "CMAKE_INSTALL_BINDIR: ${CMAKE_INSTALL_BINDIR}")
message(STATUS "CMAKE_INSTALL_LIBDIR: ${CMAKE_INSTALL_LIBDIR}")
message(STATUS "CMAKE_INSTALL_MANDIR: ${CMAKE_INSTALL_MANDIR}")
message(STATUS "CMAKE_CURRENT_SOURCE_DIR: ${CMAKE_CURRENT_SOURCE_DIR}")
message(STATUS "CMAKE_CURRENT_BINARY_DIR: ${CMAKE_CURRENT_BINARY_DIR}")

# Add subdirectories
add_subdirectory(test)

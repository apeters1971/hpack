# Find LibZip library and include paths
# This module defines:
# LIBZIP_INCLUDE_DIRS - where to find zip.h
# LIBZIP_LIBRARIES - List of libraries when using libzip
# LIBZIP_FOUND - True if libzip found

find_path(LIBZIP_INCLUDE_DIR
    NAMES zip.h
    PATHS
        /usr/include
        /usr/local/include
        /opt/local/include
)

find_library(LIBZIP_LIBRARY
    NAMES zip libzip
    PATHS
        /usr/lib
        /usr/lib64
        /usr/local/lib
        /usr/local/lib64
        /opt/local/lib
)

include(FindPackageHandleStandardArgs)
find_package_handle_standard_args(LibZip
    REQUIRED_VARS 
        LIBZIP_LIBRARY
        LIBZIP_INCLUDE_DIR
)

if(LIBZIP_FOUND)
    set(LIBZIP_LIBRARIES ${LIBZIP_LIBRARY})
    set(LIBZIP_INCLUDE_DIRS ${LIBZIP_INCLUDE_DIR})

    include(CheckSymbolExists)
    set(CMAKE_REQUIRED_INCLUDES ${LIBZIP_INCLUDE_DIR})
    set(CMAKE_REQUIRED_LIBRARIES ${LIBZIP_LIBRARY})
    check_symbol_exists(zip_source_zip_file "zip.h" HAVE_ZIP_SOURCE_ZIP_FILE)
    unset(CMAKE_REQUIRED_INCLUDES)
    unset(CMAKE_REQUIRED_LIBRARIES)
endif()
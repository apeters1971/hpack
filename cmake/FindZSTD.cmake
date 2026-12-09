# Find ZSTD library and include paths
# This module defines:
# ZSTD_INCLUDE_DIRS - where to find zstd.h
# ZSTD_LIBRARIES - List of libraries when using zstd
# ZSTD_FOUND - True if zstd found

find_path(ZSTD_INCLUDE_DIR
    NAMES zstd.h
    PATHS
        /usr/include
        /usr/local/include
        /opt/local/include
)

find_library(ZSTD_LIBRARY
    NAMES zstd libzstd
    PATHS
        /usr/lib
        /usr/lib64
        /usr/local/lib
        /usr/local/lib64
        /opt/local/lib
)

include(FindPackageHandleStandardArgs)
find_package_handle_standard_args(ZSTD
    REQUIRED_VARS 
        ZSTD_LIBRARY
        ZSTD_INCLUDE_DIR
)

if(ZSTD_FOUND)
    set(ZSTD_LIBRARIES ${ZSTD_LIBRARY})
    set(ZSTD_INCLUDE_DIRS ${ZSTD_INCLUDE_DIR})
endif() 
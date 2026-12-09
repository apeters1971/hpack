# Find XRootD XrdCl client library.
#
# Defines:
#   XRDCL_FOUND
#   XRDCL_INCLUDE_DIR  - directory containing XrdCl/XrdClFile.hh
#   XRDCL_LIBRARY      - libXrdCl

if(XRDCL_ROOT)
    set(_XRDCL_INCLUDE_HINTS
        ${XRDCL_ROOT}/include
        ${XRDCL_ROOT}/include/xrootd)
    set(_XRDCL_LIBRARY_HINTS
        ${XRDCL_ROOT}/lib64
        ${XRDCL_ROOT}/lib)
endif()

set(_XRDCL_INCLUDE_HINTS
    ${_XRDCL_INCLUDE_HINTS}
    /opt/eos/xrootd/include
    /usr/include/xrootd
    /opt/xrootd/include
    /usr/include
    /usr/local/include)

set(_XRDCL_LIBRARY_HINTS
    ${_XRDCL_LIBRARY_HINTS}
    /opt/eos/xrootd/lib64
    /opt/eos/xrootd/lib
    /usr/lib64
    /usr/lib
    /opt/xrootd/lib64
    /opt/xrootd/lib
    /usr/local/lib64
    /usr/local/lib)

find_path(XRDCL_INCLUDE_DIR
    NAMES XrdCl/XrdClFile.hh
    HINTS ${_XRDCL_INCLUDE_HINTS}
    PATH_SUFFIXES xrootd
    ENV CPATH)

find_library(XRDCL_LIBRARY
    NAMES XrdCl
    HINTS ${_XRDCL_LIBRARY_HINTS}
    ENV LD_LIBRARY_PATH)

include(FindPackageHandleStandardArgs)
find_package_handle_standard_args(XrdCl
    DEFAULT_MSG
    XRDCL_LIBRARY
    XRDCL_INCLUDE_DIR)

mark_as_advanced(XRDCL_INCLUDE_DIR XRDCL_LIBRARY)

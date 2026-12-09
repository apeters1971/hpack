if(NOT SQFS_NG_ROOT)
    message(FATAL_ERROR "SQFS_NG_ROOT must be set before adding cmake/squashfs-tools-ng")
endif()

set(SQFS_NG_INCLUDE ${SQFS_NG_ROOT}/include)

find_package(Threads REQUIRED)
find_package(ZLIB REQUIRED)
if(NOT ZSTD_LIBRARIES)
    find_library(ZSTD_LIBRARY NAMES zstd)
    find_path(ZSTD_INCLUDE_DIR NAMES zstd.h)
    if(ZSTD_LIBRARY AND ZSTD_INCLUDE_DIR)
        set(ZSTD_LIBRARIES ${ZSTD_LIBRARY})
        set(ZSTD_INCLUDE_DIRS ${ZSTD_INCLUDE_DIR})
    endif()
endif()

find_package(PkgConfig QUIET)
if(PkgConfig_FOUND)
    pkg_check_modules(LIBLZMA liblzma)
endif()

if(ZSTD_LIBRARIES)
    set(WITH_ZSTD 1)
endif()
set(WITH_GZIP 1)
if(LIBLZMA_FOUND)
    set(WITH_XZ 1)
endif()

include(CheckSymbolExists)
if(UNIX AND NOT APPLE)
    set(CMAKE_REQUIRED_DEFINITIONS -D_GNU_SOURCE)
endif()
check_symbol_exists(sched_getaffinity "sched.h" HAVE_SCHED_GETAFFINITY)
check_symbol_exists(strchrnul "string.h" HAVE_STRCHRNUL)
unset(CMAKE_REQUIRED_DEFINITIONS)

configure_file(
    ${CMAKE_SOURCE_DIR}/cmake/squashfs_ng_config.h.in
    ${CMAKE_CURRENT_BINARY_DIR}/config.h
    @ONLY
)

set(SQFS_NG_INCLUDES
    ${SQFS_NG_INCLUDE}
    ${CMAKE_CURRENT_BINARY_DIR}
    ${ZLIB_INCLUDE_DIRS}
)

if(WITH_XZ)
    list(APPEND SQFS_NG_INCLUDES ${LIBLZMA_INCLUDE_DIRS})
endif()
if(WITH_ZSTD)
    list(APPEND SQFS_NG_INCLUDES ${ZSTD_INCLUDE_DIRS})
endif()

set(SQFS_NG_SOURCES
    ${SQFS_NG_ROOT}/lib/compat/src/chdir.c
    ${SQFS_NG_ROOT}/lib/compat/src/fnmatch.c
    ${SQFS_NG_ROOT}/lib/compat/src/getopt.c
    ${SQFS_NG_ROOT}/lib/compat/src/getopt_long.c
    ${SQFS_NG_ROOT}/lib/compat/src/getsubopt.c
    ${SQFS_NG_ROOT}/lib/compat/src/mockups.c
    ${SQFS_NG_ROOT}/lib/compat/src/path_to_windows.c
    ${SQFS_NG_ROOT}/lib/compat/src/strchrnul.c
    ${SQFS_NG_ROOT}/lib/compat/src/strndup.c
    ${SQFS_NG_ROOT}/lib/compat/src/w32_perror.c
    ${SQFS_NG_ROOT}/lib/compat/src/w32_stdio.c
    ${SQFS_NG_ROOT}/lib/compat/src/w32_wmain.c
    ${SQFS_NG_ROOT}/lib/util/src/alloc.c
    ${SQFS_NG_ROOT}/lib/util/src/array.c
    ${SQFS_NG_ROOT}/lib/util/src/base64_decode.c
    ${SQFS_NG_ROOT}/lib/util/src/canonicalize_name.c
    ${SQFS_NG_ROOT}/lib/util/src/file_cmp.c
    ${SQFS_NG_ROOT}/lib/util/src/filename_sane.c
    ${SQFS_NG_ROOT}/lib/util/src/get_line.c
    ${SQFS_NG_ROOT}/lib/util/src/hash_table.c
    ${SQFS_NG_ROOT}/lib/util/src/hex_decode.c
    ${SQFS_NG_ROOT}/lib/util/src/is_memory_zero.c
    ${SQFS_NG_ROOT}/lib/util/src/mkdir_p.c
    ${SQFS_NG_ROOT}/lib/util/src/parse_int.c
    ${SQFS_NG_ROOT}/lib/util/src/rbtree.c
    ${SQFS_NG_ROOT}/lib/util/src/source_date_epoch.c
    ${SQFS_NG_ROOT}/lib/util/src/split_line.c
    ${SQFS_NG_ROOT}/lib/util/src/str_table.c
    ${SQFS_NG_ROOT}/lib/util/src/strlist.c
    ${SQFS_NG_ROOT}/lib/util/src/threadpool.c
    ${SQFS_NG_ROOT}/lib/util/src/xxhash.c
    ${SQFS_NG_ROOT}/lib/fstree/src/fstree.c
    ${SQFS_NG_ROOT}/lib/fstree/src/get_path.c
    ${SQFS_NG_ROOT}/lib/fstree/src/hardlink.c
    ${SQFS_NG_ROOT}/lib/fstree/src/post_process.c
    ${SQFS_NG_ROOT}/lib/fstree/src/stats.c
    ${SQFS_NG_ROOT}/lib/common/src/compress.c
    ${SQFS_NG_ROOT}/lib/common/src/comp_opt.c
    ${SQFS_NG_ROOT}/lib/common/src/dir_tree.c
    ${SQFS_NG_ROOT}/lib/common/src/dir_tree_iterator.c
    ${SQFS_NG_ROOT}/lib/common/src/fstree_cli.c
    ${SQFS_NG_ROOT}/lib/common/src/parse_size.c
    ${SQFS_NG_ROOT}/lib/common/src/perror.c
    ${SQFS_NG_ROOT}/lib/common/src/print_size.c
    ${SQFS_NG_ROOT}/lib/common/src/print_version.c
    ${SQFS_NG_ROOT}/lib/common/src/read_tree.c
    ${SQFS_NG_ROOT}/lib/common/src/stream.c
    ${SQFS_NG_ROOT}/lib/common/src/writer/cleanup.c
    ${SQFS_NG_ROOT}/lib/common/src/writer/finish.c
    ${SQFS_NG_ROOT}/lib/common/src/writer/init.c
    ${SQFS_NG_ROOT}/lib/common/src/writer/serialize_fstree.c
    ${SQFS_NG_ROOT}/lib/sqfs/src/block_processor/backend.c
    ${SQFS_NG_ROOT}/lib/sqfs/src/block_processor/block_processor.c
    ${SQFS_NG_ROOT}/lib/sqfs/src/block_processor/frontend.c
    ${SQFS_NG_ROOT}/lib/sqfs/src/block_processor/ostream.c
    ${SQFS_NG_ROOT}/lib/sqfs/src/block_writer.c
    ${SQFS_NG_ROOT}/lib/sqfs/src/comp/compressor.c
    ${SQFS_NG_ROOT}/lib/sqfs/src/data_reader.c
    ${SQFS_NG_ROOT}/lib/sqfs/src/dir_entry.c
    ${SQFS_NG_ROOT}/lib/sqfs/src/dir_iterator.c
    ${SQFS_NG_ROOT}/lib/sqfs/src/dir_reader.c
    ${SQFS_NG_ROOT}/lib/sqfs/src/dir_writer.c
    ${SQFS_NG_ROOT}/lib/sqfs/src/frag_table.c
    ${SQFS_NG_ROOT}/lib/sqfs/src/id_table.c
    ${SQFS_NG_ROOT}/lib/sqfs/src/inode.c
    ${SQFS_NG_ROOT}/lib/sqfs/src/io/dir_hl.c
    ${SQFS_NG_ROOT}/lib/sqfs/src/io/dir_rec.c
    ${SQFS_NG_ROOT}/lib/sqfs/src/io/dir_unix.c
    ${SQFS_NG_ROOT}/lib/sqfs/src/io/file.c
    ${SQFS_NG_ROOT}/lib/sqfs/src/io/istream.c
    ${SQFS_NG_ROOT}/lib/sqfs/src/io/ostream.c
    ${SQFS_NG_ROOT}/lib/sqfs/src/io/stream_api.c
    ${SQFS_NG_ROOT}/lib/sqfs/src/io/unix.c
    ${SQFS_NG_ROOT}/lib/sqfs/src/meta_reader.c
    ${SQFS_NG_ROOT}/lib/sqfs/src/meta_writer.c
    ${SQFS_NG_ROOT}/lib/sqfs/src/misc.c
    ${SQFS_NG_ROOT}/lib/sqfs/src/read_inode.c
    ${SQFS_NG_ROOT}/lib/sqfs/src/read_super.c
    ${SQFS_NG_ROOT}/lib/sqfs/src/read_table.c
    ${SQFS_NG_ROOT}/lib/sqfs/src/readdir.c
    ${SQFS_NG_ROOT}/lib/sqfs/src/super.c
    ${SQFS_NG_ROOT}/lib/sqfs/src/write_inode.c
    ${SQFS_NG_ROOT}/lib/sqfs/src/write_super.c
    ${SQFS_NG_ROOT}/lib/sqfs/src/write_table.c
    ${SQFS_NG_ROOT}/lib/sqfs/src/xattr/xattr.c
    ${SQFS_NG_ROOT}/lib/sqfs/src/xattr/xattr_reader.c
    ${SQFS_NG_ROOT}/lib/sqfs/src/xattr/xattr_writer.c
    ${SQFS_NG_ROOT}/lib/sqfs/src/xattr/xattr_writer_flush.c
    ${SQFS_NG_ROOT}/lib/sqfs/src/xattr/xattr_writer_record.c
)

if(WITH_GZIP)
    list(APPEND SQFS_NG_SOURCES ${SQFS_NG_ROOT}/lib/sqfs/src/comp/gzip.c)
endif()
if(WITH_XZ)
    list(APPEND SQFS_NG_SOURCES
        ${SQFS_NG_ROOT}/lib/sqfs/src/comp/lzma.c
        ${SQFS_NG_ROOT}/lib/sqfs/src/comp/xz.c
    )
endif()
if(WITH_ZSTD)
    list(APPEND SQFS_NG_SOURCES ${SQFS_NG_ROOT}/lib/sqfs/src/comp/zstd.c)
endif()

add_library(squashfs_ng STATIC ${SQFS_NG_SOURCES})
add_library(squashfs_ng::squashfs_ng ALIAS squashfs_ng)

# zlib's z_stream.next_in is non-const on older headers; upstream gzip.c triggers
# -Wdiscarded-qualifiers when assigning a const input buffer.
if(CMAKE_C_COMPILER_ID MATCHES "GNU|Clang")
    set_source_files_properties(
        ${SQFS_NG_ROOT}/lib/sqfs/src/comp/gzip.c
        PROPERTIES COMPILE_OPTIONS "-Wno-discarded-qualifiers")
endif()

target_include_directories(squashfs_ng
    PUBLIC
        ${SQFS_NG_INCLUDES}
    PRIVATE
        ${SQFS_NG_ROOT}/lib/sqfs/src/block_processor
        ${SQFS_NG_ROOT}/lib/sqfs/src/comp
        ${SQFS_NG_ROOT}/lib/sqfs/src/xattr
)

if(UNIX AND NOT APPLE)
    target_compile_definitions(squashfs_ng PRIVATE _GNU_SOURCE)
endif()
target_compile_definitions(squashfs_ng PRIVATE NO_CUSTOM_ALLOC)

target_link_libraries(squashfs_ng
    PUBLIC
        Threads::Threads
        ZLIB::ZLIB
)

if(WITH_XZ)
    target_link_libraries(squashfs_ng PUBLIC ${LIBLZMA_LIBRARIES})
endif()
if(WITH_ZSTD)
    target_link_libraries(squashfs_ng PUBLIC ${ZSTD_LIBRARIES})
endif()

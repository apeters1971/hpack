#pragma once

#include <stddef.h>
#include <cstdint>

#ifdef __cplusplus
extern "C" {
#endif

typedef int (*hdup_sqfs_file_cb)(void* user, const char* path, uint64_t size, uint64_t xxh64);

// Hash regular files stored in SquashFS (below min_size when min_size > 0).
// Skips sparse placeholder files (size >= min_size when min_size > 0).
int hdup_sqfs_hash_files(const char* sqsh_path, uint64_t min_size_bytes,
                         hdup_sqfs_file_cb callback, void* user);

typedef int (*hdup_sqfs_path_cb)(void* user, const char* path, uint64_t size, int is_dir);

typedef void (*hdup_sqfs_progress_fn)(size_t done, size_t total, void* user);

// List all paths in archive.sqsh (including sparse placeholders).
int hdup_sqfs_list_paths(const char* sqsh_path, hdup_sqfs_path_cb callback, void* user);

// Rewrite archive.sqsh, dropping paths listed in omit_paths (and their descendants).
int hdup_sqfs_omit_paths(const char* source_sqsh,
                         const char* output_sqsh,
                         uint64_t min_size_bytes,
                         const char** omit_paths,
                         size_t omit_count,
                         unsigned int num_threads,
                         int zstd_level,
                         hdup_sqfs_progress_fn progress_fn,
                         void* progress_user,
                         size_t* out_paths_removed);

typedef struct {
    const char* alias_path;
    const char* canonical_path;
} hdup_sqfs_hardlink_spec;

// Rewrite archive.sqsh in-process: mirror the source image and replace duplicate
// payload paths with hard links to their canonical paths.
// Returns 0 on success, non-zero on failure.
// hardlinks lists alias paths to rewrite as hard links. resolve_links supplies the
// full SquashFS alias map used to follow canonical chains (may equal hardlinks).
// progress_fn is optional; called while packing file data from the source image.
int hdup_sqfs_rewrite(const char* source_sqsh,
                      const char* output_sqsh,
                      uint64_t min_size_bytes,
                      const hdup_sqfs_hardlink_spec* hardlinks,
                      size_t hardlink_count,
                      const hdup_sqfs_hardlink_spec* resolve_links,
                      size_t resolve_link_count,
                      unsigned int num_threads,
                      int zstd_level,
                      hdup_sqfs_progress_fn progress_fn,
                      void* progress_user,
                      size_t* out_hardlinks_applied);

#ifdef __cplusplus
}
#endif

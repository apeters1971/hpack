#pragma once

#include <stddef.h>
#include <stdint.h>

struct stat;

#ifdef __cplusplus
extern "C" {
#endif

typedef struct sqfs_ng_session sqfs_ng_session;

typedef enum {
    SQFS_NG_KIND_DIR = 0,
    SQFS_NG_KIND_FILE,
    SQFS_NG_KIND_SYMLINK,
    SQFS_NG_KIND_SPECIAL,
    SQFS_NG_KIND_HARDLINK,
} sqfs_ng_entry_kind;

// Begin writing archive.sqsh; entries are added during the source tree walk.
// Returns 0 on success, non-zero on failure.
int sqfs_ng_session_begin(sqfs_ng_session** out,
                          const char* output_path,
                          uint64_t min_size_bytes,
                          unsigned int num_threads,
                          int zstd_level);

// Add one filesystem entry to the in-memory tree (no file data packing).
// link_target is required for SYMLINK and HARDLINK (path within the archive root).
// source_path is ignored; kept for API compatibility.
// Returns 0 on success, non-zero on failure.
int sqfs_ng_session_add(sqfs_ng_session* session,
                        sqfs_ng_entry_kind kind,
                        const char* relative_path,
                        const struct stat* st,
                        const char* link_target,
                        const char* source_path);

// Decide whether a regular file should be stored as a sparse placeholder (its
// payload kept outside SquashFS, e.g. in the ZIP store). relative_path has no
// leading slash. Returns non-zero for sparse, zero for full inline.
typedef int (*sqfs_ng_sparse_policy_fn)(const char* relative_path,
                                        uint64_t size, void* user);

// Override the default min_size_bytes threshold used to choose between sparse
// placeholders and inline storage. When a policy is set, its return value
// replaces the size test for every regular file. Pass NULL to restore the
// default size-threshold behavior.
void sqfs_ng_session_set_sparse_policy(sqfs_ng_session* session,
                                       sqfs_ng_sparse_policy_fn fn, void* user);

typedef void (*sqfs_ng_progress_fn)(size_t done, size_t total,
                                    uint64_t bytes_done, uint64_t bytes_total,
                                    void* user);

// Post-process the tree and pack all regular file blocks from source_dir.
// Must be called after the walk completes and before sqfs_ng_session_finish.
// progress_fn is optional; called after each file is packed.
// Returns 0 on success, non-zero on failure.
int sqfs_ng_session_pack_files(sqfs_ng_session* session, const char* source_dir,
                               sqfs_ng_progress_fn progress_fn, void* progress_user);

// Pack regular file blocks by reading from an existing SquashFS image.
// Does not run fstree_post_process; call sqfs_ng_session_post_process afterward.
int sqfs_ng_session_pack_from_sqsh(sqfs_ng_session* session, const char* sqsh_path,
                                   sqfs_ng_progress_fn progress_fn, void* progress_user);

// Finalize the in-memory tree after entries are added and files are packed.
int sqfs_ng_session_post_process(sqfs_ng_session* session);

// Write inode/directory tables and superblock. Frees the session.
// Returns 0 on success, non-zero on failure.
int sqfs_ng_session_finish(sqfs_ng_session* session);

// Abort and free the session without writing a complete archive.
void sqfs_ng_session_abort(sqfs_ng_session* session);

// Legacy one-shot helper (full tree rescan). Prefer session API from hpack.
int sqfs_ng_create_direct_archive(const char* source_dir,
                                  const char* output_path,
                                  uint64_t min_size_bytes,
                                  unsigned int num_threads,
                                  int zstd_level);

#ifdef __cplusplus
}
#endif

#pragma once

#ifdef __cplusplus
extern "C" {
#endif

// squashfs-tools-ng marks empty fragment tables with fragment_table_start
// 0xFFFFFFFFFFFFFFFF. Classic unsquashfs expects that field to equal the end
// of the directory table (the same offset as id_table_start). Patch in place.
// Returns 0 on success or when no patch is needed, non-zero on I/O error.
int sqfs_patch_superblock_for_classic_unsquashfs(const char* path);

#ifdef __cplusplus
}
#endif

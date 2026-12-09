#include "hdup_sqfs.h"

#include "content_hash.hh"
#include "sqfs_ng_writer.h"

#include "sqfs/compressor.h"
#include "sqfs/data_reader.h"
#include "sqfs/dir_entry.h"
#include "sqfs/dir_reader.h"
#include "sqfs/error.h"
#include "sqfs/id_table.h"
#include "sqfs/inode.h"
#include "sqfs/io.h"
#include "sqfs/super.h"

#include <sys/stat.h>

#include <cstdlib>
#include <cstring>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

static int hash_stream(sqfs_istream_t* stream, ContentKey* out)
{
    ContentHasher hasher;
    char buffer[256 * 1024];

    for (;;) {
        const int ret = sqfs_istream_read(stream, buffer, sizeof(buffer));
        if (ret == 0) {
            break;
        }
        if (ret < 0) {
            return ret;
        }
        hasher.update(buffer, static_cast<size_t>(ret));
    }

    *out = hasher.digest();
    return 0;
}

static bool sqfs_entry_has_payload(uint64_t file_size, uint64_t min_size_bytes)
{
    if (min_size_bytes == 0) {
        return true;
    }
    return file_size < min_size_bytes;
}

static int walk_recursive(sqfs_dir_iterator_t* recursive, uint64_t min_size_bytes,
                          hdup_sqfs_file_cb callback, void* user,
                          std::unordered_set<uint64_t>* seen_inodes)
{
    for (;;) {
        sqfs_dir_entry_t* ent = nullptr;
        const int ret = recursive->next(recursive, &ent);
        if (ret > 0) {
            break;
        }
        if (ret < 0) {
            return ret;
        }
        if (ent == nullptr) {
            break;
        }

        const bool is_regular = ((ent->mode & S_IFMT) == S_IFREG);
        if (!is_regular || !sqfs_entry_has_payload(ent->size, min_size_bytes)) {
            free(ent);
            continue;
        }

        if (seen_inodes != nullptr &&
            !seen_inodes->insert(static_cast<uint64_t>(ent->inode)).second) {
            free(ent);
            continue;
        }

        sqfs_istream_t* stream = nullptr;
        const int open_ret = recursive->open_file_ro(recursive, &stream);
        if (open_ret != 0) {
            free(ent);
            return open_ret;
        }

        ContentKey key;
        const int hash_ret = hash_stream(stream, &key);
        sqfs_drop(stream);
        if (hash_ret != 0) {
            free(ent);
            return hash_ret;
        }

        const int cb_ret = callback(user, ent->name, key.size, key.xxh64);
        free(ent);
        if (cb_ret != 0) {
            return cb_ret;
        }
    }

    return 0;
}

int hdup_sqfs_hash_files(const char* sqsh_path, uint64_t min_size_bytes,
                         hdup_sqfs_file_cb callback, void* user)
{
    if (sqsh_path == nullptr || callback == nullptr) {
        return SQFS_ERROR_ARG_INVALID;
    }

    sqfs_file_t* file = nullptr;
    if (sqfs_file_open(&file, sqsh_path, SQFS_FILE_OPEN_READ_ONLY) != 0) {
        return SQFS_ERROR_IO;
    }

    sqfs_super_t super;
    if (sqfs_super_read(&super, file) != 0) {
        sqfs_drop(file);
        return SQFS_ERROR_IO;
    }

    sqfs_compressor_config_t cfg;
    sqfs_compressor_config_init(&cfg, static_cast<SQFS_COMPRESSOR>(super.compression_id),
                                super.block_size, SQFS_COMP_FLAG_UNCOMPRESS);

    sqfs_compressor_t* cmp = nullptr;
    if (sqfs_compressor_create(&cfg, &cmp) != 0) {
        sqfs_drop(file);
        return SQFS_ERROR_COMPRESSOR;
    }

    sqfs_id_table_t* idtbl = sqfs_id_table_create(0);
    if (idtbl == nullptr) {
        sqfs_drop(cmp);
        sqfs_drop(file);
        return SQFS_ERROR_ALLOC;
    }

    int ret = sqfs_id_table_read(idtbl, file, &super, cmp);
    if (ret != 0) {
        sqfs_drop(idtbl);
        sqfs_drop(cmp);
        sqfs_drop(file);
        return ret;
    }

    sqfs_dir_reader_t* dirrd = sqfs_dir_reader_create(&super, cmp, file, 0);
    if (dirrd == nullptr) {
        sqfs_drop(idtbl);
        sqfs_drop(cmp);
        sqfs_drop(file);
        return SQFS_ERROR_ALLOC;
    }

    sqfs_data_reader_t* data = sqfs_data_reader_create(file, super.block_size, cmp, 0);
    if (data == nullptr) {
        sqfs_drop(dirrd);
        sqfs_drop(idtbl);
        sqfs_drop(cmp);
        sqfs_drop(file);
        return SQFS_ERROR_ALLOC;
    }

    ret = sqfs_data_reader_load_fragment_table(data, &super);
    if (ret != 0) {
        sqfs_drop(data);
        sqfs_drop(dirrd);
        sqfs_drop(idtbl);
        sqfs_drop(cmp);
        sqfs_drop(file);
        return ret;
    }

    sqfs_inode_generic_t* root = nullptr;
    if (sqfs_dir_reader_get_root_inode(dirrd, &root) != 0) {
        sqfs_drop(data);
        sqfs_drop(dirrd);
        sqfs_drop(idtbl);
        sqfs_drop(cmp);
        sqfs_drop(file);
        return SQFS_ERROR_IO;
    }

    sqfs_dir_iterator_t* it = nullptr;
    ret = sqfs_dir_iterator_create(dirrd, idtbl, data, nullptr, root, &it);
    free(root);
    if (ret != 0) {
        sqfs_drop(data);
        sqfs_drop(dirrd);
        sqfs_drop(idtbl);
        sqfs_drop(cmp);
        sqfs_drop(file);
        return ret;
    }

    sqfs_dir_iterator_t* recursive = nullptr;
    ret = sqfs_dir_iterator_create_recursive(&recursive, it);
    sqfs_drop(it);
    if (ret != 0) {
        sqfs_drop(data);
        sqfs_drop(dirrd);
        sqfs_drop(idtbl);
        sqfs_drop(cmp);
        sqfs_drop(file);
        return ret;
    }

    std::unordered_set<uint64_t> seen_inodes;
    seen_inodes.reserve(65536);
    ret = walk_recursive(recursive, min_size_bytes, callback, user, &seen_inodes);
    sqfs_drop(recursive);
    sqfs_drop(data);
    sqfs_drop(dirrd);
    sqfs_drop(idtbl);
    sqfs_drop(cmp);
    sqfs_drop(file);
    return ret;
}

static const char* normalize_archive_path(const char* name)
{
    if (name != nullptr && name[0] == '/') {
        return name + 1;
    }
    return name;
}

static void stat_from_dir_entry(const sqfs_dir_entry_t* ent, struct stat* st)
{
    std::memset(st, 0, sizeof(*st));
    st->st_mode = static_cast<mode_t>(ent->mode);
    st->st_size = static_cast<off_t>(ent->size);
    st->st_mtime = static_cast<time_t>(ent->mtime);
    st->st_uid = static_cast<uid_t>(ent->uid);
    st->st_gid = static_cast<gid_t>(ent->gid);
    st->st_ino = static_cast<ino_t>(ent->inode);
    st->st_dev = static_cast<dev_t>(ent->dev);
    st->st_rdev = static_cast<dev_t>(ent->rdev);
}

struct CollectedEntry {
    std::string path;
    struct stat st{};
    sqfs_ng_entry_kind kind = SQFS_NG_KIND_FILE;
    std::string link_target;
};

static int open_sqsh_recursive_iterator(const char* sqsh_path, sqfs_dir_iterator_t** out_recursive)
{
    sqfs_file_t* file = nullptr;
    sqfs_super_t super;
    sqfs_compressor_config_t cfg;
    sqfs_compressor_t* cmp = nullptr;
    sqfs_id_table_t* idtbl = nullptr;
    sqfs_dir_reader_t* dirrd = nullptr;
    sqfs_data_reader_t* data = nullptr;
    sqfs_inode_generic_t* root = nullptr;
    sqfs_dir_iterator_t* it = nullptr;
    sqfs_dir_iterator_t* recursive = nullptr;
    int ret = 0;

    *out_recursive = nullptr;

    if (sqfs_file_open(&file, sqsh_path, SQFS_FILE_OPEN_READ_ONLY) != 0) {
        return SQFS_ERROR_IO;
    }

    if (sqfs_super_read(&super, file) != 0) {
        ret = SQFS_ERROR_IO;
        goto out;
    }

    sqfs_compressor_config_init(&cfg, static_cast<SQFS_COMPRESSOR>(super.compression_id),
                                super.block_size, SQFS_COMP_FLAG_UNCOMPRESS);
    if (sqfs_compressor_create(&cfg, &cmp) != 0) {
        ret = SQFS_ERROR_COMPRESSOR;
        goto out;
    }

    idtbl = sqfs_id_table_create(0);
    if (idtbl == nullptr) {
        ret = SQFS_ERROR_ALLOC;
        goto out;
    }

    ret = sqfs_id_table_read(idtbl, file, &super, cmp);
    if (ret != 0) {
        goto out;
    }

    dirrd = sqfs_dir_reader_create(&super, cmp, file, 0);
    if (dirrd == nullptr) {
        ret = SQFS_ERROR_ALLOC;
        goto out;
    }

    data = sqfs_data_reader_create(file, super.block_size, cmp, 0);
    if (data == nullptr) {
        ret = SQFS_ERROR_ALLOC;
        goto out;
    }

    ret = sqfs_data_reader_load_fragment_table(data, &super);
    if (ret != 0) {
        goto out;
    }

    if (sqfs_dir_reader_get_root_inode(dirrd, &root) != 0) {
        ret = SQFS_ERROR_IO;
        goto out;
    }

    ret = sqfs_dir_iterator_create(dirrd, idtbl, data, nullptr, root, &it);
    free(root);
    root = nullptr;
    if (ret != 0) {
        goto out;
    }

    ret = sqfs_dir_iterator_create_recursive(&recursive, it);
    sqfs_drop(it);
    it = nullptr;
    if (ret != 0) {
        goto out;
    }

    *out_recursive = recursive;
    recursive = nullptr;
    ret = 0;
out:
    sqfs_drop(recursive);
    sqfs_drop(it);
    free(root);
    sqfs_drop(data);
    sqfs_drop(dirrd);
    sqfs_drop(idtbl);
    sqfs_drop(cmp);
    sqfs_drop(file);
    return ret;
}

static int collect_sqsh_entries(sqfs_dir_iterator_t* recursive, std::vector<CollectedEntry>* out)
{
    for (;;) {
        sqfs_dir_entry_t* ent = nullptr;
        const int ret = recursive->next(recursive, &ent);
        if (ret > 0) {
            break;
        }
        if (ret < 0) {
            return ret;
        }
        if (ent == nullptr) {
            break;
        }

        CollectedEntry item;
        item.path = normalize_archive_path(ent->name);
        stat_from_dir_entry(ent, &item.st);

        if (S_ISLNK(ent->mode)) {
            char* target = nullptr;
            const int link_ret = recursive->read_link(recursive, &target);
            if (link_ret != 0) {
                free(ent);
                free(target);
                return link_ret;
            }
            item.kind = SQFS_NG_KIND_SYMLINK;
            if (target != nullptr) {
                item.link_target = target;
                free(target);
            }
        } else if (S_ISDIR(ent->mode)) {
            item.kind = SQFS_NG_KIND_DIR;
        } else if (S_ISREG(ent->mode)) {
            item.kind = SQFS_NG_KIND_FILE;
        } else if (S_ISFIFO(ent->mode) || S_ISBLK(ent->mode) || S_ISCHR(ent->mode)) {
            item.kind = SQFS_NG_KIND_SPECIAL;
        } else {
            free(ent);
            continue;
        }

        free(ent);
        out->push_back(std::move(item));
    }

    return 0;
}

static std::string resolve_dedup_canonical(
    const std::string& canonical_path,
    const std::unordered_map<std::string, std::string>& dedup_targets,
    const std::unordered_set<std::string>& path_set)
{
    std::string current = canonical_path;
    std::unordered_set<std::string> visited;

    while (path_set.count(current) > 0) {
        const auto it = dedup_targets.find(current);
        if (it == dedup_targets.end()) {
            return current;
        }
        if (path_set.count(it->second) == 0) {
            return current;
        }
        if (!visited.insert(current).second) {
            return current;
        }
        current = it->second;
    }

    return canonical_path;
}

static void apply_entry_kinds(std::vector<CollectedEntry>* entries,
                              const std::unordered_map<std::string, std::string>& resolve_map,
                              const std::unordered_set<std::string>& hardlink_candidates,
                              const std::unordered_set<std::string>& path_set,
                              size_t* out_hardlinks_applied)
{
    std::unordered_map<std::string, std::string> resolved_targets;
    resolved_targets.reserve(hardlink_candidates.size());

    for (const auto& alias_path : hardlink_candidates) {
        const auto it = resolve_map.find(alias_path);
        if (it == resolve_map.end()) {
            continue;
        }
        resolved_targets.emplace(alias_path,
                                 resolve_dedup_canonical(it->second, resolve_map, path_set));
    }

    std::unordered_set<std::string> hardlink_sources;
    for (const auto& [alias_path, target_path] : resolved_targets) {
        if (alias_path != target_path && path_set.count(target_path) > 0) {
            hardlink_sources.insert(alias_path);
        }
    }

    size_t hardlinks_applied = 0;
    for (auto& entry : *entries) {
        if (!S_ISREG(entry.st.st_mode)) {
            continue;
        }

        if (hardlink_sources.count(entry.path) == 0) {
            entry.kind = SQFS_NG_KIND_FILE;
            continue;
        }

        const std::string& target_path = resolved_targets.at(entry.path);
        if (hardlink_sources.count(target_path) > 0) {
            entry.kind = SQFS_NG_KIND_FILE;
            continue;
        }

        entry.kind = SQFS_NG_KIND_HARDLINK;
        entry.link_target = target_path;
        ++hardlinks_applied;
    }

    if (out_hardlinks_applied != nullptr) {
        *out_hardlinks_applied = hardlinks_applied;
    }
}

static int build_alias_map(const hdup_sqfs_hardlink_spec* specs, size_t spec_count,
                           std::unordered_map<std::string, std::string>* out)
{
    out->clear();
    out->reserve(spec_count);
    for (size_t i = 0; i < spec_count; ++i) {
        if (specs[i].alias_path == nullptr || specs[i].canonical_path == nullptr) {
            return SQFS_ERROR_ARG_INVALID;
        }
        out->emplace(specs[i].alias_path, specs[i].canonical_path);
    }
    return 0;
}

namespace {

struct HdupSqfsProgressAdapter {
    hdup_sqfs_progress_fn fn;
    void* user;
};

void hdup_sqfs_progress_shim(size_t done, size_t total,
                             uint64_t bytes_done, uint64_t bytes_total,
                             void* user)
{
    (void)bytes_done;
    (void)bytes_total;
    auto* adapter = static_cast<HdupSqfsProgressAdapter*>(user);
    if (adapter->fn != nullptr) {
        adapter->fn(done, total, adapter->user);
    }
}

}  // namespace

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
                      size_t* out_hardlinks_applied)
{
    if (source_sqsh == nullptr || output_sqsh == nullptr) {
        return SQFS_ERROR_ARG_INVALID;
    }
    if (resolve_links == nullptr || resolve_link_count == 0) {
        resolve_links = hardlinks;
        resolve_link_count = hardlink_count;
    }

    std::unordered_map<std::string, std::string> resolve_map;
    if (build_alias_map(resolve_links, resolve_link_count, &resolve_map) != 0) {
        return SQFS_ERROR_ARG_INVALID;
    }

    std::unordered_set<std::string> hardlink_candidates;
    hardlink_candidates.reserve(hardlink_count);
    for (size_t i = 0; i < hardlink_count; ++i) {
        if (hardlinks[i].alias_path == nullptr) {
            return SQFS_ERROR_ARG_INVALID;
        }
        hardlink_candidates.insert(hardlinks[i].alias_path);
    }

    sqfs_dir_iterator_t* recursive = nullptr;
    if (open_sqsh_recursive_iterator(source_sqsh, &recursive) != 0) {
        return SQFS_ERROR_IO;
    }

    std::vector<CollectedEntry> entries;
    entries.reserve(16384);
    const int collect_ret = collect_sqsh_entries(recursive, &entries);
    sqfs_drop(recursive);
    if (collect_ret != 0) {
        return collect_ret;
    }

    std::unordered_set<std::string> path_set;
    path_set.reserve(entries.size());
    for (const auto& entry : entries) {
        path_set.insert(entry.path);
    }

    size_t hardlinks_applied = 0;
    apply_entry_kinds(&entries, resolve_map, hardlink_candidates, path_set, &hardlinks_applied);

    sqfs_ng_session* session = nullptr;
    if (sqfs_ng_session_begin(&session, output_sqsh, min_size_bytes, num_threads,
                              zstd_level) != 0) {
        return SQFS_ERROR_IO;
    }

    for (const auto& entry : entries) {
        if (entry.kind == SQFS_NG_KIND_HARDLINK) {
            continue;
        }
        const char* link_target = entry.link_target.empty() ? nullptr : entry.link_target.c_str();
        if (sqfs_ng_session_add(session, entry.kind, entry.path.c_str(), &entry.st, link_target,
                                nullptr) != 0) {
            sqfs_ng_session_abort(session);
            return SQFS_ERROR_IO;
        }
    }

    HdupSqfsProgressAdapter progress_adapter{progress_fn, progress_user};
    if (sqfs_ng_session_pack_from_sqsh(session, source_sqsh, hdup_sqfs_progress_shim,
                                      &progress_adapter) != 0) {
        sqfs_ng_session_abort(session);
        return SQFS_ERROR_IO;
    }

    for (const auto& entry : entries) {
        if (entry.kind != SQFS_NG_KIND_HARDLINK) {
            continue;
        }
        if (sqfs_ng_session_add(session, entry.kind, entry.path.c_str(), &entry.st,
                                entry.link_target.c_str(), nullptr) != 0) {
            sqfs_ng_session_abort(session);
            return SQFS_ERROR_IO;
        }
    }

    if (sqfs_ng_session_post_process(session) != 0) {
        sqfs_ng_session_abort(session);
        return SQFS_ERROR_IO;
    }

    if (sqfs_ng_session_finish(session) != 0) {
        return SQFS_ERROR_IO;
    }

    if (out_hardlinks_applied != nullptr) {
        *out_hardlinks_applied = hardlinks_applied;
    }
    return 0;
}

static bool path_is_omitted(const std::string& path, const std::unordered_set<std::string>& omit_paths)
{
    if (omit_paths.count(path) > 0) {
        return true;
    }
    for (const auto& prefix : omit_paths) {
        if (path.size() > prefix.size() && path.compare(0, prefix.size(), prefix) == 0 &&
            path[prefix.size()] == '/') {
            return true;
        }
    }
    return false;
}

int hdup_sqfs_list_paths(const char* sqsh_path, hdup_sqfs_path_cb callback, void* user)
{
    if (sqsh_path == nullptr || callback == nullptr) {
        return SQFS_ERROR_ARG_INVALID;
    }

    sqfs_dir_iterator_t* recursive = nullptr;
    if (open_sqsh_recursive_iterator(sqsh_path, &recursive) != 0) {
        return SQFS_ERROR_IO;
    }

    for (;;) {
        sqfs_dir_entry_t* ent = nullptr;
        const int ret = recursive->next(recursive, &ent);
        if (ret > 0) {
            break;
        }
        if (ret < 0) {
            sqfs_drop(recursive);
            return ret;
        }
        if (ent == nullptr) {
            break;
        }

        const std::string path = normalize_archive_path(ent->name);
        const uint64_t size = static_cast<uint64_t>(ent->size);
        const int is_dir = S_ISDIR(ent->mode) ? 1 : 0;
        free(ent);

        if (callback(user, path.c_str(), size, is_dir) != 0) {
            sqfs_drop(recursive);
            return SQFS_ERROR_IO;
        }
    }

    sqfs_drop(recursive);
    return 0;
}

int hdup_sqfs_omit_paths(const char* source_sqsh,
                         const char* output_sqsh,
                         uint64_t min_size_bytes,
                         const char** omit_paths,
                         size_t omit_count,
                         unsigned int num_threads,
                         int zstd_level,
                         hdup_sqfs_progress_fn progress_fn,
                         void* progress_user,
                         size_t* out_paths_removed)
{
    if (source_sqsh == nullptr || output_sqsh == nullptr) {
        return SQFS_ERROR_ARG_INVALID;
    }

    std::unordered_set<std::string> omit_set;
    omit_set.reserve(omit_count);
    for (size_t i = 0; i < omit_count; ++i) {
        if (omit_paths[i] == nullptr || omit_paths[i][0] == '\0') {
            return SQFS_ERROR_ARG_INVALID;
        }
        std::string path = omit_paths[i];
        while (!path.empty() && path.front() == '/') {
            path.erase(path.begin());
        }
        omit_set.insert(std::move(path));
    }

    sqfs_dir_iterator_t* recursive = nullptr;
    if (open_sqsh_recursive_iterator(source_sqsh, &recursive) != 0) {
        return SQFS_ERROR_IO;
    }

    std::vector<CollectedEntry> entries;
    entries.reserve(16384);
    const int collect_ret = collect_sqsh_entries(recursive, &entries);
    sqfs_drop(recursive);
    if (collect_ret != 0) {
        return collect_ret;
    }

    size_t removed = 0;
    std::vector<CollectedEntry> kept;
    kept.reserve(entries.size());
    for (auto& entry : entries) {
        if (path_is_omitted(entry.path, omit_set)) {
            ++removed;
            continue;
        }
        kept.push_back(std::move(entry));
    }
    entries = std::move(kept);

    sqfs_ng_session* session = nullptr;
    if (sqfs_ng_session_begin(&session, output_sqsh, min_size_bytes, num_threads,
                              zstd_level) != 0) {
        return SQFS_ERROR_IO;
    }

    for (const auto& entry : entries) {
        const char* link_target = entry.link_target.empty() ? nullptr : entry.link_target.c_str();
        if (sqfs_ng_session_add(session, entry.kind, entry.path.c_str(), &entry.st, link_target,
                                nullptr) != 0) {
            sqfs_ng_session_abort(session);
            return SQFS_ERROR_IO;
        }
    }

    HdupSqfsProgressAdapter progress_adapter{progress_fn, progress_user};
    if (sqfs_ng_session_pack_from_sqsh(session, source_sqsh, hdup_sqfs_progress_shim,
                                       &progress_adapter) != 0) {
        sqfs_ng_session_abort(session);
        return SQFS_ERROR_IO;
    }

    if (sqfs_ng_session_post_process(session) != 0) {
        sqfs_ng_session_abort(session);
        return SQFS_ERROR_IO;
    }

    if (sqfs_ng_session_finish(session) != 0) {
        return SQFS_ERROR_IO;
    }

    if (out_paths_removed != nullptr) {
        *out_paths_removed = removed;
    }
    return 0;
}

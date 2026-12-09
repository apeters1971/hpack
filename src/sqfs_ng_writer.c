#include "sqfs_ng_writer.h"

#include "sqfs_classic_compat.h"
#include "common.h"
#include "dir_tree_iterator.h"
#include "simple_writer.h"
#include "util/util.h"
#include "sqfs/compressor.h"
#include "sqfs/data_reader.h"
#include "sqfs/dir_entry.h"
#include "sqfs/dir_reader.h"
#include "sqfs/error.h"
#include "sqfs/id_table.h"
#include "sqfs/inode.h"
#include "sqfs/io.h"
#include "sqfs/super.h"

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/stat.h>

#define SQFS_NG_PREFETCH_CHUNK (1024u * 1024u)

struct sqfs_ng_session {
    sqfs_writer_t sqfs;
    sqfs_writer_cfg_t cfg;
    char comp_extra[32];
    uint64_t min_size_bytes;
    size_t block_size;
    unsigned int num_threads;
    int failed;
    int files_packed;
    int post_processed;
    sqfs_ng_sparse_policy_fn sparse_policy;
    void* sparse_policy_user;
};

typedef struct {
    tree_node_t* node;
    char* source_path;
    char* relative_path;
    struct stat st;
    char* preload;
    int is_sparse;
    int valid;
} pack_prepare_t;

typedef struct {
    pack_prepare_t* items;
    size_t count;
    size_t next;
    uint64_t min_size_bytes;
    size_t block_size;
    sqfs_ng_sparse_policy_fn sparse_policy;
    void* sparse_policy_user;
    pthread_mutex_t lock;
    int failed;
} pack_prepare_ctx_t;

// Decide sparseness for one regular file: a caller-supplied policy overrides the
// default min_size_bytes threshold when present. A threshold of 0 means every
// regular file is sparse (payload kept in ZIP); otherwise files at or above the
// threshold are sparse and smaller files are inlined.
static int sqfs_ng_decide_sparse(sqfs_ng_sparse_policy_fn policy, void* user,
                                 uint64_t min_size_bytes, const char* relative_path,
                                 uint64_t size)
{
    if (policy != NULL) {
        const char* rel = relative_path != NULL ? relative_path : "";
        while (*rel == '/')
            ++rel;
        return policy(rel, size, user) ? 1 : 0;
    }
    return (min_size_bytes == 0 || size >= min_size_bytes) ? 1 : 0;
}

typedef struct {
    sqfs_ng_progress_fn fn;
    void* user;
    size_t files_done;
    size_t files_total;
    uint64_t bytes_done;
    uint64_t bytes_total;
} pack_progress_t;

static void report_pack_progress(const pack_progress_t* prog)
{
    if (prog != NULL && prog->fn != NULL)
        prog->fn(prog->files_done, prog->files_total,
                 prog->bytes_done, prog->bytes_total, prog->user);
}

static void pack_progress_add_bytes(pack_progress_t* prog, uint64_t nbytes)
{
    if (prog == NULL || nbytes == 0)
        return;
    prog->bytes_done += nbytes;
    report_pack_progress(prog);
}

static sqfs_u32 clamp_timestamp(sqfs_s64 ts)
{
    if (ts < 0)
        return 0;
    if (ts > 0x0FFFFFFFFLL)
        return 0xFFFFFFFF;
    return (sqfs_u32)ts;
}

static sqfs_dir_entry_t* dir_entry_from_stat(const char* relative_path,
                                             const struct stat* st,
                                             sqfs_u16 extra_flags)
{
    sqfs_dir_entry_t* ent;

    if (relative_path == NULL || st == NULL)
        return NULL;

    ent = sqfs_dir_entry_create(relative_path, (sqfs_u16)st->st_mode, extra_flags);
    if (ent == NULL)
        return NULL;

    ent->mtime = (sqfs_s64)st->st_mtime;
    ent->dev = (sqfs_u64)st->st_dev;
    ent->rdev = (sqfs_u64)st->st_rdev;
    ent->uid = (sqfs_u64)st->st_uid;
    ent->gid = (sqfs_u64)st->st_gid;
    ent->inode = (sqfs_u64)st->st_ino;
    ent->size = (sqfs_u64)st->st_size;
    return ent;
}

static int pack_file_contents(sqfs_block_processor_t* data, const char* path,
                              tree_node_t* n, size_t block_size,
                              pack_progress_t* prog)
{
    sqfs_ostream_t* out = NULL;
    sqfs_istream_t* in = NULL;
    struct stat st;
    sqfs_u64 filesize;
    int ret, flags;

    if (stat(path, &st) != 0) {
        sqfs_perror(path, "stat", SQFS_ERROR_IO);
        return SQFS_ERROR_IO;
    }
    filesize = (sqfs_u64)st.st_size;

    flags = n->data.file.flags;
    if (filesize > block_size)
        flags |= SQFS_BLK_DONT_FRAGMENT;

    ret = sqfs_block_processor_create_ostream(&out, path, data,
                                              &(n->data.file.inode), flags);
    if (ret)
        goto done;

    if (filesize == 0) {
        ret = out->flush(out);
        goto done;
    }

    if (filesize <= block_size) {
        char* buf = malloc((size_t)filesize);
        int fd = open(path, O_RDONLY);

        if (buf == NULL) {
            ret = SQFS_ERROR_ALLOC;
            goto done;
        }
        if (fd < 0) {
            free(buf);
            sqfs_perror(path, "open", SQFS_ERROR_IO);
            ret = SQFS_ERROR_IO;
            goto done;
        }

        size_t off = 0;
        while (off < (size_t)filesize) {
            ssize_t nread = read(fd, buf + off, (size_t)filesize - off);
            if (nread < 0) {
                if (errno == EINTR)
                    continue;
                sqfs_perror(path, "read", SQFS_ERROR_IO);
                ret = SQFS_ERROR_IO;
                break;
            }
            if (nread == 0) {
                ret = SQFS_ERROR_CORRUPTED;
                break;
            }
            off += (size_t)nread;
            pack_progress_add_bytes(prog, (uint64_t)nread);
        }

        while (close(fd) != 0 && errno == EINTR)
            ;

        if (ret == 0)
            ret = out->append(out, buf, (size_t)filesize);
        free(buf);
    } else {
        ret = sqfs_istream_open_file(&in, path, 0);
        if (ret)
            goto done;

        do {
            ret = sqfs_istream_splice(in, out, block_size);
            if (ret > 0)
                pack_progress_add_bytes(prog, (uint64_t)ret);
        } while (ret > 0);

        /* Close the source file before waiting on block-processor flush so
         * network filesystems (e.g. EOS) are not held open during compression. */
        sqfs_drop(in);
        in = NULL;
    }

    if (ret == 0)
        ret = out->flush(out);
done:
    if (ret)
        sqfs_perror(path, NULL, ret);
    sqfs_drop(out);
    sqfs_drop(in);
    return ret;
}

static int pack_file_contents_buffer(sqfs_block_processor_t* data, const char* path,
                                     tree_node_t* n, size_t block_size,
                                     const void* buffer, size_t filesize,
                                     pack_progress_t* prog)
{
    sqfs_ostream_t* out = NULL;
    int ret, flags;

    flags = n->data.file.flags;
    if (filesize > block_size)
        flags |= SQFS_BLK_DONT_FRAGMENT;

    ret = sqfs_block_processor_create_ostream(&out, path, data,
                                              &(n->data.file.inode), flags);
    if (ret)
        goto done;

    if (filesize == 0) {
        ret = out->flush(out);
        goto done;
    }

    if (filesize <= block_size) {
        ret = out->append(out, buffer, filesize);
        if (ret == 0)
            pack_progress_add_bytes(prog, (uint64_t)filesize);
    } else {
        const char* cursor = (const char*)buffer;
        size_t remaining = filesize;

        while (remaining > 0 && ret == 0) {
            size_t chunk = remaining > block_size ? block_size : remaining;
            ret = out->append(out, cursor, chunk);
            if (ret == 0)
                pack_progress_add_bytes(prog, (uint64_t)chunk);
            cursor += chunk;
            remaining -= chunk;
        }
    }

    if (ret == 0)
        ret = out->flush(out);
done:
    if (ret)
        sqfs_perror(path, NULL, ret);
    sqfs_drop(out);
    return ret;
}

static int prefetch_source_file(const char* path, sqfs_u64 filesize)
{
    int fd;
    char scratch[SQFS_NG_PREFETCH_CHUNK];

    if (filesize == 0)
        return 0;

    fd = open(path, O_RDONLY);
    if (fd < 0) {
        sqfs_perror(path, "open", SQFS_ERROR_IO);
        return SQFS_ERROR_IO;
    }

#ifdef POSIX_FADV_SEQUENTIAL
    posix_fadvise(fd, 0, 0, POSIX_FADV_SEQUENTIAL);
#endif
#ifdef POSIX_FADV_WILLNEED
    if (filesize > 0) {
        off_t hint = (off_t)filesize;
        if (hint < 0)
            hint = 0;
        posix_fadvise(fd, 0, hint, POSIX_FADV_WILLNEED);
    }
#endif

    while (filesize > 0) {
        size_t chunk = filesize > SQFS_NG_PREFETCH_CHUNK ?
            SQFS_NG_PREFETCH_CHUNK : (size_t)filesize;
        ssize_t nread = read(fd, scratch, chunk);
        if (nread < 0) {
            if (errno == EINTR)
                continue;
            sqfs_perror(path, "read", SQFS_ERROR_IO);
            close(fd);
            return SQFS_ERROR_IO;
        }
        if (nread == 0)
            break;
        filesize -= (sqfs_u64)nread;
    }

    while (close(fd) != 0 && errno == EINTR)
        ;
    return 0;
}

static int prepare_pack_entry(pack_prepare_t* item, uint64_t min_size_bytes,
                              size_t block_size, sqfs_ng_sparse_policy_fn policy,
                              void* policy_user)
{
    if (item == NULL || !item->valid || item->source_path == NULL)
        return -1;

    if (stat(item->source_path, &item->st) != 0) {
        perror(item->source_path);
        return -1;
    }

    if (sqfs_ng_decide_sparse(policy, policy_user, min_size_bytes,
                              item->relative_path, (uint64_t)item->st.st_size)) {
        item->is_sparse = 1;
        return 0;
    }

    if ((size_t)item->st.st_size <= block_size) {
        size_t filesize = (size_t)item->st.st_size;
        int fd;
        size_t off = 0;

        item->preload = malloc(filesize > 0 ? filesize : 1);
        if (item->preload == NULL) {
            fputs("out-of-memory\n", stderr);
            return -1;
        }

        if (filesize == 0)
            return 0;

        fd = open(item->source_path, O_RDONLY);
        if (fd < 0) {
            perror(item->source_path);
            return -1;
        }

        while (off < filesize) {
            ssize_t nread = read(fd, item->preload + off, filesize - off);
            if (nread < 0) {
                if (errno == EINTR)
                    continue;
                perror(item->source_path);
                close(fd);
                return -1;
            }
            if (nread == 0) {
                close(fd);
                return -1;
            }
            off += (size_t)nread;
        }

        while (close(fd) != 0 && errno == EINTR)
            ;
        return 0;
    }

    return prefetch_source_file(item->source_path, (sqfs_u64)item->st.st_size);
}

static int take_prepare_index(pack_prepare_ctx_t* ctx, size_t* index_out)
{
    int have_work = 0;

    pthread_mutex_lock(&ctx->lock);
    if (ctx->failed) {
        pthread_mutex_unlock(&ctx->lock);
        return -1;
    }
    if (ctx->next < ctx->count) {
        *index_out = ctx->next++;
        have_work = 1;
    }
    pthread_mutex_unlock(&ctx->lock);
    return have_work;
}

static void* pack_prepare_worker(void* arg)
{
    pack_prepare_ctx_t* ctx = (pack_prepare_ctx_t*)arg;
    size_t index = 0;

    while (take_prepare_index(ctx, &index) > 0) {
        if (prepare_pack_entry(&ctx->items[index], ctx->min_size_bytes,
                               ctx->block_size, ctx->sparse_policy,
                               ctx->sparse_policy_user) != 0) {
            pthread_mutex_lock(&ctx->lock);
            ctx->failed = 1;
            pthread_mutex_unlock(&ctx->lock);
            break;
        }
    }
    return NULL;
}

static int parallel_prepare_pack_entries(pack_prepare_t* items, size_t count,
                                         uint64_t min_size_bytes, size_t block_size,
                                         unsigned int num_threads,
                                         sqfs_ng_sparse_policy_fn policy,
                                         void* policy_user)
{
    pack_prepare_ctx_t ctx;
    pthread_t* workers = NULL;
    unsigned int nworkers = num_threads;
    int status = 0;

    if (count == 0)
        return 0;

    if (num_threads <= 1 || count == 1) {
        for (size_t i = 0; i < count; ++i) {
            if (prepare_pack_entry(&items[i], min_size_bytes, block_size,
                                   policy, policy_user) != 0)
                return -1;
        }
        return 0;
    }

    if (nworkers > count)
        nworkers = (unsigned int)count;

    memset(&ctx, 0, sizeof(ctx));
    ctx.items = items;
    ctx.count = count;
    ctx.min_size_bytes = min_size_bytes;
    ctx.block_size = block_size;
    ctx.sparse_policy = policy;
    ctx.sparse_policy_user = policy_user;
    pthread_mutex_init(&ctx.lock, NULL);

    workers = calloc(nworkers, sizeof(*workers));
    if (workers == NULL) {
        pthread_mutex_destroy(&ctx.lock);
        return -1;
    }

    for (unsigned int i = 0; i < nworkers; ++i) {
        if (pthread_create(&workers[i], NULL, pack_prepare_worker, &ctx) != 0) {
            ctx.failed = 1;
            break;
        }
    }

    for (unsigned int i = 0; i < nworkers; ++i)
        pthread_join(workers[i], NULL);

    free(workers);
    status = ctx.failed ? -1 : 0;
    pthread_mutex_destroy(&ctx.lock);
    return status;
}

static int pack_file_contents_from_stream(sqfs_block_processor_t* data, const char* path,
                                          tree_node_t* n, size_t block_size,
                                          sqfs_istream_t* in, sqfs_u64 filesize,
                                          pack_progress_t* prog)
{
    sqfs_ostream_t* out = NULL;
    int ret, flags;

    flags = n->data.file.flags;
    if (filesize > block_size)
        flags |= SQFS_BLK_DONT_FRAGMENT;

    ret = sqfs_block_processor_create_ostream(&out, path, data,
                                              &(n->data.file.inode), flags);
    if (ret)
        goto done;

    if (filesize == 0) {
        ret = out->flush(out);
        goto done;
    }

    if (filesize <= block_size) {
        char* buf = malloc((size_t)filesize);
        size_t off = 0;

        if (buf == NULL) {
            ret = SQFS_ERROR_ALLOC;
            goto done;
        }

        while (off < (size_t)filesize) {
            const int nread = sqfs_istream_read(in, buf + off, (size_t)filesize - off);
            if (nread < 0) {
                ret = nread;
                break;
            }
            if (nread == 0) {
                ret = SQFS_ERROR_CORRUPTED;
                break;
            }
            off += (size_t)nread;
            pack_progress_add_bytes(prog, (uint64_t)nread);
        }

        if (ret == 0)
            ret = out->append(out, buf, (size_t)filesize);
        free(buf);
    } else {
        do {
            ret = sqfs_istream_splice(in, out, block_size);
            if (ret > 0)
                pack_progress_add_bytes(prog, (uint64_t)ret);
        } while (ret > 0);
    }

    if (ret == 0)
        ret = out->flush(out);
done:
    if (ret)
        sqfs_perror(path, NULL, ret);
    sqfs_drop(out);
    return ret;
}

static int pack_sparse_file(sqfs_block_processor_t* data, const char* path,
                            tree_node_t* n, sqfs_u64 filesize, size_t block_size)
{
    sqfs_ostream_t* out = NULL;
    char* zeros = NULL;
    int ret, flags;

    flags = n->data.file.flags;
    if (filesize > block_size)
        flags |= SQFS_BLK_DONT_FRAGMENT;

    ret = sqfs_block_processor_create_ostream(&out, path, data,
                                              &(n->data.file.inode), flags);
    if (ret)
        goto done;

    zeros = calloc(1, block_size);
    if (zeros == NULL) {
        ret = SQFS_ERROR_ALLOC;
        goto done;
    }

    while (filesize > 0 && ret == 0) {
        size_t chunk = filesize > block_size ?
            block_size : (size_t)filesize;

        ret = out->append(out, zeros, chunk);
        if (ret == 0)
            filesize -= chunk;
    }

    if (ret == 0)
        ret = out->flush(out);
done:
    if (ret)
        sqfs_perror(path, NULL, ret);
    free(zeros);
    sqfs_drop(out);
    return ret;
}

static int pack_regular_file_prepared(sqfs_ng_session* session, tree_node_t* node,
                                      const char* source_path, const struct stat* st,
                                      pack_prepare_t* prep, pack_progress_t* prog)
{
    const int is_sparse = prep != NULL
        ? prep->is_sparse
        : sqfs_ng_decide_sparse(session->sparse_policy, session->sparse_policy_user,
                                session->min_size_bytes, NULL, (uint64_t)st->st_size);
    if (is_sparse) {
        return pack_sparse_file(session->sqfs.data, source_path, node,
                                (sqfs_u64)st->st_size, session->block_size);
    }

    if (prep != NULL && prep->preload != NULL) {
        return pack_file_contents_buffer(session->sqfs.data, source_path, node,
                                         session->block_size, prep->preload,
                                         (size_t)st->st_size, prog);
    }

    return pack_file_contents(session->sqfs.data, source_path, node,
                              session->block_size, prog);
}

static char* absolute_source_path(const char* source_dir, const char* relative_path)
{
    size_t dir_len = strlen(source_dir);
    size_t rel_len = strlen(relative_path);
    char* path;

    if (dir_len > 0 && source_dir[dir_len - 1] == '/')
        --dir_len;

    path = malloc(dir_len + 1 + rel_len + 1);
    if (path == NULL)
        return NULL;

    memcpy(path, source_dir, dir_len);
    path[dir_len] = '/';
    if (relative_path[0] == '/')
        memcpy(path + dir_len + 1, relative_path + 1, rel_len);
    else
        memcpy(path + dir_len + 1, relative_path, rel_len + 1);

    return path;
}

static size_t count_pack_files(const tree_node_t* files)
{
    size_t count = 0;

    for (const tree_node_t* node = files; node != NULL;
         node = node->next_by_type) {
        ++count;
    }

    return count;
}

static pack_prepare_t* build_pack_prepare_list(sqfs_ng_session* session,
                                               const char* source_dir,
                                               size_t* out_count)
{
    size_t count = count_pack_files(session->sqfs.fs.files);
    pack_prepare_t* items = calloc(count, sizeof(*items));
    size_t i = 0;

    if (out_count != NULL)
        *out_count = count;

    if (items == NULL)
        return NULL;

    for (tree_node_t* node = session->sqfs.fs.files; node != NULL;
         node = node->next_by_type) {
        char* relative_path = fstree_get_path(node);

        items[i].node = node;
        if (relative_path == NULL || canonicalize_name(relative_path) != 0) {
            free(relative_path);
            items[i].valid = 0;
        } else {
            items[i].source_path = absolute_source_path(source_dir, relative_path);
            items[i].relative_path = strdup(relative_path);
            items[i].valid = (items[i].source_path != NULL);
            free(relative_path);
        }
        ++i;
    }

    return items;
}

static void free_pack_prepare_list(pack_prepare_t* items, size_t count)
{
    if (items == NULL)
        return;

    for (size_t i = 0; i < count; ++i) {
        free(items[i].source_path);
        free(items[i].relative_path);
        free(items[i].preload);
    }
    free(items);
}

static int pack_prepared_node(sqfs_ng_session* session, pack_prepare_t* item,
                              pack_progress_t* prog)
{
    if (item == NULL || !item->valid || item->source_path == NULL)
        return -1;

    item->node->mode = (sqfs_u16)item->st.st_mode;
    item->node->uid = (sqfs_u32)item->st.st_uid;
    item->node->gid = (sqfs_u32)item->st.st_gid;
    item->node->mod_time = clamp_timestamp((sqfs_s64)item->st.st_mtime);

    return pack_regular_file_prepared(session, item->node, item->source_path,
                                      &item->st, item, prog);
}

static uint64_t pack_prepare_bytes_total(const pack_prepare_t* items, size_t count)
{
    uint64_t total = 0;

    for (size_t i = 0; i < count; ++i) {
        if (items[i].valid && !items[i].is_sparse)
            total += (uint64_t)items[i].st.st_size;
    }
    return total;
}

static int pack_all_files(sqfs_ng_session* session, const char* source_dir,
                          sqfs_ng_progress_fn progress_fn, void* progress_user)
{
    const size_t total = count_pack_files(session->sqfs.fs.files);
    size_t done = 0;
    pack_prepare_t* prepared = NULL;
    size_t prepared_count = 0;
    pack_progress_t prog = {
        .fn = progress_fn,
        .user = progress_user,
        .files_done = 0,
        .files_total = total,
        .bytes_done = 0,
        .bytes_total = 0,
    };
    int status = 0;

    prepared = build_pack_prepare_list(session, source_dir, &prepared_count);
    if (prepared == NULL && prepared_count > 0)
        return -1;

    if (parallel_prepare_pack_entries(prepared, prepared_count,
                                    session->min_size_bytes, session->block_size,
                                    session->num_threads, session->sparse_policy,
                                    session->sparse_policy_user) != 0) {
        free_pack_prepare_list(prepared, prepared_count);
        return -1;
    }

    prog.bytes_total = pack_prepare_bytes_total(prepared, prepared_count);
    report_pack_progress(&prog);

    for (size_t i = 0; i < prepared_count; ++i) {
        if (pack_prepared_node(session, &prepared[i], &prog) != 0) {
            status = -1;
            break;
        }

        ++done;
        prog.files_done = done;
        report_pack_progress(&prog);
    }

    free_pack_prepare_list(prepared, prepared_count);
    return status;
}

static int scan_directory(fstree_t* fs, sqfs_dir_iterator_t* dir,
                          size_t prefix_len, const char* file_prefix)
{
    for (;;) {
        sqfs_dir_entry_t* ent = NULL;
        tree_node_t* n = NULL;
        char* extra = NULL;

        int ret = dir->next(dir, &ent);
        if (ret > 0)
            break;
        if (ret < 0) {
            sqfs_perror("readdir", NULL, ret);
            return -1;
        }

        n = fstree_get_node_by_path(fs, fs->root, ent->name, false, true);
        if (n == NULL) {
            if (S_ISDIR(ent->mode))
                dir->ignore_subdir(dir);
            free(ent);
            continue;
        }

        if (S_ISLNK(ent->mode)) {
            ret = dir->read_link(dir, &extra);
            if (ret) {
                sqfs_perror("readlink", ent->name, ret);
                free(ent);
                return -1;
            }
        } else if (S_ISREG(ent->mode) &&
                   (prefix_len > 0 || file_prefix != NULL)) {
            const char* src = ent->name + prefix_len;

            while (*src == '/')
                ++src;

            if (file_prefix == NULL) {
                extra = strdup(src);
            } else {
                size_t fxlen = strlen(file_prefix) + 1;
                size_t srclen = strlen(src) + 1;

                extra = malloc(fxlen + srclen);
                if (extra != NULL) {
                    memcpy(extra, file_prefix, fxlen);
                    memcpy(extra + fxlen, src, srclen);
                    extra[fxlen - 1] = '/';
                }
            }

            if (extra == NULL) {
                free(ent);
                fputs("out-of-memory\n", stderr);
                return -1;
            }
        }

        n = fstree_add_generic(fs, ent, extra);
        free(extra);
        free(ent);

        if (n == NULL) {
            perror("creating tree node");
            return -1;
        }
    }

    return 0;
}

static int pack_files_with_min_size(sqfs_block_processor_t* data, fstree_t* fs,
                                    const char* packdir, uint64_t min_size_bytes,
                                    size_t block_size)
{
    char* saved_cwd = getcwd(NULL, 0);
    int status = 0;

    if (saved_cwd == NULL) {
        perror("getcwd");
        return -1;
    }

    if (chdir(packdir) != 0) {
        perror(packdir);
        free(saved_cwd);
        return -1;
    }

    for (tree_node_t* node = fs->files; node != NULL;
         node = node->next_by_type) {
        const char* path = node->data.file.input_file;
        char* node_path = NULL;
        struct stat st;

        if (path == NULL) {
            node_path = fstree_get_path(node);
            if (node_path == NULL) {
                perror("reconstructing file path");
                status = -1;
                break;
            }

            if (canonicalize_name(node_path) != 0) {
                free(node_path);
                status = -1;
                break;
            }

            path = node_path;
        }

        if (stat(path, &st) != 0) {
            perror(path);
            free(node_path);
            status = -1;
            break;
        }

        node->mode = (sqfs_u16)st.st_mode;
        node->uid = (sqfs_u32)st.st_uid;
        node->gid = (sqfs_u32)st.st_gid;
        node->mod_time = clamp_timestamp((sqfs_s64)st.st_mtime);

        if (min_size_bytes == 0 ||
            (uint64_t)st.st_size >= min_size_bytes) {
            status = pack_sparse_file(data, path, node,
                                      (sqfs_u64)st.st_size, block_size);
        } else {
            status = pack_file_contents(data, path, node, block_size, NULL);
        }

        free(node_path);
        if (status != 0)
            break;
    }

    if (chdir(saved_cwd) != 0)
        perror("chdir");
    free(saved_cwd);
    return status;
}

void sqfs_ng_session_set_sparse_policy(sqfs_ng_session* session,
                                       sqfs_ng_sparse_policy_fn fn, void* user)
{
    if (session == NULL)
        return;
    session->sparse_policy = fn;
    session->sparse_policy_user = user;
}

int sqfs_ng_session_begin(sqfs_ng_session** out,
                          const char* output_path,
                          uint64_t min_size_bytes,
                          unsigned int num_threads,
                          int zstd_level)
{
    sqfs_ng_session* session;

    if (out == NULL || output_path == NULL)
        return 1;

    *out = NULL;
    session = calloc(1, sizeof(*session));
    if (session == NULL)
        return 1;

    sqfs_writer_cfg_init(&session->cfg);
    session->cfg.filename = output_path;
    session->num_threads = num_threads > 0 ? num_threads : 1;
    session->cfg.num_jobs = session->num_threads;
    if (session->cfg.max_backlog == 0)
        session->cfg.max_backlog = session->cfg.num_jobs * 8;
    session->cfg.quiet = true;
    session->min_size_bytes = min_size_bytes;

#ifdef WITH_ZSTD
    session->cfg.comp_id = SQFS_COMP_ZSTD;
    if (zstd_level > 0) {
        snprintf(session->comp_extra, sizeof(session->comp_extra),
                 "level=%d", zstd_level);
        session->cfg.comp_extra = session->comp_extra;
    }
#endif

    if (sqfs_writer_init(&session->sqfs, &session->cfg) != 0) {
        free(session);
        return 1;
    }

    session->block_size = session->cfg.block_size;
    *out = session;
    return 0;
}

int sqfs_ng_session_add(sqfs_ng_session* session,
                      sqfs_ng_entry_kind kind,
                      const char* relative_path,
                      const struct stat* st,
                      const char* link_target,
                      const char* source_path)
{
    sqfs_dir_entry_t* ent = NULL;
    sqfs_u16 flags = 0;
    const char* extra = NULL;
    tree_node_t* node;

    if (session == NULL || relative_path == NULL || st == NULL)
        return 1;
    if (session->failed)
        return 1;

    switch (kind) {
    case SQFS_NG_KIND_DIR:
        if (!S_ISDIR(st->st_mode))
            return 1;
        break;
    case SQFS_NG_KIND_FILE:
        if (!S_ISREG(st->st_mode))
            return 1;
        break;
    case SQFS_NG_KIND_SYMLINK:
        if (!S_ISLNK(st->st_mode) || link_target == NULL)
            return 1;
        extra = link_target;
        break;
    case SQFS_NG_KIND_SPECIAL:
        if (!S_ISFIFO(st->st_mode) && !S_ISBLK(st->st_mode) &&
            !S_ISCHR(st->st_mode))
            return 1;
        break;
    case SQFS_NG_KIND_HARDLINK:
        if (link_target == NULL)
            return 1;
        flags = SQFS_DIR_ENTRY_FLAG_HARD_LINK;
        extra = link_target;
        break;
    default:
        return 1;
    }

    ent = dir_entry_from_stat(relative_path, st, flags);
    if (ent == NULL) {
        session->failed = 1;
        return 1;
    }

    node = fstree_add_generic(&session->sqfs.fs, ent, extra);
    free(ent);
    if (node == NULL) {
        if (errno == EEXIST && kind == SQFS_NG_KIND_DIR)
            return 0;
        fprintf(stderr, "Failed to add squashfs entry: %s: %s\n",
                relative_path, strerror(errno));
        session->failed = 1;
        return 1;
    }

    (void)source_path;
    return 0;
}

typedef struct {
    char* path;
    tree_node_t* node;
} pack_entry_t;

static int pack_entry_compare(const void* lhs, const void* rhs)
{
    const pack_entry_t* a = lhs;
    const pack_entry_t* b = rhs;
    return strcmp(a->path, b->path);
}

static pack_entry_t* pack_entry_lookup(pack_entry_t* entries, size_t count,
                                       const char* path)
{
    pack_entry_t key = { .path = (char*)path, .node = NULL };
    return bsearch(&key, entries, count, sizeof(pack_entry_t), pack_entry_compare);
}

static const char* archive_path_key(const char* name)
{
    if (name != NULL && name[0] == '/')
        return name + 1;
    return name;
}

static char* pack_path_from_node(tree_node_t* node)
{
    char* path = fstree_get_path(node);
    if (path == NULL)
        return NULL;
    if (canonicalize_name(path) != 0) {
        free(path);
        return NULL;
    }
    return path;
}

static char* pack_path_from_entry_name(const char* name)
{
    char* path;
    const char* key;

    if (name == NULL)
        return NULL;

    key = archive_path_key(name);
    path = strdup(key);
    if (path == NULL)
        return NULL;
    if (canonicalize_name(path) != 0) {
        free(path);
        return NULL;
    }
    return path;
}

static int collect_pack_entries_from_tree(tree_node_t* node, pack_entry_t** out_entries,
                                          size_t* out_count)
{
    pack_entry_t* entries = NULL;
    size_t count = 0;
    size_t capacity = 0;

    if (node == NULL) {
        *out_entries = NULL;
        *out_count = 0;
        return 0;
    }

    if (S_ISREG(node->mode)) {
        entries = calloc(1, sizeof(pack_entry_t));
        if (entries == NULL)
            return -1;
        entries[0].node = node;
        entries[0].path = pack_path_from_node(node);
        if (entries[0].path == NULL) {
            free(entries);
            return -1;
        }
        count = 1;
        capacity = 1;
    }

    if (S_ISDIR(node->mode)) {
        for (tree_node_t* child = node->data.children; child != NULL;
             child = child->next) {
            pack_entry_t* child_entries = NULL;
            size_t child_count = 0;

            if (collect_pack_entries_from_tree(child, &child_entries,
                                               &child_count) != 0) {
                for (size_t i = 0; i < count; ++i)
                    free(entries[i].path);
                free(entries);
                return -1;
            }

            if (child_count == 0)
                continue;

            if (count + child_count > capacity) {
                pack_entry_t* grown = realloc(entries,
                                              (count + child_count) *
                                              sizeof(pack_entry_t));
                if (grown == NULL) {
                    for (size_t i = 0; i < count; ++i)
                        free(entries[i].path);
                    free(entries);
                    for (size_t i = 0; i < child_count; ++i)
                        free(child_entries[i].path);
                    free(child_entries);
                    return -1;
                }
                entries = grown;
                capacity = count + child_count;
            }

            memcpy(entries + count, child_entries,
                   child_count * sizeof(pack_entry_t));
            count += child_count;
            free(child_entries);
        }
    }

    if (count > 1)
        qsort(entries, count, sizeof(pack_entry_t), pack_entry_compare);

    *out_entries = entries;
    *out_count = count;
    return 0;
}

static int open_sqsh_recursive_iterator(const char* sqsh_path,
                                        sqfs_dir_iterator_t** out_recursive)
{
    sqfs_file_t* file = NULL;
    sqfs_super_t super;
    sqfs_compressor_config_t cfg;
    sqfs_compressor_t* cmp = NULL;
    sqfs_id_table_t* idtbl = NULL;
    sqfs_dir_reader_t* dirrd = NULL;
    sqfs_data_reader_t* data = NULL;
    sqfs_inode_generic_t* root = NULL;
    sqfs_dir_iterator_t* it = NULL;
    sqfs_dir_iterator_t* recursive = NULL;
    int ret = 0;

    *out_recursive = NULL;

    if (sqfs_file_open(&file, sqsh_path, SQFS_FILE_OPEN_READ_ONLY) != 0)
        return SQFS_ERROR_IO;

    if (sqfs_super_read(&super, file) != 0) {
        ret = SQFS_ERROR_IO;
        goto out;
    }

    sqfs_compressor_config_init(&cfg, (SQFS_COMPRESSOR)super.compression_id,
                                super.block_size, SQFS_COMP_FLAG_UNCOMPRESS);
    if (sqfs_compressor_create(&cfg, &cmp) != 0) {
        ret = SQFS_ERROR_COMPRESSOR;
        goto out;
    }

    idtbl = sqfs_id_table_create(0);
    if (idtbl == NULL) {
        ret = SQFS_ERROR_ALLOC;
        goto out;
    }

    ret = sqfs_id_table_read(idtbl, file, &super, cmp);
    if (ret != 0)
        goto out;

    dirrd = sqfs_dir_reader_create(&super, cmp, file, 0);
    if (dirrd == NULL) {
        ret = SQFS_ERROR_ALLOC;
        goto out;
    }

    data = sqfs_data_reader_create(file, super.block_size, cmp, 0);
    if (data == NULL) {
        ret = SQFS_ERROR_ALLOC;
        goto out;
    }

    ret = sqfs_data_reader_load_fragment_table(data, &super);
    if (ret != 0)
        goto out;

    if (sqfs_dir_reader_get_root_inode(dirrd, &root) != 0) {
        ret = SQFS_ERROR_IO;
        goto out;
    }

    ret = sqfs_dir_iterator_create(dirrd, idtbl, data, NULL, root, &it);
    free(root);
    root = NULL;
    if (ret != 0)
        goto out;

    ret = sqfs_dir_iterator_create_recursive(&recursive, it);
    sqfs_drop(it);
    it = NULL;
    if (ret != 0)
        goto out;

    *out_recursive = recursive;
    recursive = NULL;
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

static int pack_entries_from_iterator(sqfs_ng_session* session,
                                      sqfs_dir_iterator_t* recursive,
                                      pack_entry_t* entries, size_t entry_count,
                                      sqfs_ng_progress_fn progress_fn,
                                      void* progress_user)
{
    size_t packed = 0;
    pack_progress_t prog = {
        .fn = progress_fn,
        .user = progress_user,
        .files_done = 0,
        .files_total = entry_count,
        .bytes_done = 0,
        .bytes_total = 0,
    };

    report_pack_progress(&prog);

    for (;;) {
        sqfs_dir_entry_t* ent = NULL;
        int ret = recursive->next(recursive, &ent);
        if (ret > 0)
            break;
        if (ret < 0)
            return ret;
        if (ent == NULL)
            break;

        if (!S_ISREG(ent->mode)) {
            free(ent);
            continue;
        }

        char* lookup_path = pack_path_from_entry_name(ent->name);
        if (lookup_path == NULL) {
            free(ent);
            return SQFS_ERROR_ALLOC;
        }

        pack_entry_t* target = pack_entry_lookup(entries, entry_count, lookup_path);
        if (target == NULL) {
            free(lookup_path);
            free(ent);
            continue;
        }

        if (session->min_size_bytes == 0 ||
            ent->size >= session->min_size_bytes) {
            ret = pack_sparse_file(session->sqfs.data, lookup_path, target->node,
                                   ent->size, session->block_size);
        } else {
            sqfs_istream_t* stream = NULL;
            ret = recursive->open_file_ro(recursive, &stream);
            if (ret == 0) {
                ret = pack_file_contents_from_stream(session->sqfs.data, lookup_path,
                                                     target->node,
                                                     session->block_size, stream,
                                                     ent->size, &prog);
                sqfs_drop(stream);
            }
        }

        free(lookup_path);
        free(ent);
        if (ret != 0)
            return ret;

        ++packed;
        prog.files_done = packed;
        report_pack_progress(&prog);
    }

    if (packed != entry_count) {
        fprintf(stderr, "Failed to pack all SquashFS files (%zu of %zu)\n", packed, entry_count);
        return -1;
    }

    return 0;
}

int sqfs_ng_session_pack_from_sqsh(sqfs_ng_session* session, const char* sqsh_path,
                                   sqfs_ng_progress_fn progress_fn,
                                   void* progress_user)
{
    pack_entry_t* entries = NULL;
    size_t entry_count = 0;
    sqfs_dir_iterator_t* recursive = NULL;
    int status = 1;

    if (session == NULL || sqsh_path == NULL)
        return 1;
    if (session->failed)
        return 1;
    if (session->files_packed || session->post_processed)
        return 1;

    if (collect_pack_entries_from_tree(session->sqfs.fs.root, &entries,
                                       &entry_count) != 0) {
        session->failed = 1;
        return 1;
    }

    if (entry_count == 0) {
        session->files_packed = 1;
        return 0;
    }

    if (open_sqsh_recursive_iterator(sqsh_path, &recursive) != 0) {
        free(entries);
        session->failed = 1;
        return 1;
    }

    if (pack_entries_from_iterator(session, recursive, entries, entry_count,
                                   progress_fn, progress_user) != 0) {
        session->failed = 1;
        goto out;
    }

    session->files_packed = 1;
    status = 0;
out:
    sqfs_drop(recursive);
    free(entries);
    return status;
}

int sqfs_ng_session_post_process(sqfs_ng_session* session)
{
    if (session == NULL)
        return 1;
    if (session->failed)
        return 1;
    if (session->post_processed)
        return 0;
    if (!session->files_packed) {
        fputs("sqfs_ng_session_pack_from_sqsh or sqfs_ng_session_pack_files "
              "was not called\n",
              stderr);
        return 1;
    }

    if (fstree_post_process(&session->sqfs.fs) != 0) {
        session->failed = 1;
        return 1;
    }

    session->post_processed = 1;
    return 0;
}

int sqfs_ng_session_pack_files(sqfs_ng_session* session, const char* source_dir,
                               sqfs_ng_progress_fn progress_fn, void* progress_user)
{
    if (session == NULL || source_dir == NULL)
        return 1;
    if (session->failed)
        return 1;
    if (session->post_processed)
        return 1;

    if (fstree_post_process(&session->sqfs.fs) != 0) {
        session->failed = 1;
        return 1;
    }

    session->post_processed = 1;
    session->files_packed = 1;

    if (pack_all_files(session, source_dir, progress_fn, progress_user) != 0) {
        session->failed = 1;
        return 1;
    }

    return 0;
}

int sqfs_ng_session_finish(sqfs_ng_session* session)
{
    int status = EXIT_FAILURE;

    if (session == NULL)
        return 1;
    if (session->failed)
        goto out;
    if (!session->post_processed) {
        fputs("sqfs_ng_session_post_process was not called\n", stderr);
        goto out;
    }

    if (sqfs_writer_finish(&session->sqfs, &session->cfg) != 0)
        goto out;

    if (sqfs_patch_superblock_for_classic_unsquashfs(session->cfg.filename) != 0) {
        fputs("failed to patch squashfs superblock for classic unsquashfs\n", stderr);
        goto out;
    }

    status = EXIT_SUCCESS;
out:
    sqfs_writer_cleanup(&session->sqfs, status);
    free(session);
    return status == EXIT_SUCCESS ? 0 : 1;
}

void sqfs_ng_session_abort(sqfs_ng_session* session)
{
    if (session == NULL)
        return;
    sqfs_writer_cleanup(&session->sqfs, EXIT_FAILURE);
    free(session);
}

int sqfs_ng_create_direct_archive(const char* source_dir,
                                  const char* output_path,
                                  uint64_t min_size_bytes,
                                  unsigned int num_threads,
                                  int zstd_level)
{
    sqfs_writer_t sqfs;
    sqfs_writer_cfg_t cfg;
    char comp_extra[32];
    dir_tree_cfg_t scan_cfg;
    sqfs_dir_iterator_t* dir = NULL;
    int status = EXIT_FAILURE;

    memset(&sqfs, 0, sizeof(sqfs));
    memset(&comp_extra, 0, sizeof(comp_extra));

    sqfs_writer_cfg_init(&cfg);
    cfg.filename = output_path;
    cfg.num_jobs = num_threads > 0 ? num_threads : cfg.num_jobs;
    cfg.quiet = true;

#ifdef WITH_ZSTD
    cfg.comp_id = SQFS_COMP_ZSTD;
    if (zstd_level > 0) {
        snprintf(comp_extra, sizeof(comp_extra), "level=%d", zstd_level);
        cfg.comp_extra = comp_extra;
    }
#endif

    if (sqfs_writer_init(&sqfs, &cfg) != 0)
        return 1;

    memset(&scan_cfg, 0, sizeof(scan_cfg));
    scan_cfg.def_mtime = sqfs.fs.defaults.mtime;
    scan_cfg.def_uid = 0;
    scan_cfg.def_gid = 0;
    scan_cfg.flags = DIR_SCAN_ONE_FILESYSTEM | DIR_SCAN_KEEP_TIME |
                     DIR_SCAN_KEEP_UID | DIR_SCAN_KEEP_GID | DIR_SCAN_KEEP_MODE;

    dir = dir_tree_iterator_create(source_dir, &scan_cfg);
    if (dir == NULL)
        goto out;

    if (scan_directory(&sqfs.fs, dir, 0, NULL) != 0)
        goto out;

    if (fstree_post_process(&sqfs.fs) != 0)
        goto out;

    if (pack_files_with_min_size(sqfs.data, &sqfs.fs, source_dir,
                                 min_size_bytes, cfg.block_size) != 0) {
        goto out;
    }

    if (sqfs_writer_finish(&sqfs, &cfg) != 0)
        goto out;

    if (sqfs_patch_superblock_for_classic_unsquashfs(cfg.filename) != 0) {
        fputs("failed to patch squashfs superblock for classic unsquashfs\n", stderr);
        goto out;
    }

    status = EXIT_SUCCESS;
out:
    sqfs_drop(dir);
    sqfs_writer_cleanup(&sqfs, status);
    return status == EXIT_SUCCESS ? 0 : 1;
}

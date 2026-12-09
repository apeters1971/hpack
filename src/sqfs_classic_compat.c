#include "sqfs_classic_compat.h"

#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <string.h>
#include <unistd.h>

enum {
    SQFS_MAGIC = 0x73717368u,
    SQFS_SUPER_SIZE = 96,
    OFF_FRAGMENT_ENTRY_COUNT = 16,
    OFF_ID_TABLE_START = 48,
    OFF_FRAGMENT_TABLE_START = 80,
    OFF_EXPORT_TABLE_START = 88,
};

static const uint64_t kInvalidOffset = UINT64_C(0xFFFFFFFFFFFFFFFF);

static uint32_t read_le32(const uint8_t* p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8u) | ((uint32_t)p[2] << 16u) |
           ((uint32_t)p[3] << 24u);
}

static uint64_t read_le64(const uint8_t* p)
{
    return (uint64_t)p[0] | ((uint64_t)p[1] << 8u) | ((uint64_t)p[2] << 16u) |
           ((uint64_t)p[3] << 24u) | ((uint64_t)p[4] << 32u) |
           ((uint64_t)p[5] << 40u) | ((uint64_t)p[6] << 48u) |
           ((uint64_t)p[7] << 56u);
}

static void write_le64(uint8_t* p, uint64_t v)
{
    for (int i = 0; i < 8; ++i) {
        p[i] = (uint8_t)(v >> (8 * i));
    }
}

static int read_le64_at(int fd, uint64_t offset, uint64_t* out)
{
    uint8_t buf[8];

    if (out == NULL) {
        errno = EINVAL;
        return -1;
    }

    if (lseek(fd, (off_t)offset, SEEK_SET) < 0) {
        return -1;
    }
    if (read(fd, buf, sizeof(buf)) != (ssize_t)sizeof(buf)) {
        return -1;
    }

    *out = read_le64(buf);
    return 0;
}

// Classic unsquashfs (4.x) expects an empty fragment table to begin where the
// previous metadata table ends. After reading the ID table index, that value
// is the first compressed ID block offset stored at id_table_start. When an
// export table is present, the fragment table would begin at the first export
// index entry instead.
static int expected_empty_fragment_table_start(int fd, const uint8_t* super,
                                               uint64_t* out)
{
    const uint64_t id_table_start = read_le64(super + OFF_ID_TABLE_START);
    const uint64_t export_table_start = read_le64(super + OFF_EXPORT_TABLE_START);

    if (id_table_start == kInvalidOffset) {
        errno = EINVAL;
        return -1;
    }

    if (export_table_start != kInvalidOffset) {
        return read_le64_at(fd, export_table_start, out);
    }

    return read_le64_at(fd, id_table_start, out);
}

int sqfs_patch_superblock_for_classic_unsquashfs(const char* path)
{
    uint8_t super[SQFS_SUPER_SIZE];
    int fd;
    uint64_t expected_start = 0;
    uint64_t current_start = 0;

    if (path == NULL || path[0] == '\0') {
        errno = EINVAL;
        return -1;
    }

    fd = open(path, O_RDWR | O_CLOEXEC);
    if (fd < 0) {
        return -1;
    }

    if (read(fd, super, sizeof(super)) != (ssize_t)sizeof(super)) {
        close(fd);
        return -1;
    }

    if (read_le32(super) != SQFS_MAGIC) {
        close(fd);
        errno = EINVAL;
        return -1;
    }

    if (read_le32(super + OFF_FRAGMENT_ENTRY_COUNT) != 0) {
        close(fd);
        return 0;
    }

    current_start = read_le64(super + OFF_FRAGMENT_TABLE_START);
    if (expected_empty_fragment_table_start(fd, super, &expected_start) != 0) {
        close(fd);
        return -1;
    }

    if (current_start == expected_start) {
        close(fd);
        return 0;
    }

    write_le64(super + OFF_FRAGMENT_TABLE_START, expected_start);
    if (lseek(fd, (off_t)OFF_FRAGMENT_TABLE_START, SEEK_SET) < 0) {
        close(fd);
        return -1;
    }
    if (write(fd, super + OFF_FRAGMENT_TABLE_START, 8) != 8) {
        close(fd);
        return -1;
    }

    close(fd);
    return 0;
}

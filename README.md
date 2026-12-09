# CERN HPACK

CERN HPACK is a backup toolkit for large directory trees, **tar/rpm packages**, and S3 object prefixes. It splits each archive into two complementary stores:

- **SquashFS** — directory layout, metadata, symlinks, and small file payloads (or sparse placeholders for larger files)
- **ZIP** (Zstandard-compressed volumes) — payloads for files at or above `min_size_bytes`

Legacy archives use `archive.sqsh` / `archive.zip` / `archive.json`. The optional **Capsule** layout (`namespace.sqsh`, `manifest.json`, `payloads/`) targets HTTP software catalogs — see [Capsule format](#capsule-format) below.

That split keeps the tree compact in SquashFS while storing bulk data efficiently in ZIP. The toolkit covers backup creation, restoration, mounting, merging, optional encryption, **streaming package import** (tar/tar.gz/rpm), **S3 object-mode** bucket snapshots, **post-backup deduplication** with `hdup`, and **Capsule publishing** with `capsule` / `capsulefs`.

Full documentation: [`html/index.html`](html/index.html) (open in a browser).

**Capsule publishing:** [`capsule`](man/capsule.1) builds Capsule-format catalogs;
[`capsulefs`](man/capsulefs.1) mounts them over HTTP. Legacy layout remains available via
[`rpack`](man/rpack.1) or `hpack --capsule`.

Developed through AI-augmented engineering practices, leveraging the Cursor agent for code synthesis and refinement.

Code designer: Andreas Joachim Peters (CERN 2025)

## Features

- Dual-store backups: SquashFS structure + ZSTD-compressed ZIP payloads
- Incremental backups with reference archives
- **Content deduplication** across and within ZIP and SquashFS (`hdup`)
- Encrypted backup images (`hcrypt`)
- **Capsule-format publishing** — `capsule` / `capsulefs` for HTTP software catalogs (`namespace.sqsh` + `payloads/`); legacy `archive.*` layout still supported
- Read-only mount and archive comparison (`hmount`)
- On-demand ZIP extraction mount for full read access (`hfs`, including writable `--overlay`)
- Scan exclusions: suffix lists, regex patterns, and `.nobackup` directory markers
- Merge full and incremental backups into a new full archive (`hmerge`)
- Local POSIX, XRootD, and S3 storage backends
- **XRootD tape staging** — automatic prepare and wait when `root://` files are offline
- **S3 object mode** — backup and restore S3 bucket prefixes (objects only, no POSIX semantics)
- **Package source mode** — stream local or remote tar/tar.gz/rpm into an archive without a full extract tree
- **Web controller** (`hpackctl`) for backup intervals, source paths, Enable / Backup Now / Disable, live progress, and archive-size histograms
- SQLite-based metadata and detailed statistics (`archive.json`)

## Prerequisites

- OpenSSL 3.0
- zstd
- libzip
- libarchive (for `hpack` package source mode: tar/tar.gz/rpm)
- squashfs-tools (`mksquashfs`, `unsquashfs`)
- squashfs-tools-ng submodule (bundled under `third_party/`) — required for `hpack` direct SquashFS mode and `hdup --apply`
- SQLite3
- FUSE3 development headers (for `hfs`, `capsulefs`, and `rpack mount`)
- Go (for building the FUSE mount helper)

## Building

### From Source

1. Install build dependencies:
```bash
# As root
yum builddep -y rpm/cern-hpack.spec
```

2. Initialize submodules and build:
```bash
git submodule update --init third_party/squashfs-tools-ng
mkdir build
cd build
cmake ..
make
```

3. Install (as root):
```bash
make install
```

### Building RPM Package

To build an RPM package:
```bash
make rpm
```

### Building with Tests

By default, tests are enabled and require GTest and GTest-devel packages. If you don't want to build tests, you can disable them:

```bash
mkdir build
cd build
cmake -DBUILD_TESTING=OFF ..
make
```

### Building with hcryptfs

The hcryptfs binary (based on gocryptfs) is disabled by default. To enable it, you need to have Go installed and use the following option:

```bash
mkdir build
cd build
cmake -DBUILD_HCRYPTFS=ON ..
make
```

## Running Tests

Build with tests enabled (requires `gtest-devel` on RHEL/AlmaLinux):

```bash
mkdir build && cd build
cmake -DBUILD_TESTING=ON ..
make -j$(nproc)
```

### Capsule unit tests (no root required)

```bash
ctest --output-on-failure -R 'capsule_format_tests|capsule_apps_tests'
./test/hpack_tests --gtest_filter='HpackTest.Capsule*'
```

### Full integration smoke test (Linux)

After building `hpack`, `hunpack`, `capsule`, and `capsulefs`:

```bash
scripts/test-capsule-smoke.sh
# Optional FUSE mount check:
RUN_CAPSULEFS_MOUNT=1 scripts/test-capsule-smoke.sh
```

### Full test suite

The complete suite (including `hmount` mount tests) requires root privileges:

```bash
sudo ctest --output-on-failure
```

## License

This project is licensed under the GPL-3.0-or-later License — see the LICENSE file for details.

## Tools

### hpack — Backup Creation

Creates a compressed backup of a directory tree with detailed progress reporting and statistics.

```bash
hpack <source> <archive_prefix> <archive_name> [options]
hpack s3://my-bucket/data/ <archive_prefix> <archive_name> [options]
hpack ./release.tar.gz <archive_prefix> <archive_name> [options]
```

Arguments:
- `source` — directory tree to back up, a package file (`*.tar`, `*.tar.gz`, `*.tgz`, `*.rpm`, …), an `http(s)://` URL to such a file, or `s3://bucket/prefix/` for [S3 object mode](#s3-object-mode)
- `archive_prefix` — parent directory for the archive (e.g. `/backup/`)
- `archive_name` — archive name; must not contain `/` (e.g. `myarchive`)

Output is written to `archive_prefix/archive_name/` (`archive.sqsh`, `archive.zip`, `archive.json`, …).

### Storage backends

Archives can be stored on local disk or remote object/file storage. The backend is selected automatically from `archive_prefix`:

| Prefix example | Backend |
|----------------|---------|
| `/backup/` | POSIX (local filesystem) |
| `root://eos.example.org//eos/project/backup/` | XRootD (`XrdCl::File`) |
| `s3://my-bucket/backups/` | S3 (AWS SigV4 via libcurl) |

CMake searches for XrdCl under `/usr/include/xrootd`, `/opt/eos/xrootd/`, and `/opt/xrootd/` by default. Override with `-DXRDCL_ROOT=/path/to/xrootd` if needed.

Build with optional backends (enabled by default when dependencies are found):

```bash
cmake ..   # tries XrdCl + S3; warns and skips if libs are missing
cmake -DENABLE_XRDCL_ZIP_IO=OFF -DENABLE_S3_STORAGE=OFF ..   # POSIX only
```

S3 uses standard AWS environment variables: `AWS_ACCESS_KEY_ID`, `AWS_SECRET_ACCESS_KEY`, `AWS_REGION` (or `AWS_DEFAULT_REGION`), optional `AWS_ENDPOINT_URL` for MinIO/other S3-compatible stores, and `AWS_S3_FORCE_PATH_STYLE=1` when needed.

Override auto-detection with `--storage-backend=posix|xrdcl|s3|auto` on `hpack`, `hunpack`, `hmerge`, and `hdup`.

For remote backends (`s3://`, `root://`), pass `--remote` so SquashFS, SQLite, and other metadata are built or read from a local staging directory and synced with remote storage when the operation completes. ZIP volumes are always read and written directly through the selected backend.

Use `--remote=URI` when the archive metadata and ZIP live on remote storage but you keep a local `archive_prefix` label (same shorthand as `--zip-prefix=URI` on `hpack`). Example:

```bash
hpack /local/staging/ myarchive --remote=root://eos.example.org//eos/project/backups/
hunpack /local/staging/ myarchive /restore/ --remote=root://eos.example.org//eos/project/backups/
```

Use `--zip-prefix=URI` to store ZIP volumes under a separate prefix while keeping SquashFS and metadata on the local `archive_prefix`. The ZIP prefix is recorded in `archive.json` so restore tools can find it automatically.

Pass `--authz=TOKEN` to append `?authz=TOKEN` to each `root://` or `xrd://` URL when a remote ZIP volume is opened (and on the stat, prepare, and existence checks for that path). If the URL already has a query string, `&authz=TOKEN` is used. The token is not written into `archive.json`.

```bash
hpack /home/user/data/ /backup/ myarchive \
  --zip-prefix=root://eos.example.org//eos/project/ --authz="$TOKEN"
hunpack /backup/ myarchive /restore/data/ \
  --zip-prefix=root://eos.example.org//eos/project/ --authz="$TOKEN"
```

#### XRootD tape staging

Archives on tape-backed EOS or other XRootD storage may report files as **offline** until they are recalled from tape. Before reading any `root://` path, HPACK calls XRootD **Stat** and checks the **Offline** flag. When set, it sends a **prepare (stage)** request and waits until the file is online, printing elapsed time at regular intervals.

This applies automatically when restoring, mounting, deduplicating, or reading ZIP volumes from a `root://` prefix — for example:

```bash
# Fetch archive.sqsh from EOS (may wait for tape recall)
hunpack root://eos.example.org//eos/project/ myarchive /restore/data/ --remote

# ZIP volumes on EOS while metadata is local
hunpack /backup/ myarchive /restore/data/ --zip-prefix=root://eos.example.org//eos/project/
```

Example console output when a file is on tape:

```
File is offline (tape): root://eos.example.org//eos/project/myarchive/archive.sqsh
Requesting prepare (stage)...
Waiting for tape staging... elapsed 0m 15s
Waiting for tape staging... elapsed 0m 30s
File is online after waiting 1m 05s.
```

Each file is prepared individually (`archive.sqsh`, each `archive.N.zip`, …). Online files are opened immediately with no extra messages.

Optional tuning:

| Variable | Default | Purpose |
|----------|---------|---------|
| `HPACK_XRDCL_PREPARE_POLL_SEC` | 5 | Seconds between Stat polls while waiting |
| `HPACK_XRDCL_PREPARE_REPORT_SEC` | 10 | Seconds between progress messages |

Requires XRootD client support at build time (`-DENABLE_XRDCL_ZIP_IO=ON`, XrdCl library found). There is no timeout — staging may take as long as the storage system needs.

#### S3 object mode

When `source_dir` (for `hpack`) or `target_dir` (for `hunpack`) is an `s3://` URI, HPACK runs in **object mode**: it backs up or restores S3 object keys only — no POSIX permissions, extended attributes, or symlinks. Suited to bucket snapshots, migration between buckets, and archival of object stores.

**Backup from S3:**

```bash
# Local archive metadata, objects streamed from S3
hpack s3://my-bucket/data/ /backup/ myarchive

# Fully remote archive
hpack s3://my-bucket/data/ s3://archive-bucket/hpack/ myarchive --remote

# Local metadata, ZIP volumes on S3
hpack s3://my-bucket/data/ /backup/ myarchive --zip-prefix=s3://bulk-bucket/hpack/
```

`hpack` lists all objects under the source prefix recursively, compresses each payload into ZIP volumes, and builds a minimal SquashFS tree of sparse placeholders (directory layout only). `archive.json` records `"source_type": "s3"` and `"object_mode": true`.

**Restore to S3:**

```bash
hunpack /backup/ myarchive s3://my-bucket/restored/
hunpack /backup/ myarchive s3://my-bucket/restored/ --zip-prefix=s3://bulk-bucket/hpack/
```

For object-mode archives, `hunpack` skips `unsquashfs` and uploads each ZIP member to the destination prefix (existing keys are overwritten).

**Object mode limitations:**

- No incremental backups (`--ref`) or incremental restore (`--base`)
- No selective extraction (`-e`) on restore
- `--xattrs` and `--min-size` are ignored on backup (all payloads go to ZIP)
- Requires S3 support at build time (`-DENABLE_S3_STORAGE=ON`, libcurl) and standard AWS credentials

#### Package source mode

When `source` is a **tar/tar.gz/rpm file** or an **`http(s)://` URL** pointing at one, `hpack` streams the archive in a single pass: libarchive reads headers and payload sequentially, large members are ZSTD-compressed straight into ZIP, and small members (below `--min-size`) are written to a temporary staging tree for SquashFS inline pack only. There is no full “extract everything to disk, walk the tree, repack” step.

```bash
# Local tarball
hpack ./release.tar.gz /backup/ myrelease

# Remote RPM (HTTP Range used by the download layer for resume)
hpack https://example.org/dist/app-1.0.rpm /backup/ app-1.0

# Same split as directory backups: use --min-size for ZIP vs SquashFS threshold
hpack ./tree.tar.gz /backup/ myrelease --min-size=1048576
```

`archive.json` records `"source_type": "package"`. Restore with normal `hunpack`.

**Package mode limitations:**

- No incremental backups (`--ref`)
- No dry-run histogram (`--dry-run`) on package sources
- No `--xattrs` from tar PAX headers (yet)
- Tar/rpm parsing is sequential (one streaming pass over the archive)
- Requires libarchive at build time (`-DENABLE_PACKAGE_SOURCE=ON`, default when libarchive is found)

Options:
- `-n, --dry-run`   Scan source only; print file size histogram (no archive)
- `--remote`         Sync SquashFS/metadata with remote `archive_prefix` (required for remote URIs)
- `--remote=URI`     Remote archive at URI (local `archive_prefix`; uploads metadata + uses remote ZIP)
- `--zip-prefix=URI` Store ZIP volumes under a separate prefix (local or remote)
- `--authz=TOKEN`    Append `?authz=TOKEN` to each `root://` or `xrd://` ZIP open
- `--exclude-suffix=SUFFIX[,...]`  Skip files whose names end with `SUFFIX` (repeatable)
- `--exclude-pattern=REGEX`        Skip files whose relative path matches `REGEX` (repeatable, extended)
- `--ref <prefix> <name>`  Use reference archive for incremental backup
- `-d, --debug`     Enable debug output (especially for symlink handling)
- `-f, --force`     Overwrite an existing archive directory
- `-s, --silent`    Suppress all output except errors
- `-j, --json`      Write detailed statistics to archive.json
- `--min-size=N`    Minimum file size in bytes to store in ZIP archive
- `--capsule`       Write Capsule layout (`namespace.sqsh`, `manifest.json`, `payloads/`) instead of legacy `archive.*` names
- `--volume-size=N` Split ZIP archive into volumes (e.g. `10G`, `512M`)
- `--zstd-level=N`  Set Zstandard compression level (1-22, default: 3)
- `--keep-sparse`   Keep temporary sparse tree after backup (debug)
- `-h, --help`      Show help message

Example:
```bash
# Inspect file sizes before choosing --min-size
./hpack /home/user/data/ --dry-run --min-size=4096

# Full backup
./hpack /home/user/data/ /backup/ myarchive

# Incremental backup
./hpack /home/user/data/ /backup/ myarchive --ref /backup/ previous

# Backup to remote EOS (SquashFS/metadata staged locally, uploaded at end)
./hpack /home/user/data/ root://eos.example.org//eos/project/ myarchive --remote

# Local SquashFS/metadata, ZIP on remote EOS
./hpack /home/user/data/ /backup/ myarchive --zip-prefix=root://eos.example.org//eos/project/

# S3 object snapshot (see S3 object mode above)
./hpack s3://my-bucket/data/ /backup/ myarchive

# Package archive (see Package source mode above)
./hpack ./release.tar.gz /backup/ myrelease --min-size=4096
./hpack https://example.org/dist/app.rpm /backup/ app

# Capsule layout (see Capsule format below)
./hpack /home/user/data/ /backup/ myarchive --capsule

# Silent operation with JSON stats
./hpack /home/user/data/ /backup/ myarchive -j

# Exclude build artifacts and cache trees
./hpack /home/user/data/ /backup/ myarchive \
  --exclude-suffix=.o,.tmp --exclude-pattern='.*/\.git/.*'

# Skip entire subtrees marked with .nobackup (touch dirname/.nobackup)
./hpack /home/user/data/ /backup/ myarchive
```

**Scan exclusions:** `--exclude-suffix` and `--exclude-pattern` apply during the scan phase (and `--dry-run`). Directories that contain a `.nobackup` marker file are omitted entirely — useful for cache or scratch trees without listing every file.

Features:
- Real-time progress reporting for each operation phase
- Detailed timing information for each processing step
- Tracks file counts by type (regular, directories, symlinks, special)
- Reports compression ratios and data sizes
- Preserves exact symlink targets
- Support for incremental backups using reference archives
- Optional JSON output with detailed statistics
- Handles existing directories in force mode

#### Output Files

The backup process creates several files (legacy names shown; Capsule equivalents in [Capsule format](#capsule-format)):

- `archive.sqsh` / `namespace.sqsh`: sparse file structure and small-file payloads
- `archive.zip` / `payloads/payload-*.zip`: compressed large-file payloads
- `archive.log`: detailed operation log
- `archive.json` / `manifest.json`: statistics and layout metadata (`zip_prefix` when ZIP is stored separately; object-mode archives include `"source_type": "s3"`)
- `archive.deleted`: list of deleted items in incremental backups

#### hpack Notes

- Archive names must not contain `/`
- Target directories must not exist unless using force mode
- Progress bars are shown on terminal only
- Logs contain all output except progress bars
- JSON statistics include timing, file counts, and compression details
- Incremental backups track and report deleted items

### hdup — Deduplication Analysis and Apply

Analyzes an existing hpack archive for duplicate file content between ZIP and SquashFS, reports how much space could be reclaimed, and optionally rewrites the archive in place.

`hdup` fingerprints payload data with **XXHash64**. Duplicates are paths whose content already exists elsewhere in the archive (same hash and size). By default the tool is **measure-only**; use `--apply` to rewrite the archive.

**What `--apply` does:**

| Store | Action |
|-------|--------|
| **SquashFS** | Replace duplicate payload paths with hard links to their canonical path (requires squashfs-tools-ng at build time) |
| **ZIP** | Remove duplicate entries without recompression (canonical entry is kept) |

SquashFS entries at or above `min_size_bytes` are sparse placeholders in the image; only smaller payload files are hashed and deduplicated in SquashFS. Hard link aliases share an inode and are counted once when re-measuring after apply.

```bash
hdup <archive_prefix> <archive_name> [options]
```

Arguments:

- `archive_prefix` — directory where archives are stored (e.g. `/backup/`)
- `archive_name` — archive name (e.g. `myarchive`)

Options:

- `--min-size=N` — Override `min_size_bytes` for **measurement only** (default: value from `archive.json`; apply always uses `archive.json`)
- `-j, --jobs=N` — Parallel workers for ZIP hashing (default: hardware concurrency)
- `-v, --verbose` — List duplicate ZIP and SquashFS paths with canonical targets
- `--apply` — Rewrite the archive (SquashFS hard links + drop duplicate ZIP entries)
- `--remote` — Fetch `archive.sqsh` locally when `archive_prefix` is a remote URI
- `--authz=TOKEN` — Append `?authz=TOKEN` to each `root://` or `xrd://` ZIP open
- `-h, --help` — Show help message

Example:

```bash
# Measure deduplication potential (archive unchanged)
./hdup /backup/ myarchive --min-size=4096

# Show which paths are duplicates
./hdup /backup/ myarchive -v

# Apply deduplication in place
./hdup /backup/ myarchive --apply

# Remote archive (SquashFS staged locally for rewrite)
./hdup root://eos.example.org//eos/project/ myarchive --remote --apply
```

**Measure output** includes a per-store summary (duplicate file count, reclaimable size, and percentage of total archive content). A recommendation is printed when reclaimable volume is **≥ 10%** of scanned archive content.

**Apply output** shows progress bars for the SquashFS rewrite and ZIP copy phases, then reports how many hard links and ZIP entries were removed.

Exit status (measure-only):

- `0` — reclaimable volume below 10%, or successful `--apply`
- `1` — deduplication recommended (≥ 10%), or error

Notes:

- Run `hdup` after `hpack` on an existing archive; it does not replace backup creation
- Re-measuring after a successful `--apply` should show no remaining SquashFS duplicates for hard-linked paths
- Cross-store duplicates whose canonical copy lives only in ZIP remain in SquashFS as separate payloads until removed by other means

### hunpack — Backup Restoration

Restores a backup created by hpack, preserving all file attributes and structure. For S3 object-mode archives, use an `s3://` target (see [S3 object mode](#s3-object-mode) under `hpack`).

```bash
hunpack <archive_prefix> <archive_name> <target_dir> [options]
hunpack <archive_prefix> <archive_name> s3://bucket/prefix/ [options]
hunpack <archive_prefix> <archive_name> -l
```

Arguments:
- `archive_prefix` — directory where archives are stored (e.g. `/backup/`)
- `archive_name` — archive name (e.g. `myarchive`)
- `target_dir` — directory where files will be restored, or `s3://bucket/prefix/` for object-mode restore

Options:
- `--remote`           Fetch SquashFS/metadata from remote `archive_prefix` (required for remote URIs)
- `--remote=URI`       Fetch from remote URI when metadata is remote but `archive_prefix` is local
- `--zip-prefix=URI`   ZIP volume prefix (default: `archive_prefix` or `archive.json`)
- `--authz=TOKEN`      Append `?authz=TOKEN` to each `root://` or `xrd://` ZIP open
- `--zip-base-prefix=URI`  ZIP prefix for `--base` archive
- `-f, --force`         Force extraction even if target directory exists
- `-s, --silent`        Suppress all output except errors
- `-l`                  List contents of the SquashFS image
- `-li`                 List contents with detailed inode information
- `-e EXTRACT_FILE`     Only extract files/directories listed in EXTRACT_FILE
                       (supports regular expressions)
- `--base <prefix> <name>`  Full backup archive for incremental restore
- `--min-size=N_BYTES`  Minimum file size in bytes to override from ZIP archive
                       (smaller files are kept from SquashFS image)
- `-h, --help`          Show help message

Example:
```bash
# Extract all files
./hunpack /backup/ myarchive /restored/data/ --min-size=4096

# Restore S3 object-mode archive to a bucket prefix
./hunpack /backup/ myarchive s3://my-bucket/restored/

# List contents
./hunpack /backup/ myarchive -l

# List contents with details
./hunpack /backup/ myarchive -li

# Restore incremental backup
./hunpack /backup/ incr /restored/data/ --base /backup/ full

# Restore from remote storage
./hunpack root://eos.example.org//eos/project/ myarchive /restored/data/ --remote

# Local metadata prefix, remote archive via --remote=URI
./hunpack /local/staging/ myarchive /restored/data/ --remote=root://eos.example.org//eos/project/

# Local metadata, ZIP on remote (auto-detected from archive.json if omitted)
./hunpack /backup/ myarchive /restored/data/
```

Features:
- Restores all file types (regular, directories, symlinks, special)
- Preserves original file attributes and timestamps
- Shows progress during restoration
- Handles existing target directories in force mode
- Supports selective extraction using file lists
- Parallel processing for efficient restoration
- S3 object-mode restore uploads ZIP members directly to an `s3://` prefix (no POSIX tree)

### hmount — Backup Mounting

Mounts the SquashFS image read-only for browsing or verification. Small files and directory structure are visible; large files appear as sparse placeholders (payload is in ZIP).

```bash
hmount <archive_prefix> <archive_name> <mount_point> [options]
hmount <archive_prefix> <archive_name> --diff DIR
hmount -u <mount_point>
```

Arguments:
- `archive_prefix` — directory where archives are stored (e.g. `/backup/`)
- `archive_name` — archive name (e.g. `myarchive`)
- `mount_point` — directory where the filesystem will be mounted

Options:
- `-u, --unmount`       Unmount previously mounted backup
- `--remote`            Fetch archive.sqsh from remote `archive_prefix` (required for remote URIs)
- `--remote=URI`        Fetch from remote URI when `archive_prefix` is local
- `--zip-prefix=URI`    ZIP volume prefix (for archive existence checks)
- `--authz=TOKEN`       Append `?authz=TOKEN` to each `root://` or `xrd://` ZIP open
- `--diff DIR`          Compare mounted contents with directory
- `--diff-archive <prefix> <name>`  Compare with another archive
- `-h, --help`          Show help message

Example:
```bash
# Mount a backup
./hmount /backup/ myarchive /mnt/backup/

# Remote metadata with local prefix label
./hmount /local/staging/ myarchive /mnt/backup/ --remote=root://eos.example.org//eos/project/

# Unmount
./hmount -u /mnt/backup/

# Compare with directory
./hmount /backup/ myarchive --diff /old/data/

# Compare two archives
./hmount /backup/ v1 /mnt/a/ --diff-archive /backup/ v2
```

Features:
- Read-only mounting of SquashFS (`archive.sqsh`)
- Easy verification of backup tree and small files
- Supports both root and non-root operation
- Automatic cleanup on unmount
- Directory comparison capabilities
- Archive-to-archive comparison

### hfs — Full read-only mount

FUSE mount that combines SquashFS with on-demand extraction from ZIP volumes. Use `hfs` when you need to **read large files** without a full restore; use `hmount` when browsing the tree and small files is enough.

```bash
hfs <archive_prefix> <archive_name> <mountpoint> [options]
```

Options:
- `--overlay` — stack a writable kernel overlay on the read-only hfs view (requires `sudo`; writes go to `../upper`, work dir `../work`)
- `--upperdir=PATH` / `--workdir=PATH` — custom overlay upper and work directories
- `--remote` / `--remote=URI` — fetch SquashFS and metadata from remote storage
- `--zip-prefix=URI` — ZIP volume prefix override
- `--authz=TOKEN` — append `?authz=TOKEN` to each `root://` or `xrd://` ZIP open
- `--min-size=N` — threshold for ZIP vs SquashFS (default: `min_size_bytes` from archive metadata)
- `-h, --help` — show help

Example:
```bash
hfs /local/staging/ myarchive /mnt/data/ --remote=root://eos.example.org//eos/project/

# Writable overlay for rsync / incremental staging (archive stays read-only underneath)
sudo hfs /backup/ myarchive /staging/merged --overlay
```

Requires FUSE3 at build time. Works with both legacy and Capsule layouts (`archive.sqsh` or `namespace.sqsh`). Runs in the foreground until interrupted.

### Capsule format

Capsule is an optional archive naming layout for software catalogs and HTTP distribution. The **dual-store model is unchanged** (SquashFS tree + ZSTD ZIP payloads); only artifact names and metadata differ.

| Role | Legacy HPACK | Capsule (`capsule-hpack-v1`) |
|------|----------------|------------------------------|
| SquashFS image | `archive.sqsh` | `namespace.sqsh` |
| Metadata | `archive.json` | `manifest.json` |
| Large-file payloads | `archive.zip` (+ volumes) | `payloads/payload-0001.zip` (+ `payloads/payloads.manifest`) |

Create Capsule archives with `hpack --capsule`, `capsule create`, or `rpack create --capsule`. Restore, mount, merge, deduplicate, and purge tools **auto-detect** the layout from files present under the archive directory.

Catalog layout on disk:

```text
software-root/
└── project/
    └── package/
        └── version/
            ├── namespace.sqsh
            ├── manifest.json
            └── payloads/
                ├── payload-0001.zip
                └── payloads.manifest
```

### capsule — publish and serve

[`capsule`](man/capsule.1) manages a software catalog under a configured **software-root** (same JSON config as `rpack`: `$HOME/.config/cern-hpack`). It always publishes **Capsule layout** and serves versions over HTTP for `capsulefs` clients.

```bash
capsule config /data/software
capsule ls [-l] [project] [package]
capsule delete <project> [<package> [<version>]]
capsule create <src> <project> <package> <version> [--min-size=256K] [--debug] [--no-dedup]
capsule publish <src> <project> <package> <version>   # alias for create
capsule server [port] [--cache-quota=10G]
capsule serve 8080                                    # alias for server
capsule cache status
capsule cache clean --all
capsule cache clean <project> [<package> [<version>]]
```

`create` / `publish` accept the same sources as `hpack`: directories, tar/tar.gz/rpm files, and `http(s)://` URLs. After a successful `hpack` run, `capsule create` runs `hdup --apply` by default; pass `--no-dedup` to skip.

**Server cache** (for on-demand raw ZIP member serving) is configured with:

| Variable | Purpose |
|----------|---------|
| `RPACK_SERVER_CACHE` | Cache root directory |
| `HPACK_TMPDIR` | Fallback cache: `$HPACK_TMPDIR/rpack-server` |
| `RPACK_SERVER_CACHE_MAX` | Max cache size (default `10G`) |

Example workflow:

```bash
capsule config /data/software
capsule create ./myapp-1.0.0 myproj myapp 1.0.0
capsule server 8080 &
capsulefs mount http://localhost:8080/myproj/myapp/1.0.0 /mnt/myapp
# ... use /mnt/myapp ...
capsulefs umount /mnt/myapp
```

### capsulefs — HTTP FUSE mount

[`capsulefs`](man/capsulefs.1) is the read-only FUSE client for Capsule archives served by `capsule server` (or `rpack server` when the version directory uses Capsule layout). Small files come from `namespace.sqsh`; large files are fetched on demand from `payloads/` with HTTP range reads.

```bash
capsulefs mount <server-url> <mountpoint>
capsulefs umount <mountpoint>
```

Client extract cache: `~/.cache/capsulefs` (or `/var/cache/capsulefs` as root). The mount runs in the foreground until interrupted.

```bash
capsulefs mount http://catalog.example.org:8080/myproject/myapp/1.0.0 /mnt/myapp
```

Requires FUSE3 at build time.

### rpack — legacy catalog CLI

[`rpack`](man/rpack.1) shares the same software-root config and HTTP server/cache commands as `capsule`, but supports **both** legacy and Capsule layouts (`rpack create --capsule`). Use `rpack mount` for a built-in FUSE client; for new Capsule-only catalogs, prefer `capsule` + `capsulefs`.

```bash
rpack config /data/software
rpack create <src> <project> <package> <version> [--capsule] [--min-size=256K]
rpack server [port] [--cache-quota=10G]
rpack mount http://localhost:8080/myproj/myapp/1.0.0 /mnt/myapp
```

See `man capsule(1)`, `man capsulefs(1)`, and [`html/index.html`](html/index.html#capsule) for the full guide.

### hmerge — Merge Backups

Combines a full backup and an incremental backup into a new standalone full backup.

```bash
hmerge <base_prefix> <base_name> <incr_prefix> <incr_name> <output_prefix> <output_name> [options]
```

Options:
- `--remote`  Stage SquashFS/metadata locally and sync with remote storage (required for remote URIs)
- `--zip-prefix=URI`  ZIP volume prefix for base/incr/output (default: each archive prefix or archive.json)
- `--authz=TOKEN`  Append `?authz=TOKEN` to each `root://` or `xrd://` ZIP open
- `-f, --force`  Overwrite an existing output directory

Example:
```bash
./hmerge /backup/ full /backup/ incr /backup/ merged -f
```

### hpackd — Backup agent

`hpackd` is a systemd-friendly backup agent that reads `/etc/hpackd.conf` (JSON), discovers POSIX source directories, schedules full and incremental backups, and runs `hpack` with configurable parallelism.

```bash
hpackd -c /etc/hpackd.conf
systemctl enable --now hpackd.timer
```

Source discovery:

- `/cern/home/f/foo` — backup that directory
- `/cern/home/` — backup each direct child directory
- `/cern/home/*/` — expand with `ls -d` and backup matching directories

Archives mirror the source hierarchy under `archive_target` with a timestamp archive name:

```text
/cern/home/f/foo  →  /backup/cern/home/f/foo/2025-06-18_14-30-00/
```

Per-source state is stored in `.hpackd.json` in the source tree. Remote archive options (`--remote`, `root://`, `s3://`, `--zip-prefix`) are supported via the JSON configuration.

Example configuration files (under `config/` in the source tree, installed to `share/doc/cern-hpack/`):

| File | Scenario |
|------|----------|
| `hpackd.conf.example` | Full reference with all supported keys |
| `hpackd.conf.local.example` | Minimal local POSIX backup to `archive_target` |
| `hpackd.conf.multi-user.example` | Fixed path, trailing slash, and wildcard discovery |
| `hpackd.conf.remote-eos.example` | Remote EOS/XRootD archive with `zip_prefix` |
| `hpackd.conf.s3.example` | Remote S3 archive with `storage_backend` |
| `hpackd.conf.tuning.example` | Per-source `volume_size`, `min_size`, and `zstd_level` |

See also `man hpackd(1)`.

### hpackctl — Backup controller UI

`hpackctl` is a Go HTTP dashboard for `hpackd`. It edits the same JSON config, sets full and incremental intervals and source paths, and exposes **Enable**, **Backup Now**, and **Disable**. The UI also shows live job progress, archive-size histograms, disk usage, and the agent log.

```bash
hpackctl -c /etc/hpackd.conf -l :8088
# then open http://localhost:8088
systemctl enable --now hpackctl.service
```

Enable/Disable write the `enabled` flag in `/etc/hpackd.conf` and, when `systemctl` is available, toggle `hpackd.timer`. Backup Now runs `hpackd --force` (optionally for one source).

See also `man hpackctl(1)`.

### hcrypt — Encrypted Filesystem Management

The `hcrypt` command provides tools for managing encrypted filesystem images using LUKS encryption.

```bash
# Create an encrypted image
hcrypt image <archive-dir> <image-path> [--zstd] [--key-file <file>] [--mount <dir>]

# Mount an encrypted image
hcrypt mount <image-path> <mount-point> [--key-file <file>]

# Unmount an encrypted image
hcrypt umount <image-path> <mount-point>
```

#### Create an Encrypted Image

Creates a new LUKS-encrypted filesystem image from a directory:
- `<archive-dir>`: Directory to backup
- `<image-path>`: Path where the image will be created
- `[--zstd]`: Optional flag to compress the image with zstd
- `[--key-file <file>]`: Path to the LUKS key file (default: /etc/hcrypt.key)
- `[--mount <dir>]`: Optional directory to use as temporary mount point during image creation

#### Mount an Encrypted Image

Mounts an encrypted image for read-write access:
- `<image-path>`: Path to the encrypted image (or .zst compressed image)
- `<mount-point>`: Directory where the image will be mounted
- `[--key-file <file>]`: Path to the LUKS key file (default: /etc/hcrypt.key)

If the image is compressed with zstd, it will be automatically decompressed before mounting.

#### Unmount an Encrypted Image

Unmounts a previously mounted encrypted image:
- `<image-path>`: Path to the encrypted image
- `<mount-point>`: Directory where the image is mounted

If the image was decompressed from a zstd archive, the decompressed file will be automatically removed after unmounting.

Features:
- LUKS encryption for secure storage
- Optional zstd compression
- Automatic handling of compressed images
- Support for custom key files
- Cleanup of temporary files
- Progress reporting during operations
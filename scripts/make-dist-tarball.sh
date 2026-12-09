#!/usr/bin/env bash
set -euo pipefail

PROJECT_NAME="${1:?usage: $0 PROJECT_NAME PROJECT_VERSION OUT_DIR}"
PROJECT_VERSION="${2:?usage: $0 PROJECT_NAME PROJECT_VERSION OUT_DIR}"
OUT_DIR="${3:?usage: $0 PROJECT_NAME PROJECT_VERSION OUT_DIR}"

if ! git rev-parse --show-toplevel >/dev/null 2>&1; then
    echo "error: must run from a git repository" >&2
    exit 1
fi

repo_root="$(git rev-parse --show-toplevel)"
cd "${repo_root}"

prefix="${PROJECT_NAME}-${PROJECT_VERSION}/"
tar_path="${OUT_DIR}/${PROJECT_NAME}-${PROJECT_VERSION}.tar"

required=(
    third_party/squashfs-tools-ng/include/simple_writer.h
    third_party/minizip-ng/CMakeLists.txt
    third_party/cpp-httplib/httplib.h
)

echo "Initializing git submodules..."
git submodule update --init --recursive

missing=()
for path in "${required[@]}"; do
    if [[ ! -f "${path}" ]]; then
        missing+=("${path}")
    fi
done
if ((${#missing[@]} > 0)); then
    echo "error: required submodule files missing after init:" >&2
    for path in "${missing[@]}"; do
        echo "  - ${path}" >&2
    done
    echo "Run: git submodule update --init --recursive" >&2
    exit 1
fi

minizip_patch="${repo_root}/cmake/patches/minizip-ng-mz_zip_set_comment.patch"
if [[ -f "${minizip_patch}" ]] &&
   ! grep -q 'memcpy(zip->comment, comment' third_party/minizip-ng/mz_zip.c; then
    echo "Applying minizip-ng patch..."
    patch -p1 -d third_party/minizip-ng < "${minizip_patch}"
fi

mkdir -p "${OUT_DIR}"

echo "Creating base tarball from git archive..."
git archive --format=tar --prefix="${prefix}" -o "${tar_path}" HEAD -- . \
    ':(exclude)gocryptfs' \
    ':(exclude)third_party/squashfs-tools-ng' \
    ':(exclude)third_party/minizip-ng' \
    ':(exclude)third_party/cpp-httplib'

append_submodule() {
    local subpath="$1"
    tar --transform "s,^${subpath},${prefix}${subpath}," \
        --exclude="${subpath}/.git*" \
        -rf "${tar_path}" "${subpath}"
}

echo "Appending third_party/squashfs-tools-ng..."
append_submodule "third_party/squashfs-tools-ng"

echo "Appending third_party/minizip-ng..."
append_submodule "third_party/minizip-ng"

echo "Appending third_party/cpp-httplib..."
append_submodule "third_party/cpp-httplib"

if [[ -f gocryptfs/main.go ]]; then
    echo "Appending gocryptfs..."
    tar --transform "s,^gocryptfs,${prefix}gocryptfs," \
        --exclude="gocryptfs/tests" \
        --exclude="gocryptfs/*.md" \
        --exclude="gocryptfs/.git*" \
        -rf "${tar_path}" gocryptfs
fi

echo "Verifying tarball contents..."
for path in "${required[@]}"; do
    if ! tar -tf "${tar_path}" "${prefix}${path}" >/dev/null 2>&1; then
        echo "error: tarball missing required path: ${prefix}${path}" >&2
        exit 1
    fi
done

echo "Compressing tarball..."
gzip -f "${tar_path}"

echo "Created ${OUT_DIR}/${PROJECT_NAME}-${PROJECT_VERSION}.tar.gz"

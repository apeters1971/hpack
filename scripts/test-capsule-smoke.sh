#!/usr/bin/env bash
# Smoke-test Capsule publish workflow on Linux (requires built binaries + squashfs-tools).
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
BUILD="${BUILD_DIR:-${ROOT}/build}"
export PATH="${BUILD}:${PATH}"

for bin in hpack hunpack hdup capsule capsulefs rpack; do
    if [[ ! -x "${BUILD}/${bin}" ]]; then
        echo "Missing ${BUILD}/${bin}; run: cmake -DBUILD_TESTING=ON .. && make ${bin}" >&2
        exit 1
    fi
done

WORK="$(mktemp -d /tmp/capsule-smoke.XXXXXX)"
SOFTWARE="${WORK}/software"
SRC="${WORK}/src"
MNT="${WORK}/mnt"
cleanup() { rm -rf "${WORK}"; }
trap cleanup EXIT

mkdir -p "${SRC}/bin"
echo '#!/bin/sh' > "${SRC}/bin/hello"
echo 'echo capsule-smoke-ok' >> "${SRC}/bin/hello"
chmod +x "${SRC}/bin/hello"

echo "== hpack --capsule =="
hpack "${SRC}/" "${WORK}/" smoke --capsule --min-size=1 -f
test -f "${WORK}/smoke/namespace.sqsh"
test -f "${WORK}/smoke/manifest.json"
test -f "${WORK}/smoke/payloads/payload-0001.zip"
grep -q capsule-hpack-v1 "${WORK}/smoke/manifest.json"

echo "== hunpack restore =="
REST="${WORK}/restored"
mkdir -p "${REST}"
hunpack "${WORK}/" smoke "${REST}/" --min-size=1 -f
test -x "${REST}/bin/hello"
grep -q capsule-smoke-ok "${REST}/bin/hello"

echo "== capsule catalog =="
mkdir -p "${SOFTWARE}"
capsule config "${SOFTWARE}"
capsule create "${SRC}/" smokeproj smokepkg 1.0.0 --min-size=1
test -f "${SOFTWARE}/smokeproj/smokepkg/1.0.0/namespace.sqsh"

echo "== capsule server + HTTP fetch =="
capsule server 18080 &
SERVER_PID=$!
sleep 1
curl -sf "http://127.0.0.1:18080/smokeproj/smokepkg/1.0.0/manifest.json" | grep -q capsule-hpack-v1
kill "${SERVER_PID}"
wait "${SERVER_PID}" 2>/dev/null || true

if [[ "${RUN_CAPSULEFS_MOUNT:-0}" == "1" ]]; then
    echo "== capsulefs mount (requires FUSE + user_allow_other or root) =="
    mkdir -p "${MNT}"
    capsule server 18081 &
    SERVER_PID=$!
    sleep 1
    capsulefs mount "http://127.0.0.1:18081/smokeproj/smokepkg/1.0.0" "${MNT}" &
    MOUNT_PID=$!
    sleep 2
    test -x "${MNT}/bin/hello"
    kill "${MOUNT_PID}" 2>/dev/null || true
    capsulefs umount "${MNT}" || fusermount3 -u "${MNT}" || umount "${MNT}"
    kill "${SERVER_PID}"
    wait "${SERVER_PID}" 2>/dev/null || true
else
    echo "== skipping capsulefs mount (set RUN_CAPSULEFS_MOUNT=1 to enable) =="
fi

echo "Capsule smoke test passed."

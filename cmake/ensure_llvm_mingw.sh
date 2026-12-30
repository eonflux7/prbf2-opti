#!/usr/bin/env bash
# Ensure a pinned, SHA-256-verified llvm-mingw toolchain is available locally
# and print its root directory on stdout.
set -euo pipefail

LLVM_MINGW_TAG="${LLVM_MINGW_TAG:-20261215}"
LLVM_MINGW_FLAVOR="${LLVM_MINGW_FLAVOR:-ucrt}"
LLVM_MINGW_ARCHIVE="llvm-mingw-${LLVM_MINGW_TAG}-${LLVM_MINGW_FLAVOR}-ubuntu-22.04-x86_64.tar.xz"
LLVM_MINGW_URL="https://github.com/mstorsjo/llvm-mingw/releases/download/${LLVM_MINGW_TAG}/${LLVM_MINGW_ARCHIVE}"
LLVM_MINGW_SHA256="7f4e94c4c3a22644d55d161c15c3c0cb4aae2373a83af87e460bb8c0af7058be"

# Respect explicit override from caller/CI if already provisioned
if [ -n "${LLVM_MINGW_DIR:-}" ] && [ -x "${LLVM_MINGW_DIR}/bin/i686-w64-mingw32-clang++" ]; then
  printf '%s\n' "${LLVM_MINGW_DIR}"
  exit 0
fi

HOST_ARCH="$(uname -m)"
if [ "$HOST_ARCH" != "x86_64" ]; then
  echo "ERROR: Auto-download currently pins x86_64 llvm-mingw; set LLVM_MINGW_DIR manually on ${HOST_ARCH}." >&2
  exit 1
fi

CACHE_ROOT="${PR_TOOLCHAIN_CACHE:-${XDG_CACHE_HOME:-$HOME/.cache}/prbf2-opti}"
DEST_DIR="${CACHE_ROOT}/llvm-mingw-${LLVM_MINGW_TAG}-${LLVM_MINGW_FLAVOR}"
TARBALL_PATH="${CACHE_ROOT}/${LLVM_MINGW_ARCHIVE}"

if [ -x "${DEST_DIR}/bin/i686-w64-mingw32-clang++" ]; then
  printf '%s\n' "${DEST_DIR}"
  exit 0
fi

mkdir -p "${CACHE_ROOT}"

if [ ! -f "${TARBALL_PATH}" ]; then
  echo "==> Downloading ${LLVM_MINGW_ARCHIVE} (LLVM 23.1.8)..." >&2
  curl -fsSL -o "${TARBALL_PATH}.tmp" "${LLVM_MINGW_URL}"
  mv -f "${TARBALL_PATH}.tmp" "${TARBALL_PATH}"
fi

ACTUAL_SHA256="$(sha256sum "${TARBALL_PATH}" | awk '{print $1}')"
if [ "${LLVM_MINGW_TAG}" = "20261215" ] && [ "${LLVM_MINGW_FLAVOR}" = "ucrt" ]; then
  if [ "${ACTUAL_SHA256}" != "${LLVM_MINGW_SHA256}" ]; then
    echo "ERROR: SHA-256 mismatch for ${TARBALL_PATH}" >&2
    echo "  expected: ${LLVM_MINGW_SHA256}" >&2
    echo "  actual:   ${ACTUAL_SHA256}" >&2
    rm -f "${TARBALL_PATH}"
    exit 1
  fi
fi

echo "==> Extracting llvm-mingw ${LLVM_MINGW_TAG} (${LLVM_MINGW_FLAVOR}) into ${DEST_DIR}" >&2
TMP_EXTRACT="$(mktemp -d "${CACHE_ROOT}/extract.XXXXXX")"
trap 'rm -rf "${TMP_EXTRACT}"' EXIT
tar -xJf "${TARBALL_PATH}" -C "${TMP_EXTRACT}" --strip-components=1
if [ ! -x "${DEST_DIR}/bin/i686-w64-mingw32-clang++" ]; then
  rm -rf "${DEST_DIR}"
  mv "${TMP_EXTRACT}" "${DEST_DIR}"
fi
trap - EXIT

printf '%s\n' "${DEST_DIR}"

#!/usr/bin/env bash
# Reproducibly cross-compile 32-bit Windows BF2OpenAL.dll (OpenAL Soft 1.25.2)
# with EAX 3.0/5.0, embedded Default HRTF, output limiter, alcReopenDeviceSOFT,
# and BF2/PR compatibility patches (LGPL-2.0+).
set -euo pipefail

OPENAL_DIR="$(cd "$(dirname "$0")" && pwd)"
RUNTIME_DIR="$(cd "$OPENAL_DIR/.." && pwd)"
REPO_ROOT="$(cd "$RUNTIME_DIR/.." && pwd)"
OUT_DIR="$RUNTIME_DIR/build"
CACHE_DIR="$OUT_DIR/openal-cache"
WORK_DIR="$OUT_DIR/openal-work"
TOOLCHAIN="${PR_TOOLCHAIN:-llvm}"

VERSION="1.25.2"
TARBALL="openal-soft-${VERSION}.tar.bz2"
URL="https://openal-soft.org/openal-releases/${TARBALL}"
EXPECTED_SHA256="1dbaac44e7579d5bc8847ca8db4b2e8b9fd3961041f35ee20def4958301e1089"

mkdir -p "$OUT_DIR" "$CACHE_DIR" "$WORK_DIR"

TARBALL_PATH="$CACHE_DIR/$TARBALL"
if [ ! -f "$TARBALL_PATH" ]; then
  echo "==> Downloading OpenAL Soft ${VERSION} (${URL})"
  curl -fsSL -o "$TARBALL_PATH.tmp" "$URL"
  mv "$TARBALL_PATH.tmp" "$TARBALL_PATH"
fi

ACTUAL_SHA256="$(sha256sum "$TARBALL_PATH" | awk '{print $1}')"
if [ "$ACTUAL_SHA256" != "$EXPECTED_SHA256" ]; then
  echo "ERROR: SHA-256 mismatch for $TARBALL_PATH" >&2
  echo "  expected: $EXPECTED_SHA256" >&2
  echo "  actual:   $ACTUAL_SHA256" >&2
  exit 1
fi

SRC_DIR="$WORK_DIR/openal-soft-${VERSION}"
BUILD_DIR="$WORK_DIR/build-win32-${TOOLCHAIN}"

rm -rf "$SRC_DIR" "$BUILD_DIR"
echo "==> Extracting ${TARBALL} (SHA-256 verified)"
tar -xjf "$TARBALL_PATH" -C "$WORK_DIR"

echo "==> Applying BF2/PR compatibility patches"
for patch_file in "$OPENAL_DIR"/patches/*.patch; do
  echo "    - $(basename "$patch_file")"
  patch -d "$SRC_DIR" -p1 < "$patch_file"
done

EXTRA_CMAKE_ARGS=()
case "$TOOLCHAIN" in
  llvm)
    LLVM_MINGW_DIR="$(bash "$REPO_ROOT/cmake/ensure_llvm_mingw.sh")"
    TOOLCHAIN_FILE="$REPO_ROOT/cmake/toolchain-llvm-mingw32.cmake"
    STRIP_BIN="$LLVM_MINGW_DIR/bin/llvm-strip"
    OBJDUMP_BIN="$LLVM_MINGW_DIR/bin/llvm-objdump"
    EXTRA_CMAKE_ARGS+=(
      "-DLLVM_MINGW_DIR=$LLVM_MINGW_DIR"
      "-DCMAKE_SHARED_LINKER_FLAGS=-fuse-ld=lld -static"
      "-DALSOFT_STATIC_LIBGCC=OFF"
      "-DALSOFT_STATIC_STDCXX=OFF"
      "-DALSOFT_STATIC_WINPTHREAD=OFF"
      "-DHAVE_WFUNCTION_EFFECTS=OFF"
    )
    ;;
  gcc)
    TOOLCHAIN_FILE="$REPO_ROOT/cmake/toolchain-gcc-mingw32.cmake"
    STRIP_BIN="i686-w64-mingw32-strip"
    OBJDUMP_BIN="i686-w64-mingw32-objdump"
    EXTRA_CMAKE_ARGS+=(
      "-DALSOFT_STATIC_LIBGCC=ON"
      "-DALSOFT_STATIC_STDCXX=ON"
      "-DALSOFT_STATIC_WINPTHREAD=ON"
    )
    ;;
  *)
    echo "ERROR: Unsupported PR_TOOLCHAIN='$TOOLCHAIN' (expected 'llvm' or 'gcc')" >&2
    exit 2
    ;;
esac

echo "==> Configuring OpenAL Soft ${VERSION} (win32 / i686-w64-mingw32 / toolchain=${TOOLCHAIN} / ALSOFT_EAX=ON)"
cmake -S "$SRC_DIR" -B "$BUILD_DIR" -G Ninja \
  -DCMAKE_TOOLCHAIN_FILE="$TOOLCHAIN_FILE" \
  "${EXTRA_CMAKE_ARGS[@]}" \
  -DCMAKE_BUILD_TYPE=Release \
  -DLIBTYPE=SHARED \
  -DALSOFT_EAX=ON \
  -DALSOFT_EMBED_HRTF_DATA=ON \
  -DALSOFT_UTILS=OFF \
  -DALSOFT_NO_CONFIG_UTIL=ON \
  -DALSOFT_EXAMPLES=OFF \
  -DALSOFT_TESTS=OFF \
  -DALSOFT_INSTALL=OFF \
  -DALSOFT_UPDATE_BUILD_VERSION=OFF \
  -DALSOFT_ENABLE_MODULES=OFF \
  -DCMAKE_CXX_SCAN_FOR_MODULES=OFF \
  -DALSOFT_BACKEND_WASAPI=ON \
  -DALSOFT_BACKEND_DSOUND=ON \
  -DALSOFT_BACKEND_WINMM=ON \
  -DALSOFT_BACKEND_PIPEWIRE=OFF \
  -DALSOFT_BACKEND_PULSEAUDIO=OFF \
  -DALSOFT_BACKEND_ALSA=OFF \
  -DALSOFT_BACKEND_JACK=OFF \
  -DALSOFT_BACKEND_OSS=OFF \
  -DALSOFT_BACKEND_SNDIO=OFF \
  -DALSOFT_BACKEND_WAVE=OFF \
  -DALSOFT_BACKEND_SDL2=OFF \
  -DALSOFT_BACKEND_SDL3=OFF \
  -DALSOFT_BACKEND_PORTAUDIO=OFF

echo "==> Building OpenAL32.dll -> BF2OpenAL.dll"
cmake --build "$BUILD_DIR" --target OpenAL --parallel

BUILT_DLL="$BUILD_DIR/OpenAL32.dll"
if [ ! -f "$BUILT_DLL" ]; then
  echo "ERROR: Expected built DLL at $BUILT_DLL" >&2
  exit 1
fi

cp "$BUILT_DLL" "$OUT_DIR/BF2OpenAL.dll"
"$STRIP_BIN" --strip-unneeded "$OUT_DIR/BF2OpenAL.dll"
cp "$SRC_DIR/COPYING" "$OUT_DIR/OpenAL-Soft-COPYING.txt"

cat > "$OUT_DIR/OpenAL-Soft-NOTICE.txt" <<EOF
BF2OpenAL.dll is a modified build of OpenAL Soft ${VERSION} (GNU LGPL v2 or later).
Upstream source: ${URL}
Upstream SHA-256: ${EXPECTED_SHA256}
Built with: ALSOFT_EAX=ON, ALSOFT_EMBED_HRTF_DATA=ON (32-bit Windows, static runtime, toolchain=${TOOLCHAIN}).
Patches applied (see runtime/openal/patches/):
  - 0001-eax-no-sends-for-multichannel-sources.patch (stereo music/ambient stays dry under EAX)
  - 0002-bf2-stopped-looping-unqueue.patch (retail BF2Audio.dll stopped-looping unqueue compat)
  - 0003-libcxx-unique-ptr-deref-lambda.patch (libc++ 23 std::views::transform deref compat)
  - 0004-bf2-balanced-eax-obstruction-and-air.patch (balanced APC/tank EAX obstruction & outdoor air absorption)
License text: OpenAL-Soft-COPYING.txt
EOF

echo "==> Verifying PE imports & key OpenAL Soft / EAX exports"
DUMP="$("$OBJDUMP_BIN" -p "$OUT_DIR/BF2OpenAL.dll")"
IMPORTS="$(echo "$DUMP" | grep "DLL Name:" || true)"
echo "$IMPORTS"
if echo "$IMPORTS" | grep -qiE "libgcc|libstdc|libc\+\+|libunwind|libwinpthread"; then
  echo "ERROR: BF2OpenAL.dll unexpectedly depends on external C++/MinGW runtime DLLs!" >&2
  exit 1
fi
echo "$DUMP" | grep -E "alcResetDeviceSOFT|alcReopenDeviceSOFT|EAXSet|EAXGet" | head -n 10
ls -lh "$OUT_DIR/BF2OpenAL.dll"
sha256sum "$OUT_DIR/BF2OpenAL.dll"
